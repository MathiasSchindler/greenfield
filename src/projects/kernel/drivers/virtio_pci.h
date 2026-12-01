#ifndef GREENFIELD_VIRTIO_PCI_H
#define GREENFIELD_VIRTIO_PCI_H

#include "pci_irq.h"

enum { VIRTIO_ABSENT, VIRTIO_LEGACY, VIRTIO_MODERN, VIRTIO_INVALID };
enum { VIRTIO_MAX_ROUTES = 6 };
typedef struct VirtioPci {
    PciDevice dev;
    PciBar bars[PCI_BARS];
    PciMsix msix;
    IrqRoute route[VIRTIO_MAX_ROUTES];
    volatile u8 *common, *notify, *config;
    usize notify_length, config_length;
    u32 notify_multiplier;
    u16 allocated;
    bool owned;
} VirtioPci;

typedef struct VirtioQueue {
    volatile u16 *notify;
    IrqHandler *wake;
    void *wake_context;
    u64 interrupts;
    u16 index, vector_index;
} VirtioQueue;

int virtio_find(VirtioPci *vp, u16 type);
bool virtio_begin(VirtioPci *vp);
u64 virtio_features(const VirtioPci *vp);
bool virtio_negotiate(const VirtioPci *vp, u64 features);
u16 virtio_queue_max(const VirtioPci *vp, u16 index);
bool virtio_queue_init(VirtioPci *vp, VirtioQueue *queue, u16 index, u16 size, u32 cpu,
                       u64 desc, u64 avail, u64 used);
bool virtio_config_irq(VirtioPci *vp, u64 *count);
bool virtio_queue_affinity(VirtioPci *vp, VirtioQueue *rx, VirtioQueue *tx, u32 cpu);
bool virtio_ready(const VirtioPci *vp);
void virtio_notify(const VirtioQueue *queue);
bool virtio_config_read(const VirtioPci *vp, usize at, u8 *out, usize size);
bool virtio_reset(VirtioPci *vp);

#endif
