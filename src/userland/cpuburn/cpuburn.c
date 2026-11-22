#include "kernel_boot.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 ms = 1000;
    if (args->count == 2) {
        ms = 0;
        const char *s = args->word[1];
        for (; *s >= '0' && *s <= '9' && ms <= 5000; s++)
            ms = ms * 10 + (u32)(*s - '0');
        if (*s || !ms || ms > 5000) boot_exit(2);
    } else if (args->count != 1) boot_exit(2);

    i64 scale = boot_call(BOOT_CLOCK_SCALE, 0, 0);
    if (scale <= 0) {
        BOOT_WARN("cpuburn: guest clock unavailable\n");
        boot_exit(1);
    }
    u64 start = boot_clock_ns((u64)scale);
    while (boot_clock_ns((u64)scale) - start < (u64)ms * 1000000)
        __asm__ volatile("" ::: "memory");
    i64 cpu = boot_call(BOOT_CPU_ID, 0, 0);
    boot_exit(cpu < 0 || cpu >= BOOT_MAX_CPUS ? 1 : (u32)cpu + 10);
}
