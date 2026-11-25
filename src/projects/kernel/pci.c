#include "pci.h"
#include "port.h"

u32 pci_read32(const PciDevice *dev, usize offset) {
    if (!dev->config) {
        out32(0xcf8, 0x80000000u | (u32)dev->bus << 16 | (u32)dev->slot << 11 |
            (u32)dev->function << 8 | (u32)offset);
        return in32(0xcfc);
    }
    return *(const volatile u32 *)(dev->config + offset);
}

void pci_write16(const PciDevice *dev, usize offset, u16 value) {
    if (!dev->config) {
        out32(0xcf8, 0x80000000u | (u32)dev->bus << 16 | (u32)dev->slot << 11 |
            (u32)dev->function << 8 | ((u32)offset & ~3u));
        out16((u16)(0xcfc + (offset & 3)), value);
        return;
    }
    *(volatile u16 *)(dev->config + offset) = value;
}

void pci_write32(const PciDevice *dev, usize offset, u32 value) {
    *(volatile u32 *)(dev->config + offset) = value;
}

void pci_enumerate(volatile u8 *ecam, const PciEcam *range, PciVisit *visit) {
    for (u32 bus = range->first_bus; bus <= range->last_bus; bus++)
        for (u32 slot = 0; slot < 32; slot++) {
            PciDevice found = {.config = ecam ? ecam + ((usize)bus << 20) + ((usize)slot << 15) : 0,
                               .bus = (u8)bus, .slot = (u8)slot};
            if ((pci_read32(&found, 0) & 0xffffu) == 0xffffu) continue;
            u32 functions = pci_read32(&found, 12) & 0x00800000u ? 8 : 1;
            for (u32 fn = 0; fn < functions; fn++) {
                found.function = (u8)fn;
                if (fn && ecam) found.config += 4096;
                u32 id = pci_read32(&found, 0);
                if ((id & 0xffffu) == 0xffffu) continue;
                u32 class_revision = pci_read32(&found, 8);
                found.vendor = (u16)id;
                found.device = (u16)(id >> 16);
                found.class_code = class_revision >> 8;
                found.revision = (u8)class_revision;
                visit(&found);
            }
        }
}

bool pci_assigned_memory_bar0(const PciDevice *dev, u64 *address) {
    if ((pci_read32(dev, 12) >> 16 & 0x7fu) != 0) return false;
    u32 low = pci_read32(dev, 16), kind = low & 7;
    if (kind != 0 && kind != 4) return false;
    *address = (u64)(kind == 4 ? pci_read32(dev, 20) : 0) << 32 | (low & ~15u);
    return *address != 0;
}

