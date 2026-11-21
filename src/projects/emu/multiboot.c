#include "x86.h"

enum { INFO = 0x5000, MAP = 0x5100, MAP_ENTRY = 24, HEADER = 32, SEARCH = 8192 };
static const u32 magic = 0x1badb002, boot_magic = 0x2badb002;

static void map_entry(u8 *p, u64 base, u64 size, u32 type) {
    little_put(p, 4, MAP_ENTRY - 4);
    little_put(p + 4, 8, base);
    little_put(p + 12, 8, size);
    little_put(p + 20, 4, type);
}

const char *multiboot_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize image_size) {
    usize scan = min_size(image_size, SEARCH);
    if (ram_size <= MiB || scan < HEADER) return "image or guest RAM is too small";
    usize at;
    for (at = 0; at <= scan - HEADER; at += 4) {
        const u8 *h = image + at;
        if (little_get(h, 4) == magic && (u32)little_get(h + 4, 4) +
                (u32)little_get(h + 8, 4) + magic == 0) break;
    }
    if (at > scan - HEADER) return "no valid Multiboot 1 header in the first 8192 bytes";
    const u8 *h = image + at;
    u32 flags = (u32)little_get(h + 4, 4);
    if (!(flags & 0x10000) || (flags & ~0x10003u)) return "unsupported Multiboot header flags (need flat load addresses)";

    u64 header = little_get(h + 12, 4), load = little_get(h + 16, 4),
        end = little_get(h + 20, 4), bss = little_get(h + 24, 4), entry = little_get(h + 28, 4);
    if (load < MiB || load >= ram_size || header < load || header - load > at)
        return "invalid Multiboot header or load address";
    usize offset = at - (usize)(header - load);
    if (!end) {
        if (image_size - offset > ram_size - load) return "Multiboot payload exceeds guest RAM";
        end = load + image_size - offset;
    }
    if (!bss) bss = end;
    if (end < load || end - load > image_size - offset || bss < end || bss > ram_size ||
        header > end || end - header < HEADER || entry < load || entry >= end)
        return "invalid Multiboot payload, BSS or entry bounds";

    memcpy(ram + load, image + offset, end - load);
    memset(ram + end, 0, bss - end);
    memset(ram + INFO, 0, MAP - INFO);
    little_put(ram + INFO, 4, (1u << 6) | 1u);
    little_put(ram + INFO + 4, 4, 639);
    little_put(ram + INFO + 8, 4, (ram_size - MiB) / KiB);
    little_put(ram + INFO + 44, 4, 3 * MAP_ENTRY);
    little_put(ram + INFO + 48, 4, MAP);
    map_entry(ram + MAP, 0, 0x9fc00, 1);
    map_entry(ram + MAP + MAP_ENTRY, 0x9fc00, MiB - 0x9fc00, 2);
    map_entry(ram + MAP + 2 * MAP_ENTRY, MiB, ram_size - MiB, 1);
    x86_init(x, ram, ram_size, (u32)entry);
    x->gpr[X86_AX] = boot_magic;
    x->gpr[X86_BX] = INFO;
    return 0;
}
