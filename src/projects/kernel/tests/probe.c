#include "kernel_boot.h"
#include "../../../userland/commands.h"

static volatile u64 initialized = 27;
static volatile u64 zeroed;

_Noreturn void probe_fail(const char *stage, usize size) {
    BOOT_WARN("probe: FAIL ");
    boot_call(BOOT_ERROR, (usize)stage, size);
    BOOT_WARN("\n");
    boot_exit(1);
}

#define FAIL(stage) probe_fail(stage, sizeof(stage) - 1)

static void probe_memory(u64 *private_kib, u64 *reserved_kib) {
    BootProcessList list;
    if (boot_call(BOOT_PROCESSES, (usize)&list, sizeof list) || list.count > BOOT_PROC_MAX) FAIL("ps/snapshot");
    for (u32 i = 0; i < list.count; i++) {
        const BootProcess *p = &list.rows[i];
        if (p->cpu || p->state != BOOT_PROC_RUNNING || !command_is(p->name, "probe")) continue;
        *private_kib = p->private_kib;
        *reserved_kib = p->reserved_kib;
        return;
    }
    FAIL("ps/current");
}

static void probe_random(void) {
    u8 first[64], second[64];
    for (usize i = 0; i < sizeof first; i++) first[i] = second[i] = 0;
    if (boot_call(BOOT_RANDOM, (usize)first, sizeof first) ||
        boot_call(BOOT_RANDOM, (usize)second, sizeof second)) FAIL("syscall/random");
    u8 changed = 0, distinct = 0;
    for (usize i = 0; i < sizeof first; i++) {
        changed |= first[i];
        distinct |= first[i] ^ second[i];
    }
    if (!changed || !distinct) FAIL("syscall/random-output");
    if (boot_call(BOOT_RANDOM, (usize)"read only", 1) != BOOT_INVALID ||
        boot_call(BOOT_RANDOM, (usize)first, BOOT_RANDOM_MAX + 1) != BOOT_INVALID)
        FAIL("syscall/random-inaccessible");
}

static _Noreturn void probe_fault(void) {
    i64 base = boot_call(BOOT_VM_RESERVE, 0, 2 * VM_GRANULE);
    if (base <= 0) FAIL("fault/reserve");
    usize start = (usize)base;
    if (boot_call(BOOT_VM_COMMIT, start, 2 * VM_GRANULE)) FAIL("fault/commit");
    volatile u8 *live = (volatile u8 *)start;
    volatile u8 *page = (volatile u8 *)(start + VM_GRANULE);
    *live = 42;
    *page = 42;
    if (boot_call(BOOT_VM_DECOMMIT, (usize)page, VM_GRANULE)) FAIL("fault/decommit");
    page[-1] = 93;
    if (boot_call(BOOT_WRITE, (usize)page, 1) != BOOT_INVALID ||
        boot_call(BOOT_WRITE, (usize)page - 1, 2) != BOOT_INVALID ||
        boot_call(BOOT_RANDOM, (usize)page - 1, 2) != BOOT_INVALID || page[-1] != 93)
        FAIL("fault/invalid-copy");
    BOOT_WARN("probe: expecting a page fault on decommitted memory\n");
    (void)*page;
    FAIL("fault/read-did-not-fault");
}

static void probe_vm(void) {
    enum { COMMITTED = 32 * MiB, RESERVED = COMMITTED + VM_GRANULE };
    bool inspect = boot_call(BOOT_CPU_ID, 0, 0) == 0;
    u64 initial_pages = 0, initial_reservations = 0, pages, reservations;
    if (inspect) probe_memory(&initial_pages, &initial_reservations);
    i64 base = boot_call(BOOT_VM_RESERVE, 0, RESERVED);
    if (base <= 0) FAIL("vm/reserve");
    usize start = (usize)base;
    if (boot_call(BOOT_VM_COMMIT, start, COMMITTED)) FAIL("vm/commit");
    if (inspect) {
        probe_memory(&pages, &reservations);
        if (pages != initial_pages + COMMITTED / KiB || reservations != initial_reservations + RESERVED / KiB)
            FAIL("ps/committed pages");
    }
    volatile u8 *last = (volatile u8 *)(start + COMMITTED - 1);
    *last = 42;
    usize tail = start + COMMITTED - VM_GRANULE;
    if (boot_call(BOOT_VM_DECOMMIT, tail, VM_GRANULE)) FAIL("vm/decommit");
    if (boot_call(BOOT_VM_COMMIT, tail, VM_GRANULE)) FAIL("vm/recommit");
    if (*last) FAIL("vm/recommit-zero");
    if (boot_call(BOOT_VM_RELEASE, start, RESERVED)) FAIL("vm/release");
    if (inspect) {
        probe_memory(&pages, &reservations);
        if (pages != initial_pages || reservations != initial_reservations) FAIL("ps/released pages");
    }
}

static void report_cpu(u32 cpu) {
    static char message[sizeof("probe: hello from ring 3 on CPU ") + 10] =
        "probe: hello from ring 3 on CPU ";
    char digits[10];
    usize n = 0, end = sizeof("probe: hello from ring 3 on CPU ") - 1;
    do { digits[n++] = (char)('0' + cpu % 10); } while (cpu /= 10);
    while (n) message[end++] = digits[--n];
    message[end++] = '\n';
    if (boot_call(BOOT_WRITE, (usize)message, end) != (i64)end) FAIL("syscall/write");
}

_Noreturn void probe_main(const BootArgs *args) {
#ifdef GREENFIELD_USER_SIMD
    if (args->count == 2 && command_is(args->word[1], "simd")) {
        extern u64 probe_xmm_set(u64 marker), probe_xmm_get(void);
        const u64 marker = 0x7842aa67cc137911ull;
        if (probe_xmm_set(marker)) FAIL("simd/fresh state");
        i64 scale = boot_call(BOOT_CLOCK_SCALE, 0, 0);
        if (scale <= 0) FAIL("simd/clock");
        u64 start = boot_clock_ns((u64)scale);
        while (boot_clock_ns((u64)scale) - start < 100000000) cpu_relax();
        if (probe_xmm_get() != marker) FAIL("simd/context switch");
        BOOT_PRINT("probe: PASS fresh and preserved XMM state\n");
        boot_exit(0);
    }
#endif
    if (args->count == 2 && command_is(args->word[1], "fault")) probe_fault();
    bool verbose = false, quick = false;
    for (u32 i = 1; i < args->count; i++) {
        if (!verbose && command_is(args->word[i], "-v")) verbose = true;
        else if (!quick && command_is(args->word[i], "--quick")) quick = true;
        else {
            BOOT_WARN("usage: probe [-v] [--quick] | probe fault\n");
            boot_exit(1);
        }
    }

    if (initialized != 27) FAIL("startup/data");
    if (zeroed) FAIL("startup/bss");
    initialized = 8;
    zeroed = 9;
    if (verbose) BOOT_PRINT("probe: PASS startup (ring 3, zero stack, data, BSS)\n");
    if (!quick) {
        probe_vm();
        if (verbose) BOOT_PRINT("probe: PASS VM (reserve, commit, decommit, zero, release)\n");
    } else if (verbose) BOOT_PRINT("probe: SKIP VM (--quick)\n");

    if (boot_call(BOOT_WRITE, 0, 1) != BOOT_INVALID) FAIL("syscall/write-null");
    if (boot_call(BOOT_SHUTDOWN, 0, 0) != BOOT_INVALID) FAIL("syscall/shutdown-permission");
    if (boot_call(BOOT_RUN, (usize)"probe", 5) != BOOT_INVALID) FAIL("syscall/run-arguments");
    probe_random();
    i64 cpu = boot_call(BOOT_CPU_ID, 0, 0);
    if (cpu < 0 || (u64)cpu > (u32)-1) FAIL("syscall/cpu-id");
    if (verbose) BOOT_PRINT("probe: PASS syscall checks\n");
    report_cpu((u32)cpu);
    boot_exit(7);
}
