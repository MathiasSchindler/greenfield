#ifndef GREENFIELD_KERNEL_VIRTIO_NET_H
#define GREENFIELD_KERNEL_VIRTIO_NET_H

#include "base.h"
#include "../net.h"

enum { NET_FRAME_MAX = 1514 };
extern const NetDeviceOps virtio_net_device;
bool virtio_net_open(u8 *mac);
i64 virtio_net_write(const u8 *frame, usize size);
i64 virtio_net_queue(const u8 *frame, usize size);
i64 virtio_net_queue_loan(const u8 *head, usize len, const NetDmaSpan *parts, u32 count, const void *owner);
bool virtio_net_service(u64 now);
void virtio_net_end(const void *owner);
u64 virtio_net_deadline(void);
bool virtio_net_loan_busy(u64 addr, usize size);
void virtio_net_wait_tx(void);
u64 virtio_net_stat(usize which);
i64 virtio_net_rx_peek(u8 **frame);
void virtio_net_rx_release(void);
void virtio_net_kick(void);
u32 virtio_net_irq(void);
bool virtio_net_msi(void);
i64 virtio_net_pin(const void *owner, u32 cpu, usize pair);
bool virtio_net_pinned(const void *owner, u32 cpu);
bool virtio_net_link(void);
bool virtio_net_claims(u8 bus, u8 slot, u8 function);
u32 virtio_net_state(void);
u32 virtio_net_generation(void);
void virtio_net_arm(void);
void virtio_net_disarm(void);
bool virtio_net_ready(void);
bool virtio_net_rx_ready(void);
bool virtio_net_tx_ready(void);
void virtio_net_ack(void);

#endif
