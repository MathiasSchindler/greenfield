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

#endif
