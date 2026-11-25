#ifndef GREENFIELD_KERNEL_XHCI_H
#define GREENFIELD_KERNEL_XHCI_H

#include "pci.h"
#include "kernel_boot.h"

enum { XHCI_QEMU_APERTURE = 16 * 1024, XHCI_LENOVO_APERTURE = 32 * 1024, XHCI_CONTROLLERS = 3 };

bool xhci_prepare(u32 index);
const char *xhci_input_start(u32 index, const PciDevice *dev, volatile void *bar, usize size,
                             u32 apic_id, u8 vector);
int xhci_keyboard_read(void);
void xhci_input_info(BootUsbInput *out);
bool xhci_claims(u8 bus, u8 slot, u8 function);
void xhci_keyboard_stop(void);
#ifdef UEFI_AMDVI
void xhci_dma_range(u32 index, const u8 **start, const u8 **end);
#endif

#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
const char *xhci_emu_test(const PciDevice *dev, volatile void *bar, usize size);
#endif
#ifdef EMU_RTL8153_NET
bool xhci_rtl8153_rx_start(u32 slot);
int xhci_rtl8153_rx_poll(const u8 **buffer);
bool xhci_rtl8153_rx_release(u32 slot);
void xhci_rtl8153_ack(void);
#endif

#ifdef UEFI_RTL815X_TEST
bool xhci_rtl815x_control(u32 slot, u8 type, u8 request, u16 value, u16 index, void *data, u32 length);
int xhci_rtl815x_send(u32 slot, const void *data, u32 length, u64 timeout);
int xhci_rtl815x_receive(u32 slot, const u8 **data, u64 timeout);
#endif

#endif
