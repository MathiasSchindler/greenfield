#include "../commands.h"

typedef struct Registers { u32 a, b, c, d; } Registers;

static inline Registers cpuid(u32 leaf) {
    Registers r;
    __asm__ volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(0));
    return r;
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: cpuinfo\n");
        boot_exit(1);
    }
    BootCpuInfo topology;
    if (boot_call(BOOT_CPU_INFO, (usize)&topology, sizeof topology)) {
        BOOT_WARN("cpuinfo: cannot read kernel CPU topology\n");
        boot_exit(1);
    }
    Registers id = cpuid(0), spec = cpuid(1);
    const u32 vendor[] = {id.b, id.d, id.c};
    u32 extended = cpuid(0x80000000u).a;
    COMMAND_TEXT("Vendor: ");
    command_write(vendor, sizeof vendor);
    COMMAND_TEXT("\n");
    if (extended >= 0x80000004u) {
        Registers brand[3];
        for (u32 i = 0; i < 3; i++) brand[i] = cpuid(0x80000002u + i);
        const char *name = (const char *)brand;
        usize end = 0, first = 0;
        while (end < sizeof brand && name[end]) end++;
        while (first < end && name[first] == ' ') first++;
        if (first < end) {
            COMMAND_TEXT("Model name: ");
            command_write(name + first, end - first);
            COMMAND_TEXT("\n");
        }
    }
    u32 family = spec.a >> 8 & 15, model = spec.a >> 4 & 15;
    if (family == 6 || family == 15) model |= (spec.a >> 12) & 0xf0;
    if (family == 15) family += (spec.a >> 20) & 255;
    COMMAND_TEXT("Family: ");
    command_decimal(family);
    COMMAND_TEXT("\nModel: ");
    command_decimal(model);
    COMMAND_TEXT("\nStepping: ");
    command_decimal(spec.a & 15);
    if (extended >= 0x80000008u) {
        u32 sizes = cpuid(0x80000008u).a;
        COMMAND_TEXT("\nAddress bits (physical/virtual): ");
        command_decimal(sizes & 255);
        COMMAND_TEXT("/");
        command_decimal((sizes >> 8) & 255);
    }
    COMMAND_TEXT("\nOnline CPUs: ");
    command_decimal(topology.online);
    COMMAND_TEXT("\nOnline physical cores: ");
    if (topology.cores) command_decimal(topology.cores);
    else COMMAND_TEXT("unknown");
    COMMAND_TEXT("\nThreads per core: ");
    if (topology.threads_per_core) command_decimal(topology.threads_per_core);
    else COMMAND_TEXT("unknown");
    COMMAND_TEXT("\nOnline APIC IDs:");
    for (u32 i = 0; i < topology.online; i++) {
        COMMAND_TEXT(" ");
        command_decimal(topology.apic_ids[i]);
    }
    COMMAND_TEXT("\n");
    if (topology.firmware) {
        COMMAND_TEXT("Firmware CPUs: ");
        command_decimal(topology.firmware);
        COMMAND_TEXT("\n");
    }
    for (u32 i = 1; i < topology.online; i++) {
        COMMAND_TEXT("AP ");
        command_decimal(i);
        COMMAND_TEXT(" completed busy ticks: ");
        command_decimal(topology.ap_busy_ticks[i]);
        COMMAND_TEXT(" clock errors: ");
        command_decimal(topology.ap_clock_errors[i]);
        COMMAND_TEXT("\n");
    }
    for (u32 i = 0; i < topology.online; i++) {
        COMMAND_TEXT("CPU ");
        command_decimal(i);
        COMMAND_TEXT(" BKL acquisitions: ");
        command_decimal(topology.bkl_acquisitions[i]);
        COMMAND_TEXT(" spins: ");
        command_decimal(topology.bkl_spins[i]);
        COMMAND_TEXT(" futex fast waits: ");
        command_decimal(topology.futex_fast_waits[i]);
        COMMAND_TEXT(" wakes: ");
        command_decimal(topology.futex_fast_wakes[i]);
        COMMAND_TEXT(" native wakes: ");
        command_decimal(topology.futex_native_wakes[i]);
        COMMAND_TEXT(" AP parks: ");
        command_decimal(topology.futex_ap_parks[i]);
        COMMAND_TEXT(" renewals: ");
        command_decimal(topology.ap_local_renewals[i]);
        COMMAND_TEXT(" switches: ");
        command_decimal(topology.ap_local_switches[i]);
        COMMAND_TEXT(" stops: ");
        command_decimal(topology.ap_local_stops[i]);
        COMMAND_TEXT(" contended: ");
        command_decimal(topology.bkl_contended[i]);
        COMMAND_TEXT(" wait ticks: ");
        command_decimal(topology.bkl_wait_ticks[i]);
        COMMAND_TEXT("\n");
        if (topology.rx_wake_samples[i]) {
            COMMAND_TEXT("CPU ");
            command_decimal(i);
            COMMAND_TEXT(" RX wake samples: ");
            command_decimal(topology.rx_wake_samples[i]);
            COMMAND_TEXT(" preferred: ");
            command_decimal(topology.rx_wake_preferred[i]);
            COMMAND_TEXT(" wait ticks: ");
            command_decimal(topology.rx_wake_ticks[i]);
            COMMAND_TEXT(" max ticks: ");
            command_decimal(topology.rx_wake_max[i]);
            COMMAND_TEXT("\n");
        }
    }
    boot_exit(0);
}
