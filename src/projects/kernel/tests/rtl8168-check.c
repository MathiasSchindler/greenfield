#include "drivers/rtl8168.h"

static u32 pci[64] = {
    [0x04 / 4] = 0x00100007, [0x10 / 4] = 0x0000d001, [0x18 / 4] = 0xfcc04004,
    [0x20 / 4] = 0xfcc00004, [0x2c / 4] = 0x372817aa, [0x34 / 4] = 0x40,
    [0x40 / 4] = 0x5001, [0x50 / 4] = 0x6005, [0x60 / 4] = 0x7010, [0x70 / 4] = 0x11,
};
static bool invalid_read;

u32 pci_read32(const PciDevice *dev, usize offset) {
    (void)dev;
    if (offset >= sizeof pci || offset % 4) {
        invalid_read = true;
        return (u32)-1;
    }
    return pci[offset / 4];
}

int main(void) {
    PciDevice dev = {.class_code = 0x020000, .vendor = 0x10ec, .device = 0x8139, .bus = 8, .revision = 0x15};
    if (rtl8168_matches(&dev)) return 1;
    dev.device = 0x8168;
    if (!rtl8168_matches(&dev)) return 2;
    BootRtl8168Info info;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_PCI_ONLY || info.bar2 != 0xfcc04000 ||
        info.bus != 8 || info.pci_command != 7 || info.power != 0 ||
        info.subsystem_vendor != 0x17aa || info.subsystem_device != 0x3728 ||
        info.msi != 0x50 || info.pcie != 0x60 || info.msix != 0x70) return 3;

    u32 registers[64] = {[0x40 / 4] = 0x54100000};
    u8 *mmio = (u8 *)registers;
    mmio[0] = 2;
    mmio[5] = 0xaa;
    mmio[0x37] = 0x0c;
    mmio[0x6c] = 0x13;
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_REGISTERS || info.xid != 0x541 ||
        info.mac[0] != 2 || info.mac[5] != 0xaa || info.chip_command != 0x0c || info.phy_status != 0x13) return 4;
    registers[0x40 / 4] = 0x53900000;
    rtl8168_read_pci(&dev, &info);
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_OTHER_XID || info.mac[0] || info.phy_status) return 5;
    registers[0x40 / 4] = (u32)-1;
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_UNREADABLE) return 6;

    pci[0x04 / 4] &= ~2u;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_MEM_OFF) return 7;
    pci[0x04 / 4] |= 2;
    pci[0x44 / 4] = 3;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_POWER || info.power != 3) return 8;
    pci[0x44 / 4] = 0;
    pci[0x70 / 4] |= 0x4000;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_POWER || info.power != BOOT_RTL8168_POWER_UNKNOWN) return 9;
    pci[0x70 / 4] = 0x11;
    pci[0x18 / 4] = 4;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_BAD_BAR) return 10;

    pci[0x18 / 4] = 0xfcc04004;
    dev.revision = 0x14;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_LAYOUT || invalid_read) return 11;
    return 0;
}
