#include "kernel_boot.h"
#include "elf.h"
#include "memory.h"
#include "platform.h"
#include "threading.h"
#include "../../../userland/commands.h"

enum { ROUNDS = 64 };
static volatile u64 *shared;
static u32 phase, done, workers;
typedef struct FutexProbe {
    _Alignas(CACHE_LINE) u32 word, ack;
} FutexProbe;
static FutexProbe futex_probes[BOOT_MAX_CPUS];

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

enum { PREEMPT_ROUNDS = 16 };

typedef struct PreemptProbe {
    _Alignas(CACHE_LINE) u32 turn;
} PreemptProbe;
static PreemptProbe preempt_probes[BOOT_MAX_CPUS];

static _Noreturn void preempt_worker(void *arg) {
    u32 id = (u32)(usize)arg, cpu = id / 2, turn = 1 + id % 2;
    check(boot_call(BOOT_CPU_ID, 0, 0) == cpu, "SMP: preemption worker not pinned");
    u32 *word = &preempt_probes[cpu].turn;
    for (u32 i = 0; i < PREEMPT_ROUNDS; i++, turn += 2) {
        while (load(word) != turn) cpu_relax();
        store(word, turn + 1);
    }
    for (;;) cpu_relax();
}

static void check_preemption(void) {
    u32 aps = platform_width() - 1;
    if (aps > 4) aps = 4;
    static BootCpuInfo before, lone, paired;
    check(!boot_call(BOOT_CPU_INFO, (usize)&before, sizeof before), "SMP: preemption snapshot");
    for (u32 cpu = 1; cpu <= aps; cpu++) {
        BootThread request = {.entry = (usize)preempt_worker, .arg = 2 * cpu, .cpu = cpu};
        check(!boot_call(BOOT_THREAD_START, (usize)&request, sizeof request), "SMP: cannot start first worker");
    }
    for (u32 i = 0; i < 100; i++) {
        check(!boot_call(BOOT_SLEEP, 10, 0) && !boot_call(BOOT_CPU_INFO, (usize)&lone, sizeof lone),
              "SMP: single worker preemption snapshot");
        bool ready = true;
        for (u32 cpu = 1; cpu <= aps; cpu++)
            ready &= lone.ap_local_renewals[cpu] - before.ap_local_renewals[cpu] >= 4;
        if (ready) break;
    }
    for (u32 cpu = 1; cpu <= aps; cpu++) {
        check(lone.ap_local_renewals[cpu] - before.ap_local_renewals[cpu] >= 4 &&
              lone.ap_local_switches[cpu] == before.ap_local_switches[cpu],
              "SMP: lone worker did not renew without switching");
        BootThread request = {.entry = (usize)preempt_worker, .arg = 2 * cpu + 1, .cpu = cpu};
        check(!boot_call(BOOT_THREAD_START, (usize)&request, sizeof request), "SMP: cannot start second worker");
    }
    for (u32 cpu = 1; cpu <= aps; cpu++) store(&preempt_probes[cpu].turn, 1);
    for (u32 cpu = 1; cpu <= aps; cpu++)
        while (load(&preempt_probes[cpu].turn) != 2 * PREEMPT_ROUNDS + 1) cpu_relax();
    check(!boot_call(BOOT_CPU_INFO, (usize)&paired, sizeof paired), "SMP: paired worker preemption snapshot");
    for (u32 cpu = 1; cpu <= aps; cpu++)
        check(paired.ap_local_switches[cpu] - lone.ap_local_switches[cpu] >= 2 * PREEMPT_ROUNDS - 1 &&
              paired.bkl_acquisitions[cpu] == before.bkl_acquisitions[cpu],
              "SMP: local switching did not make progress without the BKL");
    BOOT_PRINT("smpprobe: AP renewed and switched workers without the BKL\n");
}

enum { FUTEX_PROBE_ROUNDS = 20000, FUTEX_HANDOFFS = 256 };

static void futex_probe_calls(u32 cpu) {
    usize address = (usize)&futex_probes[cpu].word;
    for (u32 i = 0; i < FUTEX_PROBE_ROUNDS; i++) {
        check(!boot_call(BOOT_WAIT32, address, 1), "SMP: mismatched futex probe failed");
        check(!boot_call(i & 1 ? BOOT_WAKE_ONE : BOOT_WAKE_ALL, address, 0), "SMP: empty wake failed");
    }
}

static _Noreturn void futex_probe_worker(void *arg) {
    u32 cpu = (u32)(usize)arg;
    check(boot_call(BOOT_CPU_ID, 0, 0) == cpu, "SMP: futex probe worker not pinned");
    fetch_add(&workers, 1);
    while (!load(&phase)) cpu_relax();
    futex_probe_calls(cpu);
    fetch_add(&done, 1);
    while (load(&phase) == 1) cpu_relax();
    FutexProbe *probe = &futex_probes[cpu];
    for (u32 i = 1; i <= FUTEX_HANDOFFS; i++) {
        await(&probe->word, i);
        publish(&probe->ack, i);
    }
    await(&phase, 3);
    if (cpu & 1) {
        if (cpu + 1 < platform_width()) {
            FutexProbe *peer = &futex_probes[cpu + 1];
            for (u32 i = FUTEX_HANDOFFS + 1; i <= 2 * FUTEX_HANDOFFS; i++) {
                store(&peer->word, i);
                wake_one(&peer->word);
                await(&peer->ack, i);
            }
        }
    } else {
        for (u32 i = FUTEX_HANDOFFS + 1; i <= 2 * FUTEX_HANDOFFS; i++) {
            await(&probe->word, i);
            publish(&probe->ack, i);
        }
    }
    fetch_add(&done, 1);
    wake_one(&done);
    for (;;) wait32(&phase, 3);
}

static void check_futex_calls(void) {
    u32 cpus = platform_width();
    for (u32 cpu = 1; cpu < cpus; cpu++) {
        BootThread request = {.entry = (usize)futex_probe_worker, .arg = cpu, .cpu = cpu};
        check(!boot_call(BOOT_THREAD_START, (usize)&request, sizeof request), "SMP: cannot start futex probe");
    }
    while (load(&workers) != cpus - 1) cpu_relax();
    u64 started = boot_tsc();
    store(&phase, 1);
    futex_probe_calls(0);
    while (load(&done) != cpus - 1) cpu_relax();
    u64 ticks = boot_tsc() - started;
    COMMAND_TEXT("smpprobe: futex calls=");
    command_decimal(cpus * (2 * FUTEX_PROBE_ROUNDS));
    COMMAND_TEXT(" ticks=");
    command_decimal(ticks);
    COMMAND_TEXT("\n");
    store(&phase, 2);
    for (u32 i = 1; i <= FUTEX_HANDOFFS; i++) {
        for (u32 cpu = 1; cpu < cpus; cpu++) {
            u32 *word = &futex_probes[cpu].word;
            store(word, i);
            if (i & 1) wake_one(word);
            else wake_all(word);
        }
        for (u32 cpu = 1; cpu < cpus; cpu++) await(&futex_probes[cpu].ack, i);
    }
    store(&done, 0);
    started = boot_tsc();
    publish(&phase, 3);
    await(&done, cpus - 1);
    ticks = boot_tsc() - started;
    COMMAND_TEXT("smpprobe: AP futex round trips=");
    command_decimal((cpus - 1) / 2 * FUTEX_HANDOFFS);
    COMMAND_TEXT(" ticks=");
    command_decimal(ticks);
    COMMAND_TEXT("\n");
    check(boot_call(BOOT_WAIT32, USER_LIMIT, 0) == BOOT_INVALID &&
          boot_call(BOOT_WAKE_ONE, USER_LIMIT, 0) == BOOT_INVALID &&
          boot_call(BOOT_WAKE_ALL, (usize)&futex_probes[0].word + 1, 0) == BOOT_INVALID,
          "SMP: futex probe accepted a guard or misaligned address");
    u32 *dynamic = vm_reserve(VM_GRANULE);
    check(dynamic && vm_commit(dynamic, VM_GRANULE) &&
          !boot_call(BOOT_WAIT32, (usize)dynamic, 1) && !boot_call(BOOT_WAKE_ONE, (usize)dynamic, 0),
          "SMP: futex heap fallback failed");
    vm_release(dynamic, VM_GRANULE);
}

enum { STRESS_ROUNDS = 64 };
static u32 stress_wakes;

static _Noreturn void stress_worker(void *arg) {
    u32 slot = (u32)(usize)arg;
    fetch_add(&workers, 1);
    if (slot == 0) for (;;) cpu_relax();
    if (slot == 1) {
        for (u32 i = 0;; i++) {
            if (i & 1) wake_one(&phase);
            else wake_all(&phase);
            fetch_add(&stress_wakes, 1);
            for (u32 n = 0; n < 128; n++) cpu_relax();
        }
    }

    for (u32 round = 1; round <= STRESS_ROUNDS; round++) {
        await(&phase, round);
        fetch_add(&done, 1);
        wake_one(&done);
    }
    if (slot == 2) {
        await(&phase, STRESS_ROUNDS + 1);
        fail_worker(0);
    }
    for (;;) {
        u32 value = load(&phase);
        wait32(&phase, value);
    }
}

static void check_stress(bool fault) {
    u32 aps = platform_width() - 1;
    check(aps != 0, "SMP: stress probe requires an AP");
    u32 waiters = aps >= 4 ? 8 : 4;
    for (u32 slot = 0; slot < waiters + 2; slot++) {
        BootThread worker = {.entry = (usize)stress_worker, .arg = slot, .cpu = 1 + slot % aps};
        check(!boot_call(BOOT_THREAD_START, (usize)&worker, sizeof worker), "SMP: cannot start stress worker");
    }
    while (load(&workers) != waiters + 2) cpu_relax();
    u64 *scratch = vm_reserve(VM_GRANULE);
    check(scratch != 0, "SMP: stress VM reservation");
    for (u32 round = 1; round <= STRESS_ROUNDS; round++) {
        publish(&phase, round);
        if (!(round % 8)) {
            check(vm_commit(scratch, VM_GRANULE) && !scratch[0], "SMP: stress VM recommit");
            scratch[0] = round;
            vm_decommit(scratch, VM_GRANULE);
        }
        await(&done, round * waiters);
    }
    vm_release(scratch, VM_GRANULE);
    while (load(&stress_wakes) < STRESS_ROUNDS) cpu_relax();

    if (fault) {
        BOOT_PRINT("smpprobe: stress handoffs complete; faulting worker\n");
        publish(&phase, STRESS_ROUNDS + 1);
        for (;;) wait32(&phase, STRESS_ROUNDS + 1);
    }
    BOOT_PRINT("smpprobe: stress handoffs complete; exiting with live workers\n");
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
    if (argc == 2 && text_equal(argv[1], "futex")) {
        check_futex_calls();
        return 0;
    }
    if (argc == 2 && text_equal(argv[1], "preempt")) {
        check(platform_width() > 1, "SMP: preemption probe requires an AP");
        check_preemption();
        return 0;
    }
    if ((argc == 2 || argc == 3) && text_equal(argv[1], "stress")) {
        check(argc == 2 || text_equal(argv[2], "fault"), "usage: smpprobe stress [fault]");
        check_stress(argc == 3);
        return 0;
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
    check(argc == 1, "usage: smpprobe [fault|guard|futex|preempt|teardown|stress [fault]]");
    check_reservations();
    static BootCpuInfo vm_before, vm_after;
    check(!boot_call(BOOT_CPU_INFO, (usize)&vm_before, sizeof vm_before), "SMP: VM activity snapshot");
    u64 started = boot_tsc();
    check(par_for(ctx, 128, 1, churn, 0), "SMP: concurrent commit failed");
    u64 elapsed = boot_tsc() - started;
    check(workers == 128, "SMP: lost parallel work");
    check(!boot_call(BOOT_CPU_INFO, (usize)&vm_after, sizeof vm_after), "SMP: VM activity snapshot");
    u64 changes = 0, acquisitions = 0;
    for (u32 cpu = 1; cpu < vm_after.online; cpu++) {
        changes += vm_after.vm_local_changes[cpu] - vm_before.vm_local_changes[cpu];
        acquisitions += vm_after.bkl_acquisitions[cpu] - vm_before.bkl_acquisitions[cpu];
    }
    COMMAND_TEXT("smpprobe: VM churn ticks=");
    command_decimal(elapsed);
    COMMAND_TEXT(" AP local changes=");
    command_decimal(changes);
    COMMAND_TEXT(" AP BKL acquisitions=");
    command_decimal(acquisitions);
    COMMAND_TEXT("\n");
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
