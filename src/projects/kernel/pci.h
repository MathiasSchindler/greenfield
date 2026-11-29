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

enum { PCI_CAP_PM = 1, PCI_CAP_MSI = 5, PCI_CAP_VENDOR = 9,
       PCI_CAP_PCIE = 0x10, PCI_CAP_MSIX = 0x11, PCI_BARS = 6 };
typedef struct PciBar { u64 base, size; } PciBar;

typedef void PciVisit(const PciDevice *dev);
enum { PCI_ECAM_SLOT = 3, PCI_MMIO_SLOT = 4 };

#ifdef UEFI_AMDVI
static inline u16 pci_requester(const PciDevice *dev) {
    return (u16)((u16)dev->bus << 8 | (u16)dev->slot << 3 | dev->function);
}
bool uefi_claim_dma(const PciDevice *dev);
#endif
void pci_map_init(void);
bool pci_ecam_init(const PciEcam *range);
bool pci_q35_ecam_init(void);
PciDevice pci_device(u8 bus, u8 slot, u8 function);
void pci_enumerate(PciVisit *visit);
u32 pci_find(u16 vendor, u16 first_id, u16 second_id, PciDevice *dev);
u32 pci_read32(const PciDevice *dev, usize offset);
void pci_write16(const PciDevice *dev, usize offset, u16 value);
void pci_write32(const PciDevice *dev, usize offset, u32 value);
bool pci_capabilities(const PciDevice *dev, u64 *positions);
u8 pci_capability(const PciDevice *dev, u64 positions, u8 id);
bool pci_memory_bar(const PciDevice *dev, u8 index, u64 *base);
bool pci_assigned_memory_bar0(const PciDevice *dev, u64 *address);
bool pci_probe_bar(const PciDevice *dev, u8 index, PciBar *bar);
volatile u8 *pci_map_bar(const PciBar *bar, usize offset, usize size);
u8 pci_enable_msi(const PciDevice *dev, u32 apic_id, u8 vector);
void pci_disable_msi(const PciDevice *dev, u8 capability);

#endif
