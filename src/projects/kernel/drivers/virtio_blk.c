#include "virtio_blk.h"
#include "kernel.h"
#include "kernel_boot.h"
#include "port.h"

enum {
    PCI_ADDR = 0xcf8, PCI_DATA = 0xcfc, FEATURES = 0, DRIVER_FEATURES = 4,
    QUEUE_PFN = 8, QUEUE_SIZE = 12, QUEUE_SELECT = 14, QUEUE_KICK = 16,
    STATUS = 18, CONFIG = 20, ACK = 1, DRIVER = 2, READY = 4,
    READ_ONLY = 1u << 5, NEXT = 1, DEVICE_WRITES = 2,
    SECTOR = 512, QUEUE_MAX = 256,
};
typedef struct Desc { u64 addr; u32 len; u16 flags, next; } Desc;
typedef struct Used { u32 head, len; } Used;
typedef struct Header { u32 type, reserved; u64 sector; } Header;
_Static_assert(sizeof(Desc) == 16 && sizeof(Header) == 16, "virtio block layout");

static _Alignas(4096) u8 queue[3 * 4096];
static _Alignas(4096) u8 buffer[BOOT_BLOCK_MAX];
static Header request;
static volatile u8 result;
static u16 ports, seen, size;
static usize capacity;
static bool failed;
static int claimed_slot = -1;

int virtio_blk_slot(void) { return failed ? -1 : claimed_slot; }

static u32 pci_read(u32 dev, u32 reg) {
    out32(PCI_ADDR, 0x80000000u | (dev << 11) | reg);
    return in32(PCI_DATA);
}

static i64 fail(const char *message) {
    // All DMA targets are kernel-owned and remain reserved after a device fault.
    out8(ports + STATUS, 0);
    failed = true;
    serial_text(message);
    return BOOT_BLOCK_ERROR;
}

i64 virtio_blk_size(void) {
    if (failed) return BOOT_BLOCK_ERROR;
    if (ports) return (i64)capacity;
    u32 device = 32;
    for (u32 n = 0; n < 32; n++) if (pci_read(n, 0) == 0x10011af4u) {
        if (device != 32) return BOOT_INVALID;
        device = n;
    }
    if (device == 32) return BOOT_NOT_FOUND;
    u32 bar = pci_read(device, 16);
    if (!(bar & 1) || !(bar & ~3u) || (bar & ~3u) > 0xffe0) return BOOT_INVALID;
    ports = (u16)(bar & ~3u);
    (void)pci_read(device, 4);
    out16(PCI_DATA, (u16)((in16(PCI_DATA) | 0x405u) & ~2u));
    out8(ports + STATUS, 0);
    out8(ports + STATUS, ACK);
    out8(ports + STATUS, ACK | DRIVER);
    if (!(in32(ports + FEATURES) & READ_ONLY)) return fail("kernel: virtio-blk refuses writable media\n");
    out32(ports + DRIVER_FEATURES, READ_ONLY);
    out16(ports + QUEUE_SELECT, 0);
    size = in16(ports + QUEUE_SIZE);
    if (size < 4 || size > QUEUE_MAX || (size & (size - 1)) || in32(ports + QUEUE_PFN))
        return fail("kernel: unsupported virtio-blk queue\n");
    u32 lo = in32(ports + CONFIG), hi = in32(ports + CONFIG + 4);
    u64 sectors = (u64)hi << 32 | lo;
    if (!sectors || sectors > ((1ull << 63) - 1) / SECTOR) return fail("kernel: invalid virtio-blk capacity\n");
    capacity = (usize)(sectors * SECTOR);
    *(u16 *)(queue + size * sizeof(Desc)) = 1; // No used-buffer interrupts; the request is bounded.
    out32(ports + QUEUE_PFN, (u32)((usize)queue >> 12));
    out8(ports + STATUS, ACK | DRIVER | READY);
    claimed_slot = (int)device;
    return (i64)capacity;
}

static bool transfer(usize offset, usize count) {
    Desc *desc = (Desc *)queue;
    u16 *avail = (u16 *)(queue + size * sizeof(Desc));
    usize used_offset = (size * (sizeof(Desc) + sizeof(u16)) + 6u + 4095u) & ~(usize)4095;
    u16 *used = (u16 *)(queue + used_offset);
    volatile Used *entries = (volatile Used *)(used + 2);
    request = (Header){.sector = offset / SECTOR};
    result = 0xff;
    desc[0] = (Desc){(u64)&request, sizeof request, NEXT, 1};
    desc[1] = (Desc){(u64)buffer, (u32)count, NEXT | DEVICE_WRITES, 2};
    desc[2] = (Desc){(u64)&result, sizeof result, DEVICE_WRITES, 0};
    avail[2 + seen % size] = 0;
    u16 expected = (u16)(seen + 1);
    __atomic_store_n(&avail[1], expected, __ATOMIC_RELEASE);
    out16(ports + QUEUE_KICK, 0);
    u64 start = clock_ns();
    u16 completed;
    while ((completed = __atomic_load_n(&used[1], __ATOMIC_ACQUIRE)) == seen) {
        if (clock_ns() - start >= 250000000) return false;
        cpu_relax();
    }
    bool ok = completed == expected && entries[seen % size].head == 0 &&
        entries[seen % size].len == count + sizeof result && result == 0;
    seen = completed;
    return ok;
}

i64 virtio_blk_read(usize offset, u8 *dst, usize size_bytes) {
    i64 ready = virtio_blk_size();
    if (ready < 0) return ready;
    if (offset > capacity || size_bytes > capacity - offset) return BOOT_INVALID;
    usize len = size_bytes;
    while (len) {
        usize skip = offset % SECTOR;
        usize take = min_size(len, sizeof buffer - skip);
        usize physical = (skip + take + SECTOR - 1) & ~(usize)(SECTOR - 1);
        if (!transfer(offset - skip, physical)) return fail("kernel: virtio-blk request failed or timed out\n");
        const u8 *src = buffer + skip;
        u8 *out = dst;
        usize copy = take;
        __asm__ volatile("rep movsb" : "+D"(out), "+S"(src), "+c"(copy) :: "memory");
#ifdef GREENFIELD_DOCS_TLS
        u8 *wipe = buffer;
        __asm__ volatile("rep stosb" : "+D"(wipe), "+c"(physical) : "a"(0u) : "memory");
#endif
        dst += take;
        offset += take;
        len -= take;
    }
    return (i64)size_bytes;
}
