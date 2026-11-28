#include "pci_irq.h"

enum { MSIX_ENABLE = 1u << 15, MSIX_FUNCTION_MASK = 1u << 14, MSIX_ENTRY_MASK = 1 };

bool pci_msix_init(const PciDevice *dev, const PciBar bars[PCI_BARS], PciMsix *msix) {
    u64 caps;
    if (!pci_capabilities(dev, &caps)) return false;
    u8 cap = pci_capability(dev, caps, PCI_CAP_MSIX);
    if (!cap || cap > 0xf4) return false;
    u16 control = (u16)(pci_read32(dev, cap) >> 16);
    u16 count = (u16)((control & 0x7ff) + 1);
    u32 table = pci_read32(dev, cap + 4u), pba = pci_read32(dev, cap + 8u);
    u32 tb = table & 7, pb = pba & 7;
    usize to = table & ~7u, po = pba & ~7u;
    usize ts = (usize)count * 16, ps = ((usize)count + 63) / 64 * 8;
    if (tb >= PCI_BARS || pb >= PCI_BARS ||
        (tb == pb && to < po + ps && po < to + ts)) return false;
    volatile u8 *table_map = pci_map_bar(&bars[tb], to, ts);
    const volatile u8 *pba_map = pci_map_bar(&bars[pb], po, ps);
    if (!table_map || !pba_map) return false;

    u8 msi = pci_capability(dev, caps, PCI_CAP_MSI);
    if (msi) pci_disable_msi(dev, msi);
    pci_write16(dev, cap + 2u, MSIX_ENABLE | MSIX_FUNCTION_MASK);
    if (((pci_read32(dev, cap) >> 16) & (MSIX_ENABLE | MSIX_FUNCTION_MASK)) !=
         (MSIX_ENABLE | MSIX_FUNCTION_MASK)) {
        pci_write16(dev, cap + 2u, MSIX_FUNCTION_MASK);
        return false;
    }
    *msix = (PciMsix){(volatile u32 *)table_map, (const volatile u64 *)pba_map, count, cap};
    for (u16 i = 0; i < count; i++) (void)pci_msix_mask(msix, i, true);
    return true;
}

bool pci_msix_mask(const PciMsix *msix, u16 index, bool masked) {
    if (index >= msix->count) return false;
    volatile u32 *control = &msix->table[(usize)index * 4 + 3];
    *control = masked ? MSIX_ENTRY_MASK : 0;
    (void)*control;
    return true;
}

bool pci_msix_pending(const PciMsix *msix, u16 index) {
    return index < msix->count && (msix->pending[index / 64] & (1ull << (index % 64)));
}

bool pci_msix_route(const PciMsix *msix, u16 index, const IrqRoute *route) {
    if (!route->cpu || route->apic_id >= 255 || !pci_msix_mask(msix, index, true)) return false;
    volatile u32 *entry = &msix->table[(usize)index * 4];
    entry[0] = 0xfee00000u | route->apic_id << 12;
    entry[1] = 0;
    entry[2] = route->vector;
    return pci_msix_mask(msix, index, false);
}

bool pci_msix_enable(const PciDevice *dev, const PciMsix *msix) {
    if (!msix->capability) return false;
    pci_write16(dev, msix->capability + 2u, MSIX_ENABLE);
    u16 control = (u16)(pci_read32(dev, msix->capability) >> 16);
    return (control & (MSIX_ENABLE | MSIX_FUNCTION_MASK)) == MSIX_ENABLE;
}

void pci_msix_disable(const PciDevice *dev, PciMsix *msix) {
    if (!msix->capability) return;
    pci_write16(dev, msix->capability + 2u, MSIX_ENABLE | MSIX_FUNCTION_MASK);
    for (u16 i = 0; i < msix->count; i++) (void)pci_msix_mask(msix, i, true);
    pci_write16(dev, msix->capability + 2u, MSIX_FUNCTION_MASK);
    (void)pci_read32(dev, msix->capability);
    *msix = (PciMsix){0};
}

bool pci_interrupt_start(const PciDevice *dev, PciInterrupt *interrupt, bool try_msix,
                         IrqHandler *handler, void *context) {
    u64 caps;
    if (!pci_capabilities(dev, &caps) || !irq_allocate(0, handler, context, &interrupt->route)) return false;
    u8 cap = pci_capability(dev, caps, PCI_CAP_MSIX);
    if (try_msix && cap && cap <= 0xf4) {
        PciBar bars[PCI_BARS] = {0};
        u8 table = (u8)pci_read32(dev, cap + 4u) & 7, pba = (u8)pci_read32(dev, cap + 8u) & 7;
        if (table < PCI_BARS && pba < PCI_BARS && pci_probe_bar(dev, table, &bars[table]) &&
            (pba == table || pci_probe_bar(dev, pba, &bars[pba])) &&
            pci_msix_init(dev, bars, &interrupt->msix) &&
            pci_msix_route(&interrupt->msix, 0, &interrupt->route) &&
            pci_msix_enable(dev, &interrupt->msix)) return true;
        pci_msix_disable(dev, &interrupt->msix);
    }
    interrupt->msi = pci_enable_msi(dev, interrupt->route.apic_id, interrupt->route.vector);
    if (interrupt->msi) return true;
    irq_release(&interrupt->route);
    return false;
}

void pci_interrupt_stop(const PciDevice *dev, PciInterrupt *interrupt) {
    pci_msix_disable(dev, &interrupt->msix);
    if (interrupt->msi) {
        pci_disable_msi(dev, interrupt->msi);
        interrupt->msi = 0;
    }
    irq_release(&interrupt->route);
}
