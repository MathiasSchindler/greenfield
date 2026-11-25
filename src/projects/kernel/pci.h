#ifndef GREENFIELD_KERNEL_PCI_H
#define GREENFIELD_KERNEL_PCI_H

#include "base.h"

typedef struct PciEcam {
    u64 base;
    u32 first_bus, last_bus;
} PciEcam;

typedef struct PciDevice {
    volatile u8 *config;
    u32 class_code;
    u16 vendor, device;
    u8 bus, slot, function, revision;
} PciDevice;

typedef void PciVisit(const PciDevice *dev);
void pci_enumerate(volatile u8 *ecam, const PciEcam *range, PciVisit *visit);
u32 pci_read32(const PciDevice *dev, usize offset);
void pci_write16(const PciDevice *dev, usize offset, u16 value);
void pci_write32(const PciDevice *dev, usize offset, u32 value);
bool pci_assigned_memory_bar0(const PciDevice *dev, u64 *address);
u8 pci_enable_msi(const PciDevice *dev, u32 apic_id, u8 vector);
void pci_disable_msi(const PciDevice *dev, u8 capability);

#endif
