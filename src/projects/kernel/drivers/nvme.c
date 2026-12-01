#include "block.h"
#include "dma.h"
#include "kernel.h"
#include "pci_irq.h"
#include "vm.h"

enum {
    CAP = 0, CC = 0x14, CSTS = 0x1c, AQA = 0x24, ASQ = 0x28, ACQ = 0x30, DB = 0x1000,
    ENABLE = 1, READY = 1, FATAL = 2,
    ADMIN_CREATE_SQ = 1, ADMIN_CREATE_CQ = 5, ADMIN_IDENTIFY = 6, ADMIN_SET_FEATURE = 9,
    CMD_FLUSH = 0, CMD_WRITE = 1, CMD_READ = 2, ADMIN_DEPTH = 4, IO_DEPTH = 32,
    CLASS_NVME = 0x010802, MAX_IO_QUEUES = BOOT_MAX_CPUS
};

typedef struct Command {
    u32 op, nsid;
    u64 reserved, metadata, prp1, prp2;
    u32 data[6];
} Command;

typedef struct Result {
    u32 value, reserved;
    u16 sq_head, sq_id, id, status;
} Result;

_Static_assert(sizeof(Command) == 64 && sizeof(Result) == 16, "NVMe descriptor layout");

typedef struct Request {
    DmaBuffer payload, prps;
    const VmSpace *owner;
    u64 token, deadline;
    u32 kind, len, skip, value;
    u16 status;
} Request;

typedef struct Queue {
    DmaBuffer sq, cq;
    IrqRoute irq;
    BlockWait wait;
    Request req[IO_DEPTH - 1];
    u16 id, head, tail, depth, phase;
} Queue;

static Queue admin, io[MAX_IO_QUEUES];
static PciDevice device;
static PciMsix msix;
static volatile u8 *mmio, *doorbells;
static const VmSpace *lease;
static usize stride, capacity;
static u64 timeout_ns, next_token;
static u32 nsid, lba_size, max_io, queue_count, next_queue;
static bool owned, failed, readonly;

static void find_device(const PciDevice *dev) {
    if (dev->class_code != CLASS_NVME) return;
    if (!device.vendor) device = *dev;
    else failed = true;
}

static bool wait_ready(bool ready) {
    u64 start = clock_ns();
    do {
        u32 status = *(volatile u32 *)(mmio + CSTS);
        if (((status & READY) != 0) == ready && (!ready || !(status & FATAL))) return true;
        if (ready && (status & FATAL)) break;
        cpu_relax();
    } while (clock_ns() - start < timeout_ns);
    return false;
}

static void release_queue(Queue *q, bool stopped) {
    if (q->irq.cpu) irq_release(&q->irq);
    block_irq_wake(&q->wait);
    dma_release(&q->sq, stopped);
    dma_release(&q->cq, stopped);
    for (u16 i = 0; i + 1 < q->depth; i++) {
        Request *r = &q->req[i];
        dma_release(&r->payload, stopped);
        dma_release(&r->prps, stopped);
        r->deadline = r->token = 0;
        r->owner = 0;
    }
}

void block_shutdown(void) {
    if (!owned) return;
    pci_msix_disable(&device, &msix);
    *(volatile u32 *)(mmio + CC) = 0;
    bool stopped = wait_ready(false);
    pci_write16(&device, 4, (u16)(pci_read32(&device, 4) & ~4u));
    if (!stopped) serial_text("kernel: NVMe reset unconfirmed; DMA pages quarantined\n");
    release_queue(&admin, stopped);
    for (u32 i = 0; i < MAX_IO_QUEUES; i++) release_queue(&io[i], stopped);
    capacity = queue_count = 0;
    lease = 0;
    owned = false;
    failed = true; // Controller ownership is not reopened after shutdown.
}

static i64 fail(const char *message) {
    serial_text(message);
    block_shutdown();
    failed = true;
    return BOOT_BLOCK_ERROR;
}

static bool alloc(DmaBuffer *buffer, usize bytes, DmaDirection direction) {
    return dma_alloc(buffer, bytes) && dma_map(buffer, &device, direction);
}

static bool init_queue(Queue *q, u16 id, u16 depth) {
    q->id = id;
    q->depth = depth;
    q->phase = 1;
    return alloc(&q->sq, depth * sizeof(Command), DMA_TO_DEVICE) &&
           alloc(&q->cq, depth * sizeof(Result), DMA_FROM_DEVICE);
}

static void ring(const Queue *q, bool completion, u16 value) {
    u32 index = 2u * q->id + (completion ? 1u : 0u);
    __asm__ volatile("sfence" ::: "memory");
    *(volatile u32 *)(doorbells + index * stride) = value;
}

static void send(Queue *q, Request *r, Command *cmd) {
    cmd->op |= (u32)(r - q->req) << 16;
    ((Command *)q->sq.cpu)[q->tail] = *cmd;
    q->tail = (u16)((q->tail + 1) % q->depth);
    r->deadline = clock_ns() + timeout_ns;
    ring(q, false, q->tail);
}

static bool receive(Queue *q) {
    if (*(volatile u32 *)(mmio + CSTS) & FATAL) return false;
    u16 head = q->head;
    for (;;) {
        const volatile Result *entry = (const volatile Result *)q->cq.cpu + q->head;
        u16 status = __atomic_load_n(&entry->status, __ATOMIC_ACQUIRE);
        if ((status & 1) != q->phase) break;
        u16 cid = entry->id;
        if (entry->sq_id != q->id || entry->sq_head >= q->depth || cid >= q->depth - 1 ||
            !q->req[cid].deadline) return false;
        Request *r = &q->req[cid];
        r->value = entry->value;
        r->status = status >> 1;
        r->deadline = 0;
        q->head = (u16)((q->head + 1) % q->depth);
        if (!q->head) q->phase ^= 1;
    }
    if (head != q->head) ring(q, true, q->head);
    u64 now = clock_ns();
    for (u16 i = 0; i + 1 < q->depth; i++)
        if (q->req[i].deadline && now >= q->req[i].deadline) return false;
    return true;
}

static bool admin_command(Command cmd, u32 *value) {
    Request *r = &admin.req[0];
    send(&admin, r, &cmd);
    while (r->deadline) {
        if (!receive(&admin)) return false;
        if (r->deadline) cpu_relax();
    }
    if (value) *value = r->value;
    return r->status == 0;
}

static u32 le32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static bool identify(void) {
    DmaBuffer *payload = &admin.req[0].payload;
    u64 page = dma_address(payload, 0, PAGE);
    if (!admin_command((Command){.op = ADMIN_IDENTIFY, .prp1 = page, .data = {1}}, 0)) return false;
    const u8 *p = payload->cpu;
    u8 mdts = p[77];
    max_io = mdts && mdts < 4 ? (u32)PAGE << mdts : BOOT_BLOCK_MAX;
    u32 namespaces = le32(p + 516);
    if (!namespaces || !admin_command((Command){.op = ADMIN_IDENTIFY, .prp1 = page, .data = {2}}, 0))
        return false;
    nsid = le32(p);
    if (!nsid || nsid > namespaces || le32(p + 4) ||
        !admin_command((Command){.op = ADMIN_IDENTIFY, .nsid = nsid, .prp1 = page}, 0)) return false;
    u64 size = le32(p) | (u64)le32(p + 4) << 32;
    u8 format = p[26] & 15;
    const u8 *lba = p + 128 + (usize)format * 4;
    if (format > p[25] || (p[26] & 0x60) || lba[0] || lba[1] || (p[29] & 7) ||
        (lba[2] != 9 && lba[2] != 12)) return false;
    lba_size = 1u << lba[2];
    if (!size || size > ((1ull << 63) - 1) / lba_size) return false;
    readonly = (p[99] & 1) != 0;
    capacity = (usize)(size * lba_size);
    return true;
}

static bool init_msix(PciBar bars[PCI_BARS]) {
    u64 caps;
    if (!pci_capabilities(&device, &caps)) return false;
    u8 cap = pci_capability(&device, caps, PCI_CAP_MSIX);
    if (!cap || cap > 0xf4) return false;
    u32 table = pci_read32(&device, cap + 4u) & 7, pba = pci_read32(&device, cap + 8u) & 7;
    if (table >= PCI_BARS || pba >= PCI_BARS ||
        (table && !pci_probe_bar(&device, (u8)table, &bars[table])) ||
        (pba && pba != table && !pci_probe_bar(&device, (u8)pba, &bars[pba]))) return false;
    return pci_msix_init(&device, bars, &msix) && msix.count > 1;
}

static bool create_queues(u32 want, u16 depth) {
    u32 allocated;
    if (!admin_command((Command){.op = ADMIN_SET_FEATURE,
            .data = {7, ((want - 1) << 16) | (want - 1)}}, &allocated)) return false;
    queue_count = (u32)min_size(want, 1 + min_size(allocated >> 16, allocated & 65535));
    for (u32 i = 0; i < queue_count; i++) {
        Queue *q = &io[i];
        u16 id = (u16)(i + 1);
        if (!init_queue(q, id, depth) ||
            !irq_allocate_msi(i % irq_cpu_count(), block_irq_wake, &q->wait, &q->irq) ||
            !pci_msix_route(&msix, id, &q->irq)) return false;
        u32 len_id = ((u32)(depth - 1) << 16) | id;
        if (!admin_command((Command){.op = ADMIN_CREATE_CQ, .prp1 = dma_address(&q->cq, 0, q->cq.size),
                .data = {len_id, (u32)id << 16 | 3u}}, 0) ||
            !admin_command((Command){.op = ADMIN_CREATE_SQ, .prp1 = dma_address(&q->sq, 0, q->sq.size),
                .data = {len_id, (u32)id << 16 | 1u}}, 0)) return false;
    }
    return pci_msix_enable(&device, &msix);
}

i64 block_size(void) {
    if (failed) return BOOT_BLOCK_ERROR;
    if (capacity) return (i64)capacity;
#if defined(GREENFIELD_UEFI) && !defined(UEFI_AMDVI)
    if (!uefi_identity_dma_allowed()) return fail("kernel: NVMe has no IOMMU domain on this platform\n");
#endif
    pci_enumerate(find_device);
    if (!device.vendor) return BOOT_NOT_FOUND;
    if (failed || !device.config) return fail("kernel: NVMe requires one unambiguous PCIe controller\n");
#ifdef UEFI_AMDVI
    if (!uefi_claim_dma(&device)) return fail("kernel: NVMe has no verified AMD-Vi domain\n");
#endif
    PciBar bars[PCI_BARS] = {0};
    u16 flags = (u16)((pci_read32(&device, 4) & ~5u) | 0x402u);
    pci_write16(&device, 4, flags);
    if (((u16)pci_read32(&device, 4) & 7u) != 2u || !pci_probe_bar(&device, 0, &bars[0]) ||
        !(mmio = pci_map_bar(&bars[0], 0, DB))) return fail("kernel: NVMe register aperture unavailable\n");
    u64 cap = *(volatile u64 *)(mmio + CAP);
    if ((cap & 65535u) < ADMIN_DEPTH - 1 || !(cap & (1ull << 37)) || (cap >> 48 & 15))
        return fail("kernel: NVMe controller lacks 4 KiB NVM queue support\n");
    stride = (usize)4 << (cap >> 32 & 15);
    timeout_ns = max_size(1, cap >> 24 & 255) * 500000000ull;
    owned = true;
    *(volatile u32 *)(mmio + CC) = 0;
    if (!wait_ready(false)) return fail("kernel: NVMe controller reset timed out\n");
    if (!init_msix(bars)) return fail("kernel: NVMe MSI-X unavailable\n");
    u32 want = (u32)min_size(max_size(2, irq_cpu_count()), msix.count - 1u);
    want = (u32)min_size(want, MAX_IO_QUEUES);
    doorbells = pci_map_bar(&bars[0], DB, (2 * want + 1) * stride + sizeof(u32));
    if (!doorbells || !init_queue(&admin, 0, ADMIN_DEPTH) ||
        !alloc(&admin.req[0].payload, PAGE, DMA_FROM_DEVICE))
        return fail("kernel: NVMe admin DMA unavailable\n");
    *(volatile u32 *)(mmio + AQA) = (ADMIN_DEPTH - 1u) * 0x10001u;
    *(volatile u64 *)(mmio + ASQ) = dma_address(&admin.sq, 0, admin.sq.size);
    *(volatile u64 *)(mmio + ACQ) = dma_address(&admin.cq, 0, admin.cq.size);
    pci_write16(&device, 4, flags | 4u);
    if (!(pci_read32(&device, 4) & 4)) return fail("kernel: NVMe bus master enable failed\n");
    *(volatile u32 *)(mmio + CC) = ENABLE | (6u << 16) | (4u << 20);
    u16 depth = (u16)min_size(IO_DEPTH, (cap & 65535u) + 1);
    if (!wait_ready(true) || !identify() || !create_queues(want, depth))
        return fail("kernel: NVMe initialization or namespace format unsupported\n");
    serial_text("kernel: NVMe PCIe MSI-X I/O queues=0x");
    console_hex(queue_count, 2);
    serial_text(" depth=0x");
    console_hex(depth, 2);
    console_byte('\n');
    return (i64)capacity;
}

u8 block_pci_driver(u8 bus, u8 slot, u8 function) {
    return capacity && bus == device.bus && slot == device.slot && function == device.function ?
        BOOT_PCI_NVME : BOOT_PCI_UNCLAIMED;
}

static void retire(Request *r) {
    r->token = 0;
    r->owner = 0;
}

static Request *available(u32 kind, Queue **queue) {
    bool barrier = false;
    Request *slot = 0;
    Queue *selected = 0;
    for (u32 i = 0; i < queue_count; i++) {
        Queue *q = &io[(next_queue + i) % queue_count];
        if (!receive(q)) {
            (void)fail("kernel: NVMe invalid or missing completion\n");
            return 0;
        }
        for (u16 j = 0; j + 1 < q->depth; j++) {
            Request *r = &q->req[j];
            if (r->token && !r->owner && !r->deadline) {
                if (r->status) serial_text("kernel: NVMe abandoned request returned an error\n");
                retire(r);
            }
            if (r->token) barrier |= r->kind == BOOT_BLOCK_FLUSH || kind == BOOT_BLOCK_FLUSH;
            else if (!slot) { slot = r; selected = q; }
        }
    }
    if (barrier || !slot) return 0;
    *queue = selected;
    return slot;
}

bool block_permitted(const VmSpace *vm) { return !lease || lease == vm; }

i64 block_claim(const VmSpace *vm) {
    if (lease == vm) return 0;
    if (lease) return BOOT_BLOCK_BUSY;
    i64 ready = block_size();
    if (ready < 0) return ready;
    if (readonly) return BOOT_UNSUPPORTED;
    Queue *q;
    if (!available(BOOT_BLOCK_FLUSH, &q)) return failed ? BOOT_BLOCK_ERROR : BOOT_BLOCK_BUSY;
    lease = vm;
    return 0;
}

static void set_prps(Request *r, Command *cmd, u32 bytes) {
    cmd->prp1 = dma_address(&r->payload, 0, bytes);
    if (bytes <= PAGE) return;
    if (bytes <= 2 * PAGE) {
        cmd->prp2 = dma_address(&r->payload, PAGE, bytes - PAGE);
        return;
    }
    u64 *list = (u64 *)r->prps.cpu;
    for (u32 offset = PAGE; offset < bytes; offset += PAGE)
        *list++ = dma_address(&r->payload, offset, min_size(PAGE, bytes - offset));
    cmd->prp2 = dma_address(&r->prps, 0, PAGE);
}

i64 block_submit(const VmSpace *vm, const BootBlockSubmit *req) {
    i64 ready = block_size();
    if (ready < 0) return ready;
    u32 skip = (u32)(req->offset % lba_size);
    if (req->kind > BOOT_BLOCK_FLUSH || (req->kind != BOOT_BLOCK_OUT && req->buffer) ||
        (req->kind == BOOT_BLOCK_FLUSH ? req->offset || req->size :
         !req->size || req->size > max_io - skip || req->offset > capacity ||
         req->size > capacity - req->offset || (req->kind == BOOT_BLOCK_OUT && (skip || req->size % lba_size))))
        return BOOT_INVALID;
    if (readonly && req->kind != BOOT_BLOCK_IN) return BOOT_UNSUPPORTED;
    if (next_token == ((1ull << 63) - 1)) return BOOT_NO_SPACE;
    Queue *q;
    Request *r = available(req->kind, &q);
    if (!r) return failed ? BOOT_BLOCK_ERROR : BOOT_BLOCK_BUSY;
    // At most depth - 1 CIDs are occupied, so SQ space is independent of CQ SQHD snapshots.
    Command cmd = {.op = CMD_FLUSH, .nsid = nsid};
    if (req->kind != BOOT_BLOCK_FLUSH) {
        u64 lba = req->offset / lba_size;
        u32 blocks = (skip + req->size + lba_size - 1) / lba_size;
        u32 bytes = blocks * lba_size;
        if (r->payload.size < bytes) {
            dma_release(&r->payload, true);
            if (!alloc(&r->payload, bytes, DMA_BIDIRECTIONAL)) {
                dma_release(&r->payload, true);
                return BOOT_NO_MEMORY;
            }
        }
        if (bytes > 2 * PAGE && !r->prps.cpu && !alloc(&r->prps, PAGE, DMA_TO_DEVICE)) {
            dma_release(&r->prps, true);
            return BOOT_NO_MEMORY;
        }
        if (req->kind == BOOT_BLOCK_OUT && !copy_from_user(vm, r->payload.cpu, (usize)req->buffer, req->size))
            return BOOT_INVALID;
        cmd.op = req->kind == BOOT_BLOCK_IN ? CMD_READ : CMD_WRITE;
        cmd.data[0] = (u32)lba;
        cmd.data[1] = (u32)(lba >> 32);
        cmd.data[2] = blocks - 1;
        set_prps(r, &cmd, bytes);
    }
    r->owner = vm;
    r->token = ++next_token;
    r->kind = req->kind;
    r->len = req->size;
    r->skip = skip;
    next_queue = q->id % queue_count;
    send(q, r, &cmd);
    return (i64)r->token;
}

i64 block_collect(const VmSpace *vm, const BootBlockCollect *req) {
    if (failed) return BOOT_BLOCK_ERROR;
    if (!req->token) return BOOT_INVALID;
    for (u32 i = 0; i < queue_count; i++) {
        Queue *q = &io[i];
        for (u16 j = 0; j + 1 < q->depth; j++) {
            Request *r = &q->req[j];
            if (r->owner != vm || r->token != req->token) continue;
            if (req->buffer ? r->kind != BOOT_BLOCK_IN || req->size != r->len : req->size != 0)
                return BOOT_INVALID;
            if (r->deadline && !receive(q)) return fail("kernel: NVMe invalid or missing completion\n");
            if (r->deadline) return BOOT_BLOCK_BUSY;
            if (r->status) {
                serial_text("kernel: NVMe completed with status 0x");
                console_hex(r->status, 4);
                console_byte('\n');
                retire(r);
                return BOOT_BLOCK_ERROR;
            }
            bool copied = !req->buffer || copy_to_user(vm, (usize)req->buffer, r->payload.cpu + r->skip, req->size);
            retire(r);
            return copied ? (i64)r->len : BOOT_INVALID;
        }
    }
    return BOOT_INVALID;
}

void block_detach(const VmSpace *vm) {
    for (u32 i = 0; i < queue_count; i++)
        for (u16 j = 0; j + 1 < io[i].depth; j++)
            if (io[i].req[j].owner == vm) io[i].req[j].owner = 0;
    if (lease == vm) lease = 0;
}

i64 block_read(const VmSpace *vm, usize offset, usize dst, usize len) {
    i64 ready = block_size();
    if (ready < 0) return ready;
    if (offset > capacity || len > capacity - offset) return BOOT_INVALID;
    for (usize done = 0; done < len;) {
        usize take = min_size(len - done, max_io - (offset + done) % lba_size);
        BootBlockSubmit submit = {.offset = offset + done, .size = (u32)take, .kind = BOOT_BLOCK_IN};
        i64 token = block_submit(vm, &submit);
        if (token < 0) return token;
        BootBlockCollect req = {.token = (u64)token, .buffer = (void *)(dst + done), .size = take};
        Queue *q = 0;
        Request *r = 0;
        for (u32 i = 0; !r && i < queue_count; i++)
            for (u16 j = 0; j + 1 < io[i].depth; j++)
                if (io[i].req[j].token == (u64)token) { q = &io[i]; r = &q->req[j]; break; }
        if (!r) panic("NVMe: issued token has no queue");
        block_wait_arm(&q->wait, true);
        i64 rc;
        while ((rc = block_collect(vm, &req)) == BOOT_BLOCK_BUSY)
            block_wait_pause(true, r->deadline);
        block_wait_disarm(&q->wait, true);
        if (rc < 0) return rc;
        done += take;
    }
    return (i64)len;
}
