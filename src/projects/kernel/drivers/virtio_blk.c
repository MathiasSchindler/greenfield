#include "block.h"
#include "virtio_pci.h"
#include "dma.h"
#include "kernel.h"
#include "kernel_boot.h"
#include "port.h"
#include "vm.h"

enum {
    FEATURES = 0, DRIVER_FEATURES = 4,
    QUEUE_PFN = 8, QUEUE_SIZE = 12, QUEUE_SELECT = 14, QUEUE_KICK = 16,
    STATUS = 18, CONFIG = 20, ACK = 1, DRIVER = 2, READY = 4,
    READ_ONLY = 1u << 5, FLUSH = 1u << 9, MULTIQUEUE = 1u << 12, NEXT = 1, DEVICE_WRITES = 2,
    SECTOR = 512, QUEUE_MAX = 256, MAX_BLOCK_QUEUES = 2, CONFIG_NUM_QUEUES = 34,
    REQUEST_TIMEOUT_NS = 250000000,
};
typedef struct Desc { u64 addr; u32 len; u16 flags, next; } Desc;
typedef struct Used { u32 head, len; } Used;
typedef struct Header { u32 type, reserved; u64 sector; } Header;
typedef struct BlockRequest { Header header; volatile u8 status; } BlockRequest;
_Static_assert(sizeof(Desc) == 16 && sizeof(Header) == 16, "virtio block layout");

typedef struct BlockQueue {
    DmaBuffer ring, bounce, command;
    VirtioQueue completion;
    BlockWait wait;
    u16 seen, size;
    const VmSpace *owner;
    u64 token, deadline;
    u32 kind, count, skip, requested;
} BlockQueue;
static BlockQueue queues[MAX_BLOCK_QUEUES];
static u16 ports, queue_count = 1, next_queue;
static usize capacity;
static u64 next_token;
static bool failed, writable;
static int claimed_slot = -1;
static VirtioPci modern;

u8 block_pci_driver(u8 bus, u8 slot, u8 function) {
    return !failed && claimed_slot == slot && modern.dev.bus == bus && modern.dev.function == function ?
        BOOT_PCI_VIRTIO_BLOCK : BOOT_PCI_UNCLAIMED;
}

void block_shutdown(void) {
    bool stopped = true;
    if (modern.common) stopped = virtio_reset(&modern);
    else if (ports) {
        out8(ports + STATUS, 0);
        u64 start = clock_ns();
        while (in8(ports + STATUS) && clock_ns() - start < 100000000) cpu_relax();
        stopped = !in8(ports + STATUS);
        pci_write16(&modern.dev, 4, (u16)(pci_read32(&modern.dev, 4) & ~4u));
        ports = 0;
    }
    if (!stopped) serial_text("kernel: virtio-blk reset unconfirmed; DMA pages quarantined\n");
    for (u16 i = 0; i < MAX_BLOCK_QUEUES; i++) {
        BlockQueue *q = &queues[i];
        block_irq_wake(&q->wait);
        dma_release(&q->ring, stopped);
        dma_release(&q->bounce, stopped);
        dma_release(&q->command, stopped);
        u8 *bytes = (u8 *)q;
        usize len = sizeof *q;
        __asm__ volatile("rep stosb" : "+D"(bytes), "+c"(len) : "a"(0u) : "memory");
    }
    capacity = 0;
    queue_count = 1;
    next_queue = 0;
    writable = false;
    claimed_slot = -1;
}

static i64 fail(const char *message) {
    block_shutdown();
    failed = true;
    serial_text(message);
    return BOOT_BLOCK_ERROR;
}

static usize used_offset(usize size) {
    return (size * (sizeof(Desc) + sizeof(u16)) + 6u + PAGE - 1) & ~(usize)(PAGE - 1);
}

static bool map_buffer(DmaBuffer *buffer, usize size, DmaDirection direction) {
    return dma_alloc(buffer, size) && dma_map(buffer, &modern.dev, direction);
}

static bool map_queue(BlockQueue *q, u16 size) {
    return map_buffer(&q->ring, used_offset(size) + 6 + size * sizeof(Used), DMA_BIDIRECTIONAL) &&
           map_buffer(&q->bounce, BOOT_BLOCK_MAX, writable ? DMA_BIDIRECTIONAL : DMA_FROM_DEVICE) &&
           map_buffer(&q->command, sizeof(BlockRequest), DMA_BIDIRECTIONAL);
}

i64 block_size(void) {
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
    if (!(features & READ_ONLY)) {
#ifdef GREENFIELD_BLOCK_TEST
        if (mode != VIRTIO_MODERN || !(features & FLUSH))
            return fail("kernel: writable virtio-blk requires modern PCI and flush support\n");
        writable = true;
#else
        return fail("kernel: virtio-blk refuses writable media\n");
#endif
    }
    u64 sectors = 0;
    if (mode == VIRTIO_MODERN) {
        u8 capacity_bytes[8];
        if ((features & MULTIQUEUE) && modern.msix.count >= MAX_BLOCK_QUEUES) {
            u8 count[2];
            if (!virtio_config_read(&modern, CONFIG_NUM_QUEUES, count, sizeof count))
                return fail("kernel: invalid virtio-blk queue count\n");
            if ((count[0] | (u16)count[1] << 8) >= MAX_BLOCK_QUEUES) queue_count = MAX_BLOCK_QUEUES;
        }
        if (!virtio_negotiate(&modern, (writable ? FLUSH : READ_ONLY) | (queue_count > 1 ? MULTIQUEUE : 0u)) ||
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
            if (size < 4 || (size & (size - 1)) || !map_queue(q, size))
                return fail("kernel: virtio-blk DMA queue unavailable\n");
            usize avail = size * sizeof(Desc), used = used_offset(size);
            q->completion.wake = block_irq_wake;
            q->completion.wake_context = &q->wait;
            if (!virtio_queue_init(&modern, &q->completion, i, size, cpu,
                    dma_address(&q->ring, 0, avail), dma_address(&q->ring, avail, used - avail),
                    dma_address(&q->ring, used, q->ring.size - used)))
                return fail("kernel: virtio-blk queue MSI-X setup failed\n");
            q->size = size;
        }
        if (!virtio_ready(&modern)) return fail("kernel: virtio-blk queue MSI-X setup failed\n");
        serial_text(queue_count > 1 ? "kernel: virtio-blk modern PCI MMIO + MSI-X (2 queues)\n" :
                                     "kernel: virtio-blk modern PCI MMIO + MSI-X (1 queue)\n");
    } else {
        BlockQueue *q = &queues[0];
        u16 size = q->size;
        if (size < 4 || size > QUEUE_MAX || (size & (size - 1)) || in32(ports + QUEUE_PFN))
            return fail("kernel: unsupported virtio-blk queue\n");
        if (!map_queue(q, size)) return fail("kernel: virtio-blk DMA queue unavailable\n");
        *(u16 *)(q->ring.cpu + size * sizeof(Desc)) = 1;
        out32(ports + QUEUE_PFN, (u32)(dma_address(&q->ring, 0, q->ring.size) / PAGE));
        out8(ports + STATUS, ACK | DRIVER | READY);
    }
    capacity = (usize)(sectors * SECTOR);
    claimed_slot = modern.dev.slot;
    return (i64)capacity;
}

static void issue(BlockQueue *q, const VmSpace *owner, u64 token, u32 kind, u64 offset, u32 len) {
    Desc *desc = (Desc *)q->ring.cpu;
    u16 *avail = (u16 *)(q->ring.cpu + q->size * sizeof(Desc));
    BlockRequest *request = (BlockRequest *)q->command.cpu;
    u32 skip = (u32)(offset % SECTOR);
    u32 count = (len + skip + SECTOR - 1) & ~(u32)(SECTOR - 1);
    request->header = (Header){.type = kind == BOOT_BLOCK_FLUSH ? 4u : kind, .sector = offset / SECTOR};
    request->status = 0xff;
    desc[0] = (Desc){dma_address(&q->command, 0, sizeof(Header)), sizeof(Header), NEXT, 1};
    if (kind != BOOT_BLOCK_FLUSH)
        desc[1] = (Desc){dma_address(&q->bounce, 0, count), count,
            NEXT | (kind == BOOT_BLOCK_IN ? DEVICE_WRITES : 0), 2};
    desc[kind == BOOT_BLOCK_FLUSH ? 1 : 2] =
        (Desc){dma_address(&q->command, __builtin_offsetof(BlockRequest, status), 1), 1, DEVICE_WRITES, 0};
    q->owner = owner;
    q->token = token;
    q->kind = kind;
    q->skip = skip;
    q->requested = len;
    q->count = count;
    q->deadline = clock_ns() + REQUEST_TIMEOUT_NS;
    avail[2 + q->seen % q->size] = 0;
    __atomic_store_n(&avail[1], (u16)(q->seen + 1), __ATOMIC_RELEASE);
    if (modern.common) virtio_notify(&q->completion);
    else out16(ports + QUEUE_KICK, 0);
}

static i64 completion(BlockQueue *q) {
    const u16 *used = (const u16 *)(q->ring.cpu + used_offset(q->size));
    u16 completed = __atomic_load_n(&used[1], __ATOMIC_ACQUIRE);
    if (completed == q->seen) {
        if (clock_ns() >= q->deadline) return fail("kernel: virtio-blk request timed out\n");
        return BOOT_BLOCK_BUSY;
    }
    const volatile Used *entries = (const volatile Used *)(used + 2);
    const BlockRequest *request = (const BlockRequest *)q->command.cpu;
    u32 len = q->kind == BOOT_BLOCK_IN ? q->count + 1 : 1;
    if (completed != (u16)(q->seen + 1) || entries[q->seen % q->size].head ||
        entries[q->seen % q->size].len != len || request->status != 0)
        return fail("kernel: virtio-blk invalid or failed completion\n");
    return q->count;
}

static void retire(BlockQueue *q) {
#ifdef GREENFIELD_DOCS_TLS
    u8 *wipe = q->bounce.cpu;
    usize len = q->count;
    __asm__ volatile("rep stosb" : "+D"(wipe), "+c"(len) : "a"(0u) : "memory");
#endif
    q->seen++;
    q->deadline = q->token = 0;
    q->owner = 0;
}

static BlockQueue *acquire_queue(u32 kind) {
    for (u16 i = 0; i < queue_count; i++) {
        BlockQueue *q = &queues[i];
        if (!q->deadline) continue;
        if (!q->owner) {
            i64 rc = completion(q);
            if (rc == BOOT_BLOCK_ERROR) return 0;
            if (rc >= 0) { retire(q); continue; }
        }
        if (q->kind == BOOT_BLOCK_FLUSH || kind == BOOT_BLOCK_FLUSH) return 0;
    }
    for (u16 i = 0; i < queue_count; i++) {
        BlockQueue *q = &queues[next_queue];
        next_queue = (u16)((next_queue + 1) % queue_count);
        if (!q->deadline) return q;
    }
    return 0;
}

i64 block_submit(const VmSpace *vm, const BootBlockSubmit *req) {
    u32 skip = (u32)(req->offset % SECTOR);
    if (req->kind > BOOT_BLOCK_FLUSH || (req->kind != BOOT_BLOCK_OUT && req->buffer) ||
        (req->kind == BOOT_BLOCK_FLUSH ? req->offset || req->size :
         !req->size || req->size > BOOT_BLOCK_MAX - skip ||
         (req->kind == BOOT_BLOCK_OUT && (skip || req->size % SECTOR))))
        return BOOT_INVALID;
    i64 ready = block_size();
    if (ready < 0) return ready;
    if (req->kind != BOOT_BLOCK_IN && !writable) return BOOT_UNSUPPORTED;
    if (req->offset > capacity || req->size > capacity - req->offset) return BOOT_INVALID;
    if (next_token == ((1ull << 63) - 1)) return BOOT_NO_SPACE;
    BlockQueue *q = acquire_queue(req->kind);
    if (!q) return failed ? BOOT_BLOCK_ERROR : BOOT_BLOCK_BUSY;
    if (req->kind == BOOT_BLOCK_OUT && !copy_from_user(vm, q->bounce.cpu, (usize)req->buffer, req->size))
        return BOOT_INVALID;
    issue(q, vm, ++next_token, req->kind, req->offset, req->size);
    return (i64)q->token;
}

i64 block_collect(const VmSpace *vm, const BootBlockCollect *req) {
    if (failed) return BOOT_BLOCK_ERROR;
    if (!req->token) return BOOT_INVALID;
    for (u16 i = 0; i < queue_count; i++) {
        BlockQueue *q = &queues[i];
        if (q->owner != vm || q->token != req->token) continue;
        if (req->buffer ? q->kind != BOOT_BLOCK_IN || req->size != q->requested : req->size != 0)
            return BOOT_INVALID;
        i64 rc = completion(q);
        if (rc < 0) return rc;
        bool copied = !req->buffer || copy_to_user(vm, (usize)req->buffer, q->bounce.cpu + q->skip, req->size);
        rc = copied ? (i64)q->requested : BOOT_INVALID;
        retire(q);
        return rc;
    }
    return BOOT_INVALID;
}

void block_detach(const VmSpace *vm) {
    for (u16 i = 0; i < queue_count; i++)
        if (queues[i].owner == vm) queues[i].owner = 0;
}

i64 block_read(const VmSpace *vm, usize offset, usize dst, usize size_bytes) {
    i64 ready = block_size();
    if (ready < 0) return ready;
    if (offset > capacity || size_bytes > capacity - offset) return BOOT_INVALID;
    for (usize done = 0; done < size_bytes;) {
        usize take = min_size(size_bytes - done, BOOT_BLOCK_MAX - (offset + done) % SECTOR);
        BootBlockSubmit submit = {.offset = offset + done, .size = (u32)take, .kind = BOOT_BLOCK_IN};
        i64 token = block_submit(vm, &submit);
        if (token < 0) return token;
        BootBlockCollect req = {.token = (u64)token, .buffer = (void *)(dst + done), .size = take};
        BlockQueue *q = 0;
        for (u16 i = 0; i < queue_count; i++)
            if (queues[i].token == (u64)token) { q = &queues[i]; break; }
        if (!q) panic("virtio-blk: issued token has no queue");
        bool irq = modern.common != 0;
        block_wait_arm(&q->wait, irq);
        i64 rc;
        while ((rc = block_collect(vm, &req)) == BOOT_BLOCK_BUSY)
            block_wait_pause(irq, q->deadline);
        block_wait_disarm(&q->wait, irq);
        if (rc < 0) return rc;
        done += take;
    }
    return (i64)size_bytes;
}
