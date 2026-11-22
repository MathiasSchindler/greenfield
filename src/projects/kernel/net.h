#ifndef GREENFIELD_KERNEL_NET_H
#define GREENFIELD_KERNEL_NET_H

#include "base.h"
#include "kernel_boot.h"

struct Space;

enum { NET_RX_BUDGET = 8 };

bool net_service(u64 now);
BootNetInfo net_info(u32 state);
bool net_link_current(const struct Space *space);
bool net_owner_ready(const struct Space *space);
void net_distribute(usize budget);
void net_space_destroy(struct Space *space);
bool net_page_busy(usize address);
i64 net_call(struct Space *space, u64 op, usize arg, usize len);
void net_note_wait(bool timer);
void net_interrupt_ack(void);

#endif
