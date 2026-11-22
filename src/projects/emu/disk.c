#include "pc.h"

enum { DISK_REGS = 4096, SECTOR = 512, QUEUE_MAX = 128, DESC_SIZE = 16, NEXT = 1, WRITABLE = 2, RO = 32 };
typedef struct Span { u64 address; u32 length; } Span;
typedef struct Descriptor { Span span; u16 flags, next; } Descriptor;

static bool range(const X86 *x, u64 address, usize n) {
    return address <= x->ram_size && n <= x->ram_size - address;
}

static bool dma_number(X86 *x, u64 address, u32 n, u64 value) {
    u8 bytes[8];
    little_put(bytes, n, value);
    return x86_dma_write(x, address, bytes, n);
}

static Descriptor descriptor(const u8 *entry) {
    return (Descriptor){{little_get(entry, 8), (u32)little_get(entry + 8, 4)},
        (u16)little_get(entry + 12, 2), (u16)little_get(entry + 14, 2)};
}

static bool complete(Pc *pc, u64 table, u32 head, u32 *written) {
    VirtioDisk *disk = &pc->disk;
    X86 *x = pc->cpu;
    if (head >= disk->num) return false;
    Descriptor header = descriptor(x->ram + table + head * DESC_SIZE);
    if (header.flags != NEXT || header.span.length < 16 || !range(x, header.span.address, 16)) return false;
    const u8 *request = x->ram + header.span.address;
    u32 type = (u32)little_get(request, 4);
    u64 sector = little_get(request + 8, 8);

    Span data[QUEUE_MAX];
    u32 index = header.next, count = 0;
    u64 length = 0;
    Span status = {0};
    for (u32 hops = 1; hops < disk->num; hops++) {
        if (index >= disk->num) return false;
        Descriptor d = descriptor(x->ram + table + index * DESC_SIZE);
        if (!range(x, d.span.address, d.span.length)) return false;
        if (d.flags == WRITABLE && d.span.length) { status = d.span; break; }
        if ((d.flags != NEXT && d.flags != (NEXT | WRITABLE)) ||
            (type == 0 && d.flags != (NEXT | WRITABLE))) return false;
        data[count++] = d.span;
        length += d.span.length;
        index = d.next;
    }
    if (!status.length) return false;
    u8 result = type == 0 || type == 1 ? 1 : 2; // IOERR or UNSUPP; never write the host image.
    *written = 1;
    if (type == 0 && sector <= disk->size / SECTOR && length && length % SECTOR == 0 &&
        length <= disk->size - sector * SECTOR) {
        u64 at = sector * SECTOR;
        for (u32 i = 0; i < count; i++) {
            Span span = data[i];
            if (!x86_dma_write(x, span.address, disk->image + at, span.length)) return false;
            at += span.length;
        }
        disk->bytes_read += length;
        *written += (u32)length;
        result = 0;
    }
    disk->requests++;
    return dma_number(x, status.address, 1, result);
}

static bool notify(Pc *pc) {
    VirtioDisk *disk = &pc->disk;
    X86 *x = pc->cpu;
    if (!(disk->status & 4) || (disk->status & 0xc0) || !disk->pfn || !disk->num || !disk->align ||
        !disk->page_size) return false;
    u64 table = (u64)disk->pfn * disk->page_size, avail = table + disk->num * DESC_SIZE;
    u64 used = (avail + 4 + 2 * disk->num + disk->align - 1) & ~((u64)disk->align - 1);
    if (!range(x, table, disk->num * DESC_SIZE) || !range(x, avail, 4 + 2 * disk->num) ||
        !range(x, used, 4 + 8 * disk->num)) return false;
    u16 end = (u16)little_get(x->ram + avail + 2, 2);
    u32 pending = (u16)(end - disk->avail_idx);
    if (pending > disk->num) return false;
    bool no_irq = (little_get(x->ram + avail, 2) & 1) != 0;
    for (u32 i = 0; i < pending; i++) {
        u32 head = (u32)little_get(x->ram + avail + 4 + (disk->avail_idx % disk->num) * 2, 2), written;
        u64 slot = used + 4 + (disk->used_idx % disk->num) * 8;
        if (!complete(pc, table, head, &written) ||
            !dma_number(x, slot, 8, (u64)written << 32 | head) ||
            !dma_number(x, used + 2, 2, ++disk->used_idx)) return false;
        disk->avail_idx++;
    }
    if (pending && !no_irq && !disk->interrupt) {
        disk->interrupt = 1;
        pc_irq_line(pc, IRQ_DISK, true);
    }
    return true;
}

static bool disk_read(VirtioDisk *disk, u32 offset, u32 width, u64 *value) {
    if (offset >= 0x100 && offset < 0x140 && (width == 1 || width == 2 || width == 4 || width == 8)) {
        u8 config[64] = {0};
        if (width > sizeof config - (offset - 0x100)) return false;
        little_put(config, 8, disk->size / SECTOR);
        *value = little_get(config + offset - 0x100, width);
        return true;
    }
    if (width != 4) return false;
    switch (offset) {
    case 0x000: *value = 0x74726976; break;
    case 0x004: *value = 1; break; // Legacy split-ring MMIO.
    case 0x008: *value = 2; break;
    case 0x00c: *value = 0x554d4551; break;
    case 0x010: *value = disk->feature_sel ? 0 : RO; break;
    case 0x034: *value = disk->queue_sel ? 0 : QUEUE_MAX; break;
    case 0x040: *value = disk->queue_sel ? 0 : disk->pfn; break;
    case 0x060: *value = disk->interrupt; break;
    case 0x070: *value = disk->status; break;
    default: return false;
    }
    return true;
}

static bool disk_write(Pc *pc, u32 offset, u32 value) {
    VirtioDisk *disk = &pc->disk;
    switch (offset) {
    case 0x014: disk->feature_sel = value; return true;
    case 0x020:
        if (disk->driver_sel ? value != 0 : (value & ~(u32)RO) != 0) return false;
        if (!disk->driver_sel) disk->driver_ro = (value & RO) != 0;
        return true;
    case 0x024: disk->driver_sel = value; return true;
    case 0x028: if (value != 4096) return false; disk->page_size = value; return true;
    case 0x030: disk->queue_sel = value; return true;
    case 0x038:
        if (disk->queue_sel || !power_of_two(value) || value > QUEUE_MAX || disk->pfn) return false;
        disk->num = value;
        return true;
    case 0x03c:
        if (disk->queue_sel || value != 4096 || disk->pfn) return false;
        disk->align = value;
        return true;
    case 0x040:
        if (disk->queue_sel || (value && (disk->pfn || !disk->num || !disk->align || !disk->page_size ||
            !range(pc->cpu, (u64)value * disk->page_size, 1)))) return false;
        disk->pfn = value;
        disk->avail_idx = disk->used_idx = 0;
        return true;
    case 0x050: return value == 0 && notify(pc);
    case 0x064:
        disk->interrupt &= ~value;
        if (!disk->interrupt) pc_irq_line(pc, IRQ_DISK, false);
        return true;
    case 0x070:
        if (!value) {
            pc_irq_line(pc, IRQ_DISK, false);
            *disk = (VirtioDisk){.image = disk->image, .size = disk->size,
                .page_size = disk->page_size, .requests = disk->requests, .bytes_read = disk->bytes_read};
        } else {
            if ((value & 4) && (!disk->driver_ro || !disk->pfn)) return false;
            disk->status = value & 0x8f;
        }
        return true;
    default: return false;
    }
}

static bool disk_access(void *bus, u32 offset, u32 width, bool write, u64 *value) {
    Pc *pc = bus;
    return write ? width == 4 && disk_write(pc, offset, (u32)*value) : disk_read(&pc->disk, offset, width, value);
}

bool pc_attach_disk(Pc *pc, const u8 *image, usize size) {
    if (!image || size < SECTOR || size % SECTOR || pc->cpu->ram_size > PC_DISK_BASE || pc->cpu->mmio_size)
        return false;
    pc->disk = (VirtioDisk){.image = image, .size = size};
    pc->cpu->mmio = disk_access;
    pc->cpu->mmio_base = PC_DISK_BASE;
    pc->cpu->mmio_size = DISK_REGS;
    for (u32 i = 1; i < pc->cpu_count; i++) {
        pc->cpu[i].mmio = disk_access;
        pc->cpu[i].mmio_base = PC_DISK_BASE;
        pc->cpu[i].mmio_size = DISK_REGS;
    }
    return true;
}
