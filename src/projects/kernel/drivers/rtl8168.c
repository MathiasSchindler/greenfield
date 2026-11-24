#include "rtl8168.h"

enum { PCI_COMMAND_MEMORY = 2, PCI_STATUS_CAPS = 0x10, PCI_CAP_PM = 1,
       PCI_CAP_MSI = 5, PCI_CAP_PCIE = 0x10, PCI_CAP_MSIX = 0x11 };
enum { MAC_ADDRESS = 0, CHIP_COMMAND = 0x37, TX_CONFIG = 0x40, PHY_STATUS = 0x6c };

bool rtl8168_matches(const PciDevice *dev) {
    return dev->vendor == 0x10ec && dev->device == 0x8168 && dev->class_code == 0x020000;
}

static void read_caps(const PciDevice *dev, BootRtl8168Info *info) {
    if (!(info->pci_status & PCI_STATUS_CAPS)) return;
    u8 at = (u8)pci_read32(dev, 0x34);
    u64 seen = 0;
    while (at) {
        if (at < 0x40 || at % 4 || (seen & (1ull << (at / 4)))) {
            info->power = BOOT_RTL8168_POWER_UNKNOWN;
            return;
        }
        seen |= 1ull << (at / 4);
        u32 cap = pci_read32(dev, at);
        switch ((u8)cap) {
        case PCI_CAP_PM:
            if (at <= 0xf8) {
                u32 pmcsr = pci_read32(dev, (usize)at + 4);
                if (pmcsr != (u32)-1) info->power = (u8)(pmcsr & 3);
            }
            break;
        case PCI_CAP_MSI: info->msi = at; break;
        case PCI_CAP_PCIE: info->pcie = at; break;
        case PCI_CAP_MSIX: info->msix = at; break;
        }
        at = (u8)(cap >> 8);
    }
}

void rtl8168_read_pci(const PciDevice *dev, BootRtl8168Info *info) {
    u32 command = pci_read32(dev, 4);
    *info = (BootRtl8168Info){
        .bus = dev->bus, .slot = dev->slot, .function = dev->function, .revision = dev->revision,
        .pci_command = (u16)command, .pci_status = (u16)(command >> 16),
        .state = BOOT_RTL8168_LAYOUT, .power = BOOT_RTL8168_POWER_UNKNOWN,
    };
    if (pci_read32(dev, 0x0c) & 0x007f0000u) return;
    u32 subsystem = pci_read32(dev, 0x2c);
    info->subsystem_vendor = (u16)subsystem;
    info->subsystem_device = (u16)(subsystem >> 16);
    for (usize i = 0; i < 6; i++) info->bars[i] = pci_read32(dev, 0x10 + i * 4);
    read_caps(dev, info);

    // Only the captured 8168H layout: a port BAR0, no BAR1, and 64-bit MMIO BAR2.
    if (dev->revision != 0x15 || !(info->bars[0] & 1) || info->bars[1] ||
        (info->bars[2] & 7) != 4) return;
    info->bar2 = (u64)info->bars[3] << 32 | (info->bars[2] & ~15u);
    if (!info->bar2) info->state = BOOT_RTL8168_BAD_BAR;
    else if (!(command & PCI_COMMAND_MEMORY)) info->state = BOOT_RTL8168_MEM_OFF;
    else if (info->power != 0) info->state = BOOT_RTL8168_POWER;
    else info->state = BOOT_RTL8168_PCI_ONLY;
}

void rtl8168_read_registers(const volatile u8 *mmio, BootRtl8168Info *info) {
    info->tx_config = *(const volatile u32 *)(mmio + TX_CONFIG);
    if (info->tx_config == (u32)-1) {
        info->state = BOOT_RTL8168_UNREADABLE;
        return;
    }
    info->xid = (u16)(info->tx_config >> 20 & 0xfcf);
    if (info->xid != 0x541) {
        info->state = BOOT_RTL8168_OTHER_XID;
        return;
    }
    info->chip_command = mmio[CHIP_COMMAND];
    info->phy_status = mmio[PHY_STATUS];
    for (usize i = 0; i < sizeof info->mac; i++) info->mac[i] = mmio[MAC_ADDRESS + i];
    info->state = BOOT_RTL8168_REGISTERS;
}
