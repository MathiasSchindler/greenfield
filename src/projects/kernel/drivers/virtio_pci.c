#include "virtio_pci.h"
#include "kernel.h"

enum { COMMON = 1, NOTIFY = 2, DEVICE = 4 };
enum { ACK = 1, DRIVER = 2, DRIVER_OK = 4, FEATURES_OK = 8, FAILED = 128 };
enum { DEVICE_SEL = 0, DEVICE_FEATURE = 4, DRIVER_SEL = 8, DRIVER_FEATURE = 12,
       CONFIG_VECTOR = 16, STATUS = 20, GENERATION = 21, QUEUE_SELECT = 22,
       QUEUE_SIZE = 24, QUEUE_VECTOR = 26, QUEUE_ENABLE = 28, QUEUE_NOTIFY = 30,
       QUEUE_DESC = 32, QUEUE_AVAIL = 40, QUEUE_USED = 48, COMMON_SIZE = 56 };
#define VERSION_1 (1ull << 32)

static bool ensure_bar(VirtioPci *vp, u8 bir) {
    return bir < PCI_BARS && (vp->bars[bir].size || pci_probe_bar(&vp->dev, bir, &vp->bars[bir]));
}

int virtio_find(VirtioPci *vp, u16 type) {
#ifdef UEFI_AMDVI
    if (type != 1) return VIRTIO_ABSENT;
#endif
    u16 legacy = (u16)(0x0fffu + type);
    u32 found = pci_find(0x1af4, legacy, (u16)(0x1040u + type), &vp->dev);
    if (!found) return VIRTIO_ABSENT;
    if (found != 1) return VIRTIO_INVALID;
#ifdef UEFI_AMDVI
    if (!uefi_claim_dma(&vp->dev)) {
        serial_text("kernel: virtio-net has no verified AMD-Vi domain\n");
        return VIRTIO_INVALID;
    }
#endif
    u64 caps;
    if (!pci_capabilities(&vp->dev, &caps)) return VIRTIO_INVALID;
    bool attempted = false;
    while (caps) {
        u32 at = (u32)__builtin_ctzll(caps) * 4;
        caps &= caps - 1;
        u32 head = pci_read32(&vp->dev, at);
        if ((u8)head != PCI_CAP_VENDOR) continue;
        u8 kind = (u8)(head >> 24), length = (u8)(head >> 16);
        if (kind != COMMON && kind != NOTIFY && kind != DEVICE) continue;
        attempted = true;
        if (length < (kind == NOTIFY ? 20 : 16) || at + length > 256 || !vp->dev.config)
            return VIRTIO_INVALID;
        u8 bir = (u8)pci_read32(&vp->dev, at + 4);
        usize offset = pci_read32(&vp->dev, at + 8), size = pci_read32(&vp->dev, at + 12);
        if (!ensure_bar(vp, bir) || (kind == COMMON && (offset % 4 || size < COMMON_SIZE)) ||
            (kind == NOTIFY && (offset % 2 || size < 2))) return VIRTIO_INVALID;
        volatile u8 *map = pci_map_bar(&vp->bars[bir], offset, size);
        if (!map) return VIRTIO_INVALID;
        if (kind == COMMON && !vp->common) vp->common = map;
        else if (kind == NOTIFY && !vp->notify) {
            vp->notify = map;
            vp->notify_length = size;
            vp->notify_multiplier = pci_read32(&vp->dev, at + 16);
        } else if (kind == DEVICE && !vp->config) {
            vp->config = map;
            vp->config_length = size;
        } else return VIRTIO_INVALID;
    }
    if (!attempted)
        return vp->dev.device == legacy ? VIRTIO_LEGACY : VIRTIO_INVALID;
    if (!vp->common || !vp->notify || !vp->config ||
        !pci_capabilities(&vp->dev, &caps)) return VIRTIO_INVALID;
    u8 msix = pci_capability(&vp->dev, caps, PCI_CAP_MSIX);
    if (!msix || msix > 0xf4 || !ensure_bar(vp, (u8)pci_read32(&vp->dev, msix + 4u) & 7) ||
        !ensure_bar(vp, (u8)pci_read32(&vp->dev, msix + 8u) & 7)) return VIRTIO_INVALID;
    return VIRTIO_MODERN;
}

static bool wait_reset(const VirtioPci *vp) {
    vp->common[STATUS] = 0;
    u64 start = clock_ns();
    do {
        if (!vp->common[STATUS]) return true;
        cpu_relax();
    } while (clock_ns() - start < 100000000);
    return false;
}

bool virtio_begin(VirtioPci *vp) {
    u16 cmd = (u16)pci_read32(&vp->dev, 4);
    pci_write16(&vp->dev, 4, (u16)((cmd & ~5u) | 0x402u));
    vp->owned = true;
    if (!wait_reset(vp) || !pci_msix_init(&vp->dev, vp->bars, &vp->msix)) return false;
    vp->common[STATUS] = ACK;
    vp->common[STATUS] = ACK | DRIVER;
    return true;
}

static u16 read16(const VirtioPci *vp, usize reg) { return *(volatile u16 *)(vp->common + reg); }
static void write16(const VirtioPci *vp, usize reg, u16 v) { *(volatile u16 *)(vp->common + reg) = v; }
static u32 read32(const VirtioPci *vp, usize reg) { return *(volatile u32 *)(vp->common + reg); }
static void write32(const VirtioPci *vp, usize reg, u32 v) { *(volatile u32 *)(vp->common + reg) = v; }

u64 virtio_features(const VirtioPci *vp) {
    write32(vp, DEVICE_SEL, 0);
    u32 lo = read32(vp, DEVICE_FEATURE);
    write32(vp, DEVICE_SEL, 1);
    return (u64)read32(vp, DEVICE_FEATURE) << 32 | lo;
}

bool virtio_negotiate(const VirtioPci *vp, u64 features) {
    if (!(virtio_features(vp) & VERSION_1)) return false;
    features |= VERSION_1;
    write32(vp, DRIVER_SEL, 0);
    write32(vp, DRIVER_FEATURE, (u32)features);
    write32(vp, DRIVER_SEL, 1);
    write32(vp, DRIVER_FEATURE, (u32)(features >> 32));
    vp->common[STATUS] = ACK | DRIVER | FEATURES_OK;
    return (vp->common[STATUS] & FEATURES_OK) != 0;
}

u16 virtio_queue_max(const VirtioPci *vp, u16 index) {
    write16(vp, QUEUE_SELECT, index);
    return read16(vp, QUEUE_SIZE);
}

static void complete_local(void *context) {
    __atomic_add_fetch((u64 *)context, 1, __ATOMIC_RELAXED);
}

static void complete_pinned(void *context) {
    complete_local(context);
    Cpu *cpu = current_cpu();
    if (cpu->id && cpu->current) thread_kick(cpu->id);
}

static void complete(void *context) {
    complete_local(context);
    irq_notify_boot_cpu();
}

static void complete_queue(void *context) {
    VirtioQueue *queue = context;
    complete_local(&queue->interrupts);
    if (queue->wake) queue->wake(queue->wake_context);
    else irq_notify_boot_cpu();
}

static bool vector(VirtioPci *vp, usize reg, u32 cpu, IrqHandler *handler, void *context) {
    u16 index = vp->allocated;
    if (index >= vp->msix.count || index == VIRTIO_MAX_ROUTES) return false;
    IrqRoute *route = &vp->route[index];
    if (!irq_allocate_msi(cpu, handler, context, route) &&
        (!cpu || !irq_allocate_msi(0, handler, context, route)))
        return false;
    vp->allocated++;
    if (!pci_msix_route(&vp->msix, index, route)) return false;
    write16(vp, reg, index);
    return read16(vp, reg) == index;
}

bool virtio_queue_init(VirtioPci *vp, VirtioQueue *queue, u16 index, u16 size, u32 cpu,
                       u64 desc, u64 avail, u64 used) {
    if (!size || (size & (size - 1)) || size > virtio_queue_max(vp, index) ||
        read16(vp, QUEUE_ENABLE)) return false;
    usize offset = (usize)read16(vp, QUEUE_NOTIFY) * vp->notify_multiplier;
    queue->vector_index = vp->allocated;
    if (offset % 2 || offset > vp->notify_length - 2 || !vector(vp, QUEUE_VECTOR, cpu, complete_queue, queue))
        return false;
    queue->notify = (volatile u16 *)(vp->notify + offset);
    queue->index = index;
    write16(vp, QUEUE_SIZE, size);
    *(volatile u64 *)(vp->common + QUEUE_DESC) = desc;
    *(volatile u64 *)(vp->common + QUEUE_AVAIL) = avail;
    *(volatile u64 *)(vp->common + QUEUE_USED) = used;
    write16(vp, QUEUE_ENABLE, 1);
    return read16(vp, QUEUE_ENABLE) == 1;
}

bool virtio_config_irq(VirtioPci *vp, u64 *count) { return vector(vp, CONFIG_VECTOR, 0, complete, count); }

bool virtio_queue_affinity(VirtioPci *vp, VirtioQueue *rx, VirtioQueue *tx, u32 cpu) {
    if (rx->vector_index >= vp->allocated || tx->vector_index >= vp->allocated) return false;
    IrqRoute new_rx = {0}, new_tx = {0};
    if (!irq_allocate(cpu, complete_pinned, &rx->interrupts, &new_rx)) return false;
    if (!irq_allocate(cpu, complete_pinned, &tx->interrupts, &new_tx)) {
        irq_release(&new_rx);
        return false;
    }
    if (!pci_msix_route(&vp->msix, rx->vector_index, &new_rx) ||
        !pci_msix_route(&vp->msix, tx->vector_index, &new_tx))
        panic("virtio: established queue vector missing");
    irq_release(&vp->route[rx->vector_index]);
    irq_release(&vp->route[tx->vector_index]);
    vp->route[rx->vector_index] = new_rx;
    vp->route[tx->vector_index] = new_tx;
    return true;
}

bool virtio_ready(const VirtioPci *vp) {
    if (!pci_msix_enable(&vp->dev, &vp->msix)) return false;
    pci_write16(&vp->dev, 4, (u16)pci_read32(&vp->dev, 4) | 4u);
    vp->common[STATUS] = ACK | DRIVER | FEATURES_OK | DRIVER_OK;
    return (vp->common[STATUS] & (DRIVER_OK | FAILED)) == DRIVER_OK;
}

void virtio_notify(const VirtioQueue *queue) { *queue->notify = queue->index; }

bool virtio_config_read(const VirtioPci *vp, usize at, u8 *out, usize size) {
    if (at > vp->config_length || size > vp->config_length - at) return false;
    for (u32 tries = 0; tries < 16; tries++) {
        u8 generation = vp->common[GENERATION];
        for (usize i = 0; i < size; i++) out[i] = vp->config[at + i];
        if (generation == vp->common[GENERATION]) return true;
    }
    return false;
}

bool virtio_reset(VirtioPci *vp) {
    if (!vp->owned) return true;
    pci_msix_disable(&vp->dev, &vp->msix);
    bool reset = wait_reset(vp);
    pci_write16(&vp->dev, 4, (u16)((u16)pci_read32(&vp->dev, 4) & ~4u));
    while (vp->allocated) irq_release(&vp->route[--vp->allocated]);
    vp->owned = false;
    return reset;
}
