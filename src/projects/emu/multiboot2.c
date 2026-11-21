#include "x86.h"

enum {
    ELF_HEADER = 64, PHDR = 56, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PF_X = 1,
    MB_SEARCH = 32768, MB_HEADER = 16, PAGE = 4096, LOW_END = 0x9fc00, MAX_LOAD = 32,
};

typedef struct Segment { u64 base, offset, file_bytes, bytes; } Segment;

static bool overlaps(u64 a, u64 an, u64 b, u64 bn) { return a < b + bn && b < a + an; }

static const char *boot_header(const u8 *image, usize bytes) {
    const u32 magic = 0xe85250d6;
    usize search = min_size(bytes, MB_SEARCH);
    for (usize i = 0; i + MB_HEADER <= search; i += 8) {
        const u8 *h = image + i;
        if (little_get(h, 4) != magic) continue;
        u32 arch = (u32)little_get(h + 4, 4), size = (u32)little_get(h + 8, 4);
        if (magic + arch + size + (u32)little_get(h + 12, 4)) continue;
        if (arch || size < MB_HEADER + 8 || size % 8 || size > search - i)
            return "invalid Multiboot 2 x86 header";
        for (u32 at = MB_HEADER; at < size;) {
            const u8 *t = h + at;
            u32 type = (u32)little_get(t, 2), flags = (u32)little_get(t + 2, 2), n = (u32)little_get(t + 4, 4);
            if (n < 8 || n > size - at || (flags & ~1u)) return "invalid Multiboot 2 header tag";
            if (!type) return n == 8 && !flags && at + 8 == size ? 0 : "invalid Multiboot 2 end tag";
            if (!(flags & 1)) return "unsupported required Multiboot 2 header tag";
            at += (n + 7) & ~7u;
        }
        return "missing Multiboot 2 end tag";
    }
    return "no valid Multiboot 2 header in the first 32768 bytes";
}

static void map_entry(u8 *p, u64 base, u64 bytes, u32 type) {
    little_put(p, 8, base);
    little_put(p + 8, 8, bytes);
    little_put(p + 16, 4, type);
    little_put(p + 20, 4, 0);
}

static void boot_info(u8 *p, usize ram_size) {
    enum { MAP = 24, ENTRIES = 3, ENTRY = 24, MAP_BYTES = 16 + ENTRIES * ENTRY, SIZE = MAP + MAP_BYTES + 8 };
    memset(p, 0, SIZE);
    little_put(p, 4, SIZE);
    little_put(p + 8, 4, 4); // Basic memory information tag.
    little_put(p + 12, 4, 16);
    little_put(p + 16, 4, LOW_END / KiB);
    little_put(p + 20, 4, (ram_size - MiB) / KiB);
    little_put(p + MAP, 4, 6); // Memory map tag.
    little_put(p + MAP + 4, 4, MAP_BYTES);
    little_put(p + MAP + 8, 4, ENTRY);
    map_entry(p + MAP + 16, 0, LOW_END, 1);
    map_entry(p + MAP + 16 + ENTRY, LOW_END, MiB - LOW_END, 2);
    map_entry(p + MAP + 16 + 2 * ENTRY, MiB, ram_size - MiB, 1);
    little_put(p + MAP + MAP_BYTES + 4, 4, 8);
}

const char *multiboot2_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize bytes) {
    if (ram_size <= MiB || bytes < ELF_HEADER || memcmp(image, "\x7f" "ELF", 4) ||
        image[4] != 2 || image[5] != 1 || image[6] != 1 ||
        little_get(image + 16, 2) != 2 || little_get(image + 18, 2) != 62 || little_get(image + 20, 4) != 1 ||
        little_get(image + 52, 2) != ELF_HEADER || little_get(image + 54, 2) != PHDR)
        return "expected static, little-endian x86-64 ELF executable";
    const char *error = boot_header(image, bytes);
    if (error) return error;

    u64 phoff = little_get(image + 32, 8), entry = little_get(image + 24, 8);
    u32 count = (u32)little_get(image + 56, 2);
    if (!count || count > MAX_LOAD || phoff < ELF_HEADER || phoff > bytes || count > (bytes - phoff) / PHDR)
        return "invalid ELF program header range";
    Segment segments[MAX_LOAD];
    u32 used = 0;
    bool entry_ok = false;
    for (u32 i = 0; i < count; i++) {
        const u8 *h = image + phoff + i * PHDR;
        u64 type = little_get(h, 4);
        if (type == PT_DYNAMIC || type == PT_INTERP) return "dynamic ELF images are unsupported";
        if (type != PT_LOAD) continue;
        Segment s = {little_get(h + 24, 8), little_get(h + 8, 8), little_get(h + 32, 8), little_get(h + 40, 8)};
        u64 align = little_get(h + 48, 8);
        if (s.base != little_get(h + 16, 8) || s.base > ram_size || s.bytes > ram_size - s.base ||
            s.base > 0xffffffffu || s.bytes > 0x100000000ull - s.base ||
            s.offset > bytes || s.file_bytes > bytes - s.offset || s.file_bytes > s.bytes ||
            (align > 1 && (!power_of_two(align) || ((s.base ^ s.offset) & (align - 1)))))
            return "invalid ELF load segment bounds or alignment";
        if (!s.bytes) continue;
        for (u32 j = 0; j < used; j++)
            if (overlaps(s.base, s.bytes, segments[j].base, segments[j].bytes)) return "overlapping ELF load segments";
        if ((little_get(h + 4, 4) & PF_X) && entry >= s.base && entry - s.base < s.file_bytes)
            entry_ok = true;
        segments[used++] = s;
    }
    if (!entry_ok) return "ELF entry is not in an executable file-backed segment";
    u32 info = 0x5000;
    while (info + PAGE <= LOW_END) {
        bool occupied = false;
        for (u32 i = 0; i < used; i++) occupied |= overlaps(info, PAGE, segments[i].base, segments[i].bytes);
        if (!occupied) break;
        info += PAGE;
    }
    if (info + PAGE > LOW_END) return "no free low-memory page for Multiboot 2 information";

    for (u32 i = 0; i < used; i++) {
        Segment s = segments[i];
        memcpy(ram + s.base, image + s.offset, s.file_bytes);
        memset(ram + s.base + s.file_bytes, 0, s.bytes - s.file_bytes);
    }
    boot_info(ram + info, ram_size);
    x86_init(x, ram, ram_size, (u32)entry);
    x->gpr[X86_AX] = 0x36d76289;
    x->gpr[X86_BX] = info;
    return 0;
}
