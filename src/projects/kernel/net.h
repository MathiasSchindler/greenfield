#ifndef GREENFIELD_KERNEL_NET_H
#define GREENFIELD_KERNEL_NET_H

#include "base.h"
#include "kernel_boot.h"

struct Space;

enum { NET_RX_BUDGET = 8 };
typedef struct NetDmaSpan { u64 addr; u32 len; } NetDmaSpan;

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
#ifdef UEFI_RTL8168_MSI
bool net_msi_pending(void);
void net_msi_interrupt_ack(void);
#endif
u64 net_deadline(void);
#ifdef UEFI_RTL8168_NET
void net_select_rtl8168(void);
#endif
bool net_link_current(const struct Space *space);
#ifdef EMU_RTL8153_NET
void net_select_rtl8153(void);
#endif
bool net_owner_ready(const struct Space *space, u32 cpu);
void net_distribute(usize budget, bool stop_on_delivery);
void net_space_destroy(struct Space *space);
bool net_range_busy(usize address, usize size);
i64 net_call(struct Space *space, u64 op, usize arg, usize len);
void net_note_wait(bool timer);
void net_note_timer_wake(bool polling);
void net_note_service(u64 start);
void net_interrupt_ack(void);

#endif
