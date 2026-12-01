#ifndef GREENFIELD_RTL8168_H
#define GREENFIELD_RTL8168_H

#include "pci.h"
#include "rtl8168_info.h"

bool rtl8168_matches(const PciDevice *dev);
void rtl8168_read_pci(const PciDevice *dev, BootRtl8168Info *info);
void rtl8168_read_registers(const volatile u8 *mmio, BootRtl8168Info *info);
#ifdef UEFI_RTL8168_TEST
i64 rtl8168_packet_test(const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info,
                        u64 (*now)(void), BootRtl8168Load *load);
#endif
#ifdef UEFI_RTL8168_NET
#include "../net.h"

extern const NetDeviceOps rtl8168_device;
i64 rtl8168_start(const PciDevice *dev, volatile u8 *mmio, BootRtl8168Info *info, u64 (*now)(void));
bool rtl8168_active(void);
bool rtl8168_stop(void);
void rtl8168_retry_stopped_tx(void);
bool rtl8168_open(u8 *mac);
bool rtl8168_link(void);
u32 rtl8168_generation(void);
u64 rtl8168_deadline(void);
u64 rtl8168_stat(usize which);
bool rtl8168_service(u64 now);
bool rtl8168_tx_wake_pending(void);
bool rtl8168_tx_ready(void);
i64 rtl8168_queue(const u8 *head, usize len, const u8 *tail, usize tail_len);
#ifdef UEFI_RTL8168_TX_SG
i64 rtl8168_queue_loan(const u8 *head, usize len, const u8 *tail, usize tail_len,
                       const NetDmaSpan *parts, u32 count, const void *owner);
bool rtl8168_loan_busy(u64 addr, usize len);
void rtl8168_wait_loan(void);
void rtl8168_end(const void *owner);
#endif
void rtl8168_kick(void);
bool rtl8168_rx_ready(void);
void rtl8168_rx_release(void);
i64 rtl8168_rx_peek(u8 **frame);
#ifdef UEFI_RTL8168_RX_LOAN
u8 rtl8168_rx_take(void);
const u8 *rtl8168_rx_data(u8 loan);
void rtl8168_rx_return(u8 loan);
#endif
#ifdef UEFI_RTL8168_MSI
void rtl8168_enable_msi(void);
bool rtl8168_msi(void);
void rtl8168_arm(void);
void rtl8168_disarm(void);
bool rtl8168_irq_pending(void);
bool rtl8168_ack(void);
#endif
#endif

#endif
