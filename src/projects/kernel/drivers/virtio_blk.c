#include "virtio_blk.h"
#include "virtio_pci.h"
#include "kernel.h"
#include "kernel_boot.h"
#include "port.h"
#include "vm.h"

enum {
    FEATURES = 0, DRIVER_FEATURES = 4,
    QUEUE_PFN = 8, QUEUE_SIZE = 12, QUEUE_SELECT = 14, QUEUE_KICK = 16,
    STATUS = 18, CONFIG = 20, ACK = 1, DRIVER = 2, READY = 4,
    READ_ONLY = 1u << 5, MULTIQUEUE = 1u << 12, NEXT = 1, DEVICE_WRITES = 2,
    SECTOR = 512, QUEUE_MAX = 256, MAX_BLOCK_QUEUES = 2, CONFIG_NUM_QUEUES = 34,
};
typedef struct Desc { u64 addr; u32 len; u16 flags, next; } Desc;
typedef struct Used { u32 head, len; } Used;
typedef struct Header { u32 type, reserved; u64 sector; } Header;
_Static_assert(sizeof(Desc) == 16 && sizeof(Header) == 16, "virtio block layout");

typedef struct BlockQueue {
    _Alignas(4096) u8 ring[3 * 4096];
    VirtioQueue completion;
    u16 seen, size;
} BlockQueue;
static BlockQueue queues[MAX_BLOCK_QUEUES];
static _Alignas(4096) u8 buffer[BOOT_BLOCK_MAX];
static Header request;
static volatile u8 result;
static u16 ports, queue_count = 1, next_queue;
static usize capacity;
static bool failed;
static int claimed_slot = -1;
static VirtioPci modern;

bool virtio_blk_claims(u8 bus, u8 slot, u8 function) {
    return !failed && claimed_slot == slot && modern.dev.bus == bus && modern.dev.function == function;
}

static i64 fail(const char *message) {
    // All DMA targets are kernel-owned and remain reserved after a device fault.
    if (modern.common) (void)virtio_reset(&modern);
    else if (ports) out8(ports + STATUS, 0);
    failed = true;
    serial_text(message);
    return BOOT_BLOCK_ERROR;
}

static usize used_offset(usize size) {
    return (size * (sizeof(Desc) + sizeof(u16)) + 6u + 4095u) & ~(usize)4095;
}

i64 virtio_blk_size(void) {
    if (failed) return BOOT_BLOCK_ERROR;
    if (capacity) return (i64)capacity;
    int mode = virtio_find(&modern, 2);
    if (mode == VIRTIO_ABSENT) return BOOT_NOT_FOUND;
    if (mode == VIRTIO_INVALID) return fail("kernel: invalid virtio-blk PCI capabilities\n");
    if (mode == VIRTIO_MODERN) {
        if (!virtio_begin(&modern)) return fail("kernel: virtio-blk MSI-X setup failed\n");
    } else {
        u32 bar = pci_read32(&modern.dev, 16);
        if (!(bar & 1) || !(bar & ~3u) || (bar & ~3u) > 0xffe0) return BOOT_INVALID;
        ports = (u16)(bar & ~3u);
        pci_write16(&modern.dev, 4, (u16)((pci_read32(&modern.dev, 4) | 0x405u) & ~2u));
        out8(ports + STATUS, 0);
        out8(ports + STATUS, ACK | DRIVER);
    }
    u64 features = mode == VIRTIO_MODERN ? virtio_features(&modern) : in32(ports + FEATURES);
    if (!(features & READ_ONLY))
        return fail("kernel: virtio-blk refuses writable media\n");
    u64 sectors = 0;
    if (mode == VIRTIO_MODERN) {
        u8 capacity_bytes[8];
        if ((features & MULTIQUEUE) && modern.msix.count >= MAX_BLOCK_QUEUES) {
            u8 count[2];
            if (!virtio_config_read(&modern, CONFIG_NUM_QUEUES, count, sizeof count))
                return fail("kernel: invalid virtio-blk queue count\n");
            if ((count[0] | (u16)count[1] << 8) >= MAX_BLOCK_QUEUES) queue_count = MAX_BLOCK_QUEUES;
        }
        if (!virtio_negotiate(&modern, READ_ONLY | (queue_count > 1 ? MULTIQUEUE : 0u)) ||
            !virtio_config_read(&modern, 0, capacity_bytes, sizeof capacity_bytes))
            return fail("kernel: virtio-blk feature or capacity negotiation failed\n");
        for (u32 i = 0; i < 8; i++) sectors |= (u64)capacity_bytes[i] << (8 * i);
    } else {
        out32(ports + DRIVER_FEATURES, READ_ONLY);
        out16(ports + QUEUE_SELECT, 0);
        queues[0].size = in16(ports + QUEUE_SIZE);
        sectors = (u64)in32(ports + CONFIG + 4) << 32 | in32(ports + CONFIG);
    }
    if (!sectors || sectors > ((1ull << 63) - 1) / SECTOR) return fail("kernel: invalid virtio-blk capacity\n");
    if (mode == VIRTIO_MODERN) {
        u32 cpus = irq_cpu_count();
        for (u16 i = 0; i < queue_count; i++) {
            BlockQueue *q = &queues[i];
            u16 size = (u16)min_size(virtio_queue_max(&modern, i), QUEUE_MAX);
            u32 cpu = (cpus - 1 + (u32)i) % cpus;
            if (size < 4 || !virtio_queue_init(&modern, &q->completion, i, size, cpu,
                    q->ring, q->ring + size * sizeof(Desc), q->ring + used_offset(size)))
                return fail("kernel: virtio-blk queue MSI-X setup failed\n");
            q->size = size;
        }
        if (!virtio_ready(&modern)) return fail("kernel: virtio-blk queue MSI-X setup failed\n");
        serial_text(queue_count > 1 ? "kernel: virtio-blk modern PCI MMIO + MSI-X (2 queues)\n" :
                                     "kernel: virtio-blk modern PCI MMIO + MSI-X (1 queue)\n");
    } else {
        u8 *queue = queues[0].ring;
        u16 size = queues[0].size;
        if (size < 4 || size > QUEUE_MAX || (size & (size - 1)) || in32(ports + QUEUE_PFN))
            return fail("kernel: unsupported virtio-blk queue\n");
        *(u16 *)(queue + size * sizeof(Desc)) = 1;
        out32(ports + QUEUE_PFN, (u32)((usize)queue >> 12));
        out8(ports + STATUS, ACK | DRIVER | READY);
    }
    capacity = (usize)(sectors * SECTOR);
    claimed_slot = modern.dev.slot;
    return (i64)capacity;
}

static bool transfer(usize offset, usize count) {
    BlockQueue *q = &queues[next_queue];
    next_queue = (u16)((next_queue + 1) % queue_count);
    u8 *queue = q->ring;
    u16 size = q->size, seen = q->seen;
    Desc *desc = (Desc *)queue;
    u16 *avail = (u16 *)(queue + size * sizeof(Desc));
    u16 *used = (u16 *)(queue + used_offset(size));
    volatile Used *entries = (volatile Used *)(used + 2);
    request = (Header){.sector = offset / SECTOR};
    result = 0xff;
    desc[0] = (Desc){(u64)&request, sizeof request, NEXT, 1};
    desc[1] = (Desc){(u64)buffer, (u32)count, NEXT | DEVICE_WRITES, 2};
    desc[2] = (Desc){(u64)&result, sizeof result, DEVICE_WRITES, 0};
    avail[2 + seen % size] = 0;
    u16 expected = (u16)(seen + 1);
    u64 previous_irq = load_acquire(&q->completion.interrupts);
    __atomic_store_n(&avail[1], expected, __ATOMIC_RELEASE);
    if (modern.common) virtio_notify(&q->completion);
    else out16(ports + QUEUE_KICK, 0);
    u64 start = clock_ns();
    u16 completed;
    while ((completed = __atomic_load_n(&used[1], __ATOMIC_ACQUIRE)) == seen ||
           (modern.common && load_acquire(&q->completion.interrupts) == previous_irq)) {
        if (clock_ns() - start >= 250000000) return false;
        if (modern.common) __asm__ volatile("sti; nop; cli" ::: "memory");
        else cpu_relax();
    }
    bool ok = completed == expected && entries[seen % size].head == 0 &&
        entries[seen % size].len == count + sizeof result && result == 0;
    q->seen = completed;
    return ok;
}

i64 virtio_blk_read(const VmSpace *vm, usize offset, usize dst, usize size_bytes) {
    i64 ready = virtio_blk_size();
    if (ready < 0) return ready;
    if (offset > capacity || size_bytes > capacity - offset) return BOOT_INVALID;
    usize len = size_bytes;
    while (len) {
        usize skip = offset % SECTOR;
        usize take = min_size(len, sizeof buffer - skip);
        usize physical = (skip + take + SECTOR - 1) & ~(usize)(SECTOR - 1);
        if (!transfer(offset - skip, physical)) return fail("kernel: virtio-blk request failed or timed out\n");
        bool copied = copy_to_user(vm, dst, buffer + skip, take);
#ifdef GREENFIELD_DOCS_TLS
        u8 *wipe = buffer;
        __asm__ volatile("rep stosb" : "+D"(wipe), "+c"(physical) : "a"(0u) : "memory");
#endif
        if (!copied) return BOOT_INVALID;
        dst += take;
        offset += take;
        len -= take;
    }
    return (i64)size_bytes;
}
