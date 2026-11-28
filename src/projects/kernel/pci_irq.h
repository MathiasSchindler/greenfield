#ifndef GREENFIELD_PCI_IRQ_H
#define GREENFIELD_PCI_IRQ_H

#include "cpu.h"
#include "pci.h"

typedef struct PciMsix {
    volatile u32 *table;
    const volatile u64 *pending;
    u16 count;
    u8 capability;
} PciMsix;

typedef struct PciInterrupt {
    PciMsix msix;
    IrqRoute route;
    u8 msi;
} PciInterrupt;

bool pci_msix_init(const PciDevice *dev, const PciBar bars[PCI_BARS], PciMsix *msix);
bool pci_msix_route(const PciMsix *msix, u16 index, const IrqRoute *route);
bool pci_msix_mask(const PciMsix *msix, u16 index, bool masked);
bool pci_msix_pending(const PciMsix *msix, u16 index);
bool pci_msix_enable(const PciDevice *dev, const PciMsix *msix);
void pci_msix_disable(const PciDevice *dev, PciMsix *msix);
bool pci_interrupt_start(const PciDevice *dev, PciInterrupt *interrupt, bool try_msix,
                         IrqHandler *handler, void *context);
void pci_interrupt_stop(const PciDevice *dev, PciInterrupt *interrupt);

#endif
