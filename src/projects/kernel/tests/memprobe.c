#include "kernel_boot.h"

#define GIB (1ull << 30)

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count == 2) {
        i64 base = boot_call(BOOT_VM_RESERVE, 0, VM_GRANULE);
        if (base < 0 || boot_call(BOOT_VM_COMMIT, (usize)base, VM_GRANULE)) boot_exit(1);
        __asm__ volatile("ud2");
    }

    i64 base = boot_call(BOOT_VM_RESERVE, 0, 7 * GIB);
    if (base < 0) boot_exit(1);
    usize start = (usize)base, far = start + 6 * GIB;
    if (boot_call(BOOT_VM_COMMIT, start, GIB + VM_GRANULE) ||
        boot_call(BOOT_VM_COMMIT, far, VM_GRANULE)) boot_exit(2);
    volatile u8 *bytes = (volatile u8 *)start;
    volatile u8 *edge = (volatile u8 *)far;
    for (usize i = 0; i <= GIB; i += 4096) {
        if (bytes[i]) boot_exit(3);
        bytes[i] = (u8)(i / 4096 % 255 + 1);
    }
    *edge = 0xa5;
    for (usize i = 0; i <= GIB; i += 4096)
        if (bytes[i] != (u8)(i / 4096 % 255 + 1)) boot_exit(4);
    if (*edge != 0xa5 ||
        boot_call(BOOT_VM_DECOMMIT, start + GIB - VM_GRANULE, 2 * VM_GRANULE) ||
        boot_call(BOOT_VM_COMMIT, start + GIB - VM_GRANULE, 2 * VM_GRANULE) ||
        bytes[GIB] || *edge != 0xa5 ||
        boot_call(BOOT_VM_RELEASE, start, 7 * GIB)) boot_exit(5);
    BOOT_PRINT("memprobe: touched 1 GiB and reused pages across a 7 GiB reservation\n");
    boot_exit(0);
}
