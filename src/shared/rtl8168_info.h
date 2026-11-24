#ifndef GREENFIELD_RTL8168_INFO_H
#define GREENFIELD_RTL8168_INFO_H

#include "base.h"

enum {
    BOOT_RTL8168_PCI_ONLY, BOOT_RTL8168_LAYOUT, BOOT_RTL8168_MEM_OFF, BOOT_RTL8168_POWER,
    BOOT_RTL8168_BAD_BAR, BOOT_RTL8168_UNREADABLE, BOOT_RTL8168_OTHER_XID, BOOT_RTL8168_REGISTERS
};
enum { BOOT_RTL8168_POWER_UNKNOWN = 255 };
typedef struct BootRtl8168Info {
    u64 bar2;
    u32 bars[6], tx_config;
    u16 pci_command, pci_status, subsystem_vendor, subsystem_device, xid;
    u8 bus, slot, function, revision, state, power, msi, msix, pcie;
    u8 chip_command, phy_status, mac[6], reserved;
} BootRtl8168Info;
_Static_assert(sizeof(BootRtl8168Info) == 64, "RTL8168 diagnostic ABI");

#endif
