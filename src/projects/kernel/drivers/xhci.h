#ifndef GREENFIELD_KERNEL_XHCI_H
#define GREENFIELD_KERNEL_XHCI_H

#include "pci.h"
#include "kernel_boot.h"

enum { XHCI_QEMU_APERTURE = 16 * 1024, XHCI_LENOVO_APERTURE = 32 * 1024 };

const char *xhci_keyboard_start(const PciDevice *dev, volatile void *bar, usize size,
                                u32 apic_id, u8 vector);
int xhci_keyboard_read(void);
bool xhci_keyboard_info(BootUsbInfo *out);
void xhci_keyboard_stop(void);

#endif
