#ifndef GREENFIELD_WASM_USB_XHCI_H
#define GREENFIELD_WASM_USB_XHCI_H

#include "x86.h"

bool usb_xhci_attach(X86 *cpu, bool superspeed, bool background_rx);
bool usb_xhci_pci(u32 address, u32 byte, u32 width, bool write, u32 *value);
bool usb_xhci_pending(void);

#endif
