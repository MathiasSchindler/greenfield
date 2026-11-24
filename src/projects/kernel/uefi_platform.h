#ifndef GREENFIELD_UEFI_PLATFORM_H
#define GREENFIELD_UEFI_PLATFORM_H

#include "acpi.h"
#include "kernel_boot.h"
#include "pci.h"
#include "rtl8168_info.h"

volatile u32 *uefi_framebuffer_map(const UefiBoot *boot);
void uefi_pci_init(const AcpiInfo *info, bool qemu, void (*record)(const PciDevice *),
                   const PciDevice *rtl, const bool *ambiguous);
void uefi_keyboard_init(void);
bool uefi_usb_info(BootUsbInfo *out);
void uefi_rtl8168_read(BootRtl8168Info *info);
#ifdef UEFI_RTL8168_NET
void uefi_rtl8168_net_init(void);
#endif
#ifdef UEFI_RTL8168_TEST
i64 uefi_rtl8168_test(BootRtl8168Load *load);
#endif

#endif
