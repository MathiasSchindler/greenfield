#ifndef GREENFIELD_KERNEL_NET_H
#define GREENFIELD_KERNEL_NET_H

#include "base.h"
#include "kernel_boot.h"

struct Space;

enum { NET_RX_BUDGET = 8 };
typedef struct NetDmaSpan { u64 addr; u32 len; } NetDmaSpan;

typedef struct NetDeviceOps {
    bool (*open)(u8 *mac);
    bool (*link)(void);
    u32 (*generation)(void);
    bool (*service)(u64 now);
    bool (*ready)(void);
    bool (*rx_ready)(void);
    bool (*tx_ready)(void);
    u64 (*deadline)(void);
    i64 (*rx_peek)(u8 **frame);
    void (*rx_release)(void);
    i64 (*write)(const u8 *frame, usize len);
    void (*kick)(void);
    u64 (*stat)(usize which);
    i64 (*pin)(const void *owner, u32 cpu, usize pair);
    bool (*pinned)(const void *owner, u32 cpu);
    bool (*rx_ready_on)(u32 cpu);
    i64 (*rx_peek_on)(u32 cpu, u8 **frame);
    void (*arm_on)(u32 cpu);
} NetDeviceOps;

/* Boot-time selection, before any endpoint or DMA loan exists. */
void net_select_device(const NetDeviceOps *device);
bool net_service(u64 now);
BootNetInfo net_info(u32 state, u32 driver);
bool net_link(void);
bool net_rx_ready(void);
bool net_tx_ready(void);
bool net_ready(void);
void net_arm(void);
void net_disarm(void);
u32 net_irq(void);
bool net_msi(void);
bool net_thread_io(u64 op);
bool net_local_wait(const struct Space *space, u32 cpu);
void net_note_local_wake(void);
void net_note_ap_repoll(void);
#ifdef UEFI_RTL8168_MSI
bool net_msi_pending(void);
void net_msi_interrupt_ack(void);
#endif
u64 net_deadline(void);
bool net_link_current(const struct Space *space);
bool net_owner_ready(const struct Space *space, u32 cpu);
void net_distribute(usize budget, bool stop_on_delivery);
bool net_poll_pinned_rx(u32 cpu);
void net_space_destroy(struct Space *space);
bool net_range_busy(usize address, usize size);
i64 net_call(struct Space *space, u64 op, usize arg, usize len);
void net_note_wait(bool timer);
void net_note_timer_wake(bool polling);
void net_note_service(u64 start);
void net_interrupt_ack(void);

#endif
