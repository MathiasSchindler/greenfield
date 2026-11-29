#include "kernel_boot.h"
#include "elf.h"
#include "memory.h"
#include "platform.h"
#include "threading.h"

enum { ROUNDS = 64 };
static volatile u64 *shared;
static u32 phase, done, workers;

static void check(bool ok, const char *why) { if (!ok) die(why); }

static void await(u32 *word, u32 value) {
    u32 old;
    while ((old = load(word)) != value) wait32(word, old);
}

static void publish(u32 *word, u32 value) {
    store(word, value);
    wake_all(word);
}

static bool churn(void *arg, usize begin, usize end, Ctx *ctx) {
    (void)arg;
    (void)ctx;
    fetch_add(&workers, 1);
    for (usize i = begin; i < end; i++) {
        u64 *p = vm_reserve(VM_GRANULE);
        check(p && vm_commit(p, VM_GRANULE), "SMP: independent commit");
        check(!p[0], "SMP: stale independent page");
        p[0] = i + 1;
        p[VM_GRANULE / sizeof *p - 1] = ~p[0];
        vm_decommit(p, VM_GRANULE);
        check(vm_commit(p, VM_GRANULE), "SMP: independent recommit");
        check(!p[0] && !p[VM_GRANULE / sizeof *p - 1], "SMP: nonzero reused page");
        vm_release(p, VM_GRANULE);
    }
    return true;
}

static _Noreturn void peer(void *arg) {
    check(boot_call(BOOT_CPU_ID, 0, 0) == (i64)(usize)arg, "SMP: wrong pinned CPU");
    for (u32 i = 1; i <= ROUNDS; i++) {
        await(&phase, i * 2 - 1);
        check(*shared == i, "SMP: peer did not see committed page");
        store(&done, i * 2 - 1);
        /* Stay in this CR3 with the original translation cached until the IPI. */
        while (load(&phase) != i * 2) cpu_relax();
        check(*shared == i + 1000, "SMP: stale remote translation");
        publish(&done, i * 2);
    }
    for (;;) wait32(&phase, ROUNDS * 2);
}

static _Noreturn void fail_worker(void *arg) {
    (void)arg;
    __asm__ volatile("ud2");
    __builtin_unreachable();
}

static _Noreturn void teardown_worker(void *arg) {
    u32 cpu = (u32)(usize)arg;
    check(boot_call(BOOT_CPU_ID, 0, 0) == cpu, "SMP: teardown worker not pinned");
    fetch_add(&workers, 1);
    for (;;) cpu_relax();
}

static _Noreturn void hit_guard(void *arg) {
    (void)arg;
    u8 local;
    usize page = (usize)&local & ~(usize)(VM_GRANULE - 1);
    for (u32 i = 1; i <= USER_THREAD_STACK / VM_GRANULE; i++)
        (void)*(volatile u8 *)(page - (usize)i * VM_GRANULE);
    die("SMP: thread stack guard did not fault");
}

static void check_reservations(void) {
    enum { RANGES = 1536 };
    static i64 ranges[RANGES];
    for (u32 i = 0; i < RANGES; i++) {
        ranges[i] = boot_call(BOOT_VM_RESERVE, 0, VM_GRANULE);
        check(ranges[i] > 0, "SMP: exhausted VM reservation table");
    }
    usize gap = (usize)ranges[RANGES / 2];
    check(!boot_call(BOOT_VM_RELEASE, gap, VM_GRANULE) &&
          boot_call(BOOT_VM_RESERVE, 0, VM_GRANULE) == (i64)gap, "SMP: reservation hole not reused");
    for (u32 i = RANGES; i; i--)
        check(!boot_call(BOOT_VM_RELEASE, (usize)ranges[i - 1], VM_GRANULE), "SMP: cannot release range");
    usize size = (usize)1 << 40;
    u8 *base = vm_reserve(size);
    check(base && vm_commit(base, VM_GRANULE) &&
          vm_commit(base + (size >> 1), VM_GRANULE) &&
          vm_commit(base + size - VM_GRANULE, VM_GRANULE), "SMP: sparse cross-PML4 reservation");
    base[0] = 37;
    base[size >> 1] = 49;
    base[size - 1] = 52;
    check(base[0] == 37 && base[size >> 1] == 49 && base[size - 1] == 52,
          "SMP: sparse cross-PML4 data mismatch");
    vm_release(base, size);
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    if (argc == 2 && text_equal(argv[1], "fault")) {
        check(thread_start(fail_worker, 0), "SMP: cannot start fault worker");
        for (;;) wait32(&phase, 0);
    }
    if (argc == 2 && text_equal(argv[1], "guard")) {
        check(thread_start(hit_guard, 0), "SMP: cannot start guard worker");
        for (;;) wait32(&phase, 0);
    }
    if (argc == 2 && text_equal(argv[1], "teardown")) {
        u32 cpus = platform_width();
        for (u32 cpu = 1; cpu < cpus; cpu++) {
            BootThread request = {.entry = (usize)teardown_worker, .arg = cpu, .cpu = cpu};
            check(!boot_call(BOOT_THREAD_START, (usize)&request, sizeof request),
                  "SMP: cannot start teardown worker");
        }
        while (load(&workers) != cpus - 1) cpu_relax();
        BOOT_PRINT("smpprobe: teardown workers running\n");
        return 0;
    }
    check(argc == 1, "usage: smpprobe [fault|guard|teardown]");
    check_reservations();
    check(par_for(ctx, 128, 1, churn, 0), "SMP: concurrent commit failed");
    check(workers == 128, "SMP: lost parallel work");
    usize sparse_size = 20ull << 30;
    u8 *sparse = vm_reserve(sparse_size);
    check(sparse && vm_commit(sparse + sparse_size - VM_GRANULE, VM_GRANULE), "SMP: sparse high address");
    sparse[sparse_size - 1] = 17;
    vm_release(sparse, sparse_size);
    if (platform_width() == 1) {
        BOOT_PRINT("smpprobe: PASS single-CPU futex and VM\n");
        return 0;
    }
    enum { HUGE = 2 * MiB };
    BootMemInfo before, after;
    check(!boot_call(BOOT_MEM_INFO, (usize)&before, sizeof before), "SMP: memory accounting before huge commit");
    u8 *base = vm_reserve(HUGE);
    check(base && (usize)base % HUGE == 0 && vm_commit(base, HUGE), "SMP: huge commit");
    check(!boot_call(BOOT_MEM_INFO, (usize)&after, sizeof after) &&
          before.free_kib - after.free_kib == (HUGE + 2 * PAGE) / KiB,
          "SMP: aligned commit did not use a huge mapping");
    shared = (volatile u64 *)(base + VM_GRANULE);
    u8 *spare = vm_reserve(VM_GRANULE);
    check(spare != 0, "SMP: reserve spare");
    BootThread request = {.entry = (usize)peer, .arg = 1, .cpu = 1};
    check(!boot_call(BOOT_THREAD_START, (usize)&request, sizeof request), "SMP: cannot pin peer");
    for (u32 i = 1; i <= ROUNDS; i++) {
        *shared = i;
        publish(&phase, i * 2 - 1);
        while (load(&done) != i * 2 - 1) cpu_relax();
        vm_decommit((void *)shared, VM_GRANULE);
        check(vm_commit(spare, VM_GRANULE) && vm_commit((void *)shared, VM_GRANULE),
              "SMP: split and recommit");
        *(u64 *)spare = i + 2000;
        *shared = i + 1000;
        store(&phase, i * 2);
        await(&done, i * 2);
        vm_decommit(spare, VM_GRANULE);
    }
    vm_release(spare, VM_GRANULE);
    vm_release(base, HUGE);
    BOOT_PRINT("smpprobe: PASS pinned CPU, guarded threads, concurrent VM and remote TLB invalidations\n");
    return 0;
}
