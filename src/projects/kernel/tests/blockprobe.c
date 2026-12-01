#include "../../../userland/commands.h"

enum { PAGE_BYTES = 4096, FIRST = PAGE_BYTES, SECOND = 7 * PAGE_BYTES, BYTES = 3 * PAGE_BYTES };
static u8 a[BYTES], b[BYTES];
static u32 progress;

static bool same(const char *left, const char *right) {
    while (*left && *left == *right) { left++; right++; }
    return *left == *right;
}

static i64 submit(u32 kind, u64 offset, const void *buf, u32 size) {
    BootBlockSubmit req = {.kind = kind, .offset = offset, .buffer = buf, .size = size};
    return boot_call(BOOT_BLOCK_SUBMIT, (usize)&req, sizeof req);
}

static i64 collect(i64 token, void *buf, usize size) {
    BootBlockCollect req = {.token = (u64)token, .buffer = buf, .size = size};
    return boot_call(BOOT_BLOCK_COLLECT, (usize)&req, sizeof req);
}

static void check(bool passed, const char *message) {
    if (passed) return;
    usize n = 0;
    while (message[n]) n++;
    (void)boot_call(BOOT_ERROR, (usize)message, n);
    boot_exit(1);
}

static i64 wait_for(i64 token, void *buf, usize size) {
    check(token > 0, "blockprobe: submit failed\n");
    i64 rc;
    do { rc = collect(token, buf, size); } while (rc == BOOT_BLOCK_BUSY);
    return rc;
}

static u8 pattern(usize i, u32 key) { return (u8)(i * 13 + key); }

static _Noreturn void tick(void *arg) {
    (void)arg;
    for (;;) {
        check(boot_call(BOOT_CPU_ID, 0, 0) == 1, "blockprobe: worker not pinned\n");
        fetch_add(&progress, 1);
    }
}

static void check_smp_progress(void) {
    BootThread worker = {.entry = (usize)tick, .cpu = 1};
    check(!boot_call(BOOT_THREAD_START, (usize)&worker, sizeof worker), "blockprobe: start worker failed\n");
    while (!load(&progress)) cpu_relax();
    i64 scale = boot_call(BOOT_CLOCK_SCALE, 0, 0);
    check(scale > 0, "blockprobe: missing clock scale\n");
    BootBlockRead sync = {.offset = FIRST, .buffer = a, .size = BYTES};
    u32 measured = 0;
    static BootCpuInfo before_info, after_info;
    check(!boot_call(BOOT_CPU_INFO, (usize)&before_info, sizeof before_info), "blockprobe: inspect CPU counters\n");
    u64 sum = 0, longest = 0;
    for (u32 i = 0; i < 12; i++) {
        u64 start = boot_clock_ns((u64)scale);
        u32 before = load(&progress);
        check(boot_call(BOOT_BLOCK_READ, (usize)&sync, sizeof sync) == BYTES, "blockprobe: timed read failed\n");
        u32 count = load(&progress) - before;
        u64 elapsed = boot_clock_ns((u64)scale) - start;
        sum += elapsed;
        if (elapsed > longest) longest = elapsed;
        if (elapsed >= 10000000) {
            check(count >= 64, "blockprobe: concurrent syscalls stalled during synchronous read\n");
            measured++;
        }
    }
    check(measured >= 3, "blockprobe: test device did not throttle reads\n");
    check(!boot_call(BOOT_CPU_INFO, (usize)&after_info, sizeof after_info), "blockprobe: inspect CPU counters\n");
    COMMAND_TEXT("blockprobe: sleeps=");
    command_decimal(after_info.block_sleeps[0] - before_info.block_sleeps[0]);
    COMMAND_TEXT(" polls=");
    command_decimal(after_info.block_polls[0] - before_info.block_polls[0]);
    COMMAND_TEXT(" total_ns=");
    command_decimal(sum);
    COMMAND_TEXT(" max_ns=");
    command_decimal(longest);
    COMMAND_TEXT("\n");
}

static void verify(bool pristine) {
    i64 reserved = boot_call(BOOT_VM_RESERVE, 0, VM_GRANULE);
    check(reserved > 0, "blockprobe: failed to reserve an unmapped destination\n");
    for (u32 i = 0; i < BOOT_MAX_CPUS; i++) {
        i64 token = submit(BOOT_BLOCK_IN, FIRST, 0, BYTES);
        check(wait_for(token, (void *)(usize)reserved, BYTES) == BOOT_INVALID &&
              collect(token, a, BYTES) == BOOT_INVALID, "blockprobe: failed copy did not retire token\n");
    }
    check(!boot_call(BOOT_VM_RELEASE, (usize)reserved, VM_GRANULE), "blockprobe: release failed\n");
    i64 first = submit(BOOT_BLOCK_IN, FIRST, 0, BYTES);
    i64 second = submit(BOOT_BLOCK_IN, SECOND, 0, BYTES);
    check(first > 0 && second > first, "blockprobe: reads did not use both queues\n");
    check(collect(first, a, BYTES - 1) == BOOT_INVALID, "blockprobe: invalid collect size accepted\n");
    check(wait_for(second, b, BYTES) == BYTES && wait_for(first, a, BYTES) == BYTES,
          "blockprobe: could not collect asynchronous reads\n");
    check(collect(first, a, BYTES) == BOOT_INVALID, "blockprobe: token was reusable\n");
    for (usize i = 0; i < BYTES; i++)
        check(a[i] == (pristine ? 0x5a : pattern(i, 3)) &&
              b[i] == (pristine ? 0x5a : pattern(i, 59)), "blockprobe: read data mismatch\n");
    i64 slice = submit(BOOT_BLOCK_IN, FIRST + 11, 0, BYTES - 17);
    check(wait_for(slice, a, BYTES - 17) == BYTES - 17, "blockprobe: unaligned read failed\n");
    BootBlockRead sync = {.offset = FIRST + 11, .buffer = b, .size = BYTES - 17};
    check(boot_call(BOOT_BLOCK_READ, (usize)&sync, sizeof sync) == BYTES - 17,
          "blockprobe: synchronous read failed\n");
    for (usize i = 0; i < BYTES - 17; i++)
        check(a[i] == (pristine ? 0x5a : pattern(i + 11, 3)) && a[i] == b[i],
              "blockprobe: unaligned read data mismatch\n");
}

BOOT_MAIN void _start(const BootArgs *args) {
    check(args->count == 2, "blockprobe: expected one mode\n");
    i64 capacity = boot_call(BOOT_BLOCK_SIZE, 0, 0);
    if (same(args->word[1], "leased")) {
        check(capacity == BOOT_BLOCK_BUSY &&
              submit(BOOT_BLOCK_OUT, FIRST, a, BYTES) == BOOT_BLOCK_BUSY,
              "blockprobe: Docs did not get exclusive block access\n");
        BOOT_PRINT("blockprobe: passed\n");
        boot_exit(0);
    }
    check(capacity >= SECOND + BYTES, "blockprobe: expected block device\n");
    check(submit(BOOT_BLOCK_OUT, 1, a, BYTES) == BOOT_INVALID &&
          submit(BOOT_BLOCK_IN, (u64)capacity, 0, BYTES) == BOOT_INVALID,
          "blockprobe: unaligned or out-of-range I/O accepted\n");
    const char *mode = args->word[1];
    bool nvme = same(mode, "write-nvme");
    if (nvme || same(mode, "write")) {
        for (usize i = 0; i < BYTES; i++) {
            a[i] = pattern(i, 3);
            b[i] = pattern(i, 59);
        }
        i64 first = submit(BOOT_BLOCK_OUT, FIRST, a, BYTES);
        i64 second = submit(BOOT_BLOCK_OUT, SECOND, b, BYTES);
        check(first > 0 && second > first, "blockprobe: writes did not use both queues\n");
        check(submit(BOOT_BLOCK_FLUSH, 0, 0, 0) == BOOT_BLOCK_BUSY,
              "blockprobe: flush bypassed outstanding writes\n");
        static i64 extra[BOOT_MAX_CPUS * 31];
        u32 pending = 0;
        for (;;) {
            i64 token = submit(BOOT_BLOCK_IN, FIRST - PAGE_BYTES, 0, PAGE_BYTES);
            if (token == BOOT_BLOCK_BUSY) break;
            check(token > 0 && pending < sizeof extra / sizeof *extra, "blockprobe: queue pressure not bounded\n");
            extra[pending++] = token;
        }
        check(nvme ? pending >= 2 * 31 - 2 : !pending, "blockprobe: unexpected queue capacity\n");
        for (usize i = 0; i < BYTES; i++) a[i] = b[i] = 0;
        check(wait_for(second, 0, 0) == BYTES && wait_for(first, 0, 0) == BYTES,
              "blockprobe: asynchronous write failed\n");
        while (pending) {
            check(wait_for(extra[--pending], a, PAGE_BYTES) == PAGE_BYTES,
                  "blockprobe: could not drain read queue in reverse token order\n");
            for (usize i = 0; i < PAGE_BYTES; i++)
                check(a[i] == 0x5a, "blockprobe: pipelined read data mismatch\n");
        }
        i64 flush = submit(BOOT_BLOCK_FLUSH, 0, 0, 0);
        check(flush > 0 && submit(BOOT_BLOCK_IN, FIRST, 0, BYTES) == BOOT_BLOCK_BUSY,
              "blockprobe: I/O bypassed flush barrier\n");
        check(wait_for(flush, 0, 0) == 0, "blockprobe: flush failed\n");
        verify(false);
    } else if (same(mode, "verify")) {
        check(collect(1, a, BYTES) == BOOT_INVALID, "blockprobe: detached token was collectible\n");
        verify(false);
    } else if (same(mode, "readonly")) {
        check(submit(BOOT_BLOCK_OUT, FIRST, a, BYTES) == BOOT_UNSUPPORTED &&
              submit(BOOT_BLOCK_FLUSH, 0, 0, 0) == BOOT_UNSUPPORTED,
              "blockprobe: read-only media accepted write or flush\n");
        verify(true);
    } else if (same(mode, "detach")) {
        for (usize i = 0; i < BYTES; i++) a[i] = pattern(i, 3);
        check(submit(BOOT_BLOCK_OUT, FIRST, a, BYTES) == 1, "blockprobe: failed to issue detached write\n");
    } else if (same(mode, "detach-flush")) {
        i64 rc;
        do { rc = submit(BOOT_BLOCK_FLUSH, 0, 0, 0); } while (rc == BOOT_BLOCK_BUSY);
        check(rc == 2, "blockprobe: failed to issue detached flush\n");
    } else if (same(mode, "progress")) {
        check_smp_progress();
    } else check(false, "blockprobe: unknown mode\n");
    BOOT_PRINT("blockprobe: passed\n");
    boot_exit(0);
}
