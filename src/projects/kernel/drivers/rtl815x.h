#ifndef GREENFIELD_KERNEL_RTL815X_H
#define GREENFIELD_KERNEL_RTL815X_H

#include "base.h"

enum {
    RTL815X_VENDOR = 0x0bda, RTL8152_PRODUCT = 0x8152, RTL8153_PRODUCT = 0x8153,
    RTL815X_PLA = 0x100, RTL815X_USB = 0,
    RTL815X_BULK_BYTES = 16 * 1024,
    RTL815X_CR = 0xe813, RTL815X_RCR = 0xc010, RTL815X_RX_GATE = 0xe85a,
    RTL815X_RX_FIFO0 = 0xc0a0, RTL815X_RX_FIFO1 = 0xc0a4, RTL815X_RX_FIFO2 = 0xc0a8,
    RTL815X_TX_FIFO = 0xe618, RTL815X_RX_MAX = 0xc016, RTL815X_TX_CTRL = 0xe610,
    RTL815X_USB_CTRL = 0xd406,
};

const char *rtl8152_start(u32 slot, u16 xid);
const char *rtl8153_start(u32 slot, u16 xid);
const char *rtl815x_packet_test(u32 slot, u16 product);
const char *rtl815x_pair_test(u32 slot_8152, u32 slot_8153);
#ifdef EMU_RTL8153_NET
#include "../net.h"

extern const NetDeviceOps rtl8153_net_device;
const char *rtl8153_net_start(u32 slot);
bool rtl8153_net_open(u8 *mac);
bool rtl8153_net_link(void);
bool rtl8153_net_refresh(void);
i64 rtl8153_net_gigabit(void);
bool rtl8153_net_service(u64 now);
bool rtl8153_net_rx_ready(void);
bool rtl8153_net_tx_ready(void);
u64 rtl8153_net_deadline(void);
u32 rtl8153_net_generation(void);
u64 rtl8153_net_stat(usize which);
i64 rtl8153_net_rx_peek(u8 **frame);
void rtl8153_net_rx_release(void);
void rtl8153_net_kick(void);
i64 rtl8153_net_write(const u8 *frame, usize size);
i64 rtl8153_net_queue(const u8 *head, usize size, const u8 *tail, usize tail_size);
bool rtl8153_net_flush(void);
#endif

bool rtl815x_read(u32 slot, u16 bank, u16 reg, u32 width, u32 *value);
bool rtl815x_write(u32 slot, u16 bank, u16 reg, u32 width, u32 value);
bool rtl815x_change(u32 slot, u16 bank, u16 reg, u32 width, u32 clear, u32 set);
bool rtl815x_wait(u32 slot, u16 bank, u16 reg, u32 width, u32 mask, u32 expected, u64 timeout);
bool rtl815x_phy_change(u32 slot, u16 reg, u32 clear, u32 set);
bool rtl815x_phy_read(u32 slot, u16 reg, u32 *value);
bool rtl815x_reset(u32 slot);
bool rtl815x_leave_oob(u32 slot);

#endif
