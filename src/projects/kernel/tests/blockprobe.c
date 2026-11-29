#include "kernel_boot.h"

enum { PAGE_BYTES = 4096, FIRST = PAGE_BYTES, SECOND = 7 * PAGE_BYTES, BYTES = 3 * PAGE_BYTES };
static u8 a[BYTES], b[BYTES];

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

static void verify(bool pristine) {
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
    for (usize i = 0; i < BYTES - 17; i++)
        check(a[i] == (pristine ? 0x5a : pattern(i + 11, 3)), "blockprobe: unaligned read data mismatch\n");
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
    if (same(mode, "write")) {
        for (usize i = 0; i < BYTES; i++) {
            a[i] = pattern(i, 3);
            b[i] = pattern(i, 59);
        }
        i64 first = submit(BOOT_BLOCK_OUT, FIRST, a, BYTES);
        i64 second = submit(BOOT_BLOCK_OUT, SECOND, b, BYTES);
        check(first > 0 && second > first, "blockprobe: writes did not use both queues\n");
        check(submit(BOOT_BLOCK_FLUSH, 0, 0, 0) == BOOT_BLOCK_BUSY,
              "blockprobe: flush bypassed outstanding writes\n");
        i64 extra[BOOT_MAX_CPUS - 2];
        u32 pending = 0;
        for (;;) {
            i64 token = submit(BOOT_BLOCK_IN, FIRST - PAGE_BYTES, 0, PAGE_BYTES);
            if (token == BOOT_BLOCK_BUSY) break;
            check(token > 0 && pending < sizeof extra / sizeof *extra, "blockprobe: queue pressure not bounded\n");
            extra[pending++] = token;
        }
        for (usize i = 0; i < BYTES; i++) a[i] = b[i] = 0;
        check(wait_for(second, 0, 0) == BYTES && wait_for(first, 0, 0) == BYTES,
              "blockprobe: asynchronous write failed\n");
        for (u32 i = 0; i < pending; i++)
            check(wait_for(extra[i], 0, 0) == PAGE_BYTES, "blockprobe: could not drain read queue\n");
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
        check(submit(BOOT_BLOCK_IN, FIRST, 0, BYTES) == 1, "blockprobe: failed to issue detached read\n");
    } else check(false, "blockprobe: unknown mode\n");
    BOOT_PRINT("blockprobe: passed\n");
    boot_exit(0);
}
