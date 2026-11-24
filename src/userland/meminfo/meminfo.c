#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: meminfo\n");
        boot_exit(1);
    }
    BootMemInfo mem;
    if (boot_call(BOOT_MEM_INFO, (usize)&mem, sizeof mem)) {
        BOOT_WARN("meminfo: cannot read allocator statistics\n");
        boot_exit(1);
    }
    COMMAND_TEXT("MemTotal: ");
    command_decimal(mem.total_kib);
    COMMAND_TEXT(" KiB\nMemFree: ");
    command_decimal(mem.free_kib);
    COMMAND_TEXT(" KiB\nMemUsed: ");
    command_decimal(mem.total_kib - mem.free_kib);
    COMMAND_TEXT(" KiB\nMemAbove4GiB: ");
    command_decimal(mem.high_kib);
    COMMAND_TEXT(" KiB\nMemPeakUsed: ");
    command_decimal(mem.peak_used_kib);
    COMMAND_TEXT(" KiB\nMemAllocFailures: ");
    command_decimal(mem.alloc_failures);
    COMMAND_TEXT("\nMemQuarantined: ");
    command_decimal(mem.quarantined_kib);
    COMMAND_TEXT(" KiB\n");
    boot_exit(0);
}
