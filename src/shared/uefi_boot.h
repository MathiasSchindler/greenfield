#ifndef GREENFIELD_UEFI_BOOT_H
#define GREENFIELD_UEFI_BOOT_H

#include "base.h"

#define UEFI_KERNEL_BASE 0x2000000
#define UEFI_KERNEL_MAX (3u * 1024u * 1024u)
#define UEFI_MEMORY_MAP_CAPACITY (64u * 1024u)
#define UEFI_GOP_APERTURE (64u * 1024u * 1024u)
#define UEFI_AP_TRAMPOLINE_MAX 0x9ffffu
#define UEFI_ENTROPY_BYTES 32

enum { UEFI_LOADER_DATA = 2, UEFI_CONVENTIONAL_MEMORY = 7, UEFI_ACPI_RECLAIM = 9, UEFI_ACPI_NVS = 10 };

typedef struct UefiMemory {
    u32 type, padding;
    u64 physical, virtual_address, pages, attributes;
} UefiMemory;

typedef struct UefiBoot {
    const u8 *map;
    usize map_size, descriptor_size;
    u64 rsdp;
    u64 framebuffer, framebuffer_size;
    u32 width, height, pitch, pixel_format, ap_trampoline;
    bool entropy_available;
    u8 entropy[UEFI_ENTROPY_BYTES];
} UefiBoot;

_Static_assert(sizeof(UefiMemory) == 40, "UEFI memory descriptor prefix");

#endif
