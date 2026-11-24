#ifndef GREENFIELD_RTL8168_INFO_H
#define GREENFIELD_RTL8168_INFO_H

#include "base.h"

enum {
    BOOT_RTL8168_PCI_ONLY, BOOT_RTL8168_LAYOUT, BOOT_RTL8168_MEM_OFF, BOOT_RTL8168_POWER,
    BOOT_RTL8168_BAD_BAR, BOOT_RTL8168_UNREADABLE, BOOT_RTL8168_OTHER_XID, BOOT_RTL8168_REGISTERS
};
enum { BOOT_RTL8168_POWER_UNKNOWN = 255 };
enum {
    BOOT_RTL8168_LINK_VALID = 0x80, BOOT_RTL8168_LINK_UP = 0x40, BOOT_RTL8168_LINK_FULL = 0x20,
    BOOT_RTL8168_SPEED_MASK = 3, BOOT_RTL8168_SPEED_10 = 1, BOOT_RTL8168_SPEED_100 = 2,
    BOOT_RTL8168_SPEED_1000 = 3
};
enum {
    BOOT_RTL8168_TEST_PCI = 1, BOOT_RTL8168_TEST_IDENTITY, BOOT_RTL8168_TEST_RESET,
    BOOT_RTL8168_TEST_LINK, BOOT_RTL8168_TEST_TX, BOOT_RTL8168_TEST_RX, BOOT_RTL8168_TEST_STOP,
    BOOT_RTL8168_TEST_PHY, BOOT_RTL8168_TEST_PEER
};
typedef struct BootRtl8168Info {
    u64 bar2;
    u32 bars[6], tx_config;
    u16 pci_command, pci_status, subsystem_vendor, subsystem_device, xid;
    u8 bus, slot, function, revision, state, power, msi, msix, pcie;
    u8 chip_command, phy_status, mac[6], link;
} BootRtl8168Info;
_Static_assert(sizeof(BootRtl8168Info) == 64, "RTL8168 diagnostic ABI");

enum { BOOT_RTL8168_LOAD_FRAMES = 4096, BOOT_RTL8168_LOAD_FRAME_BYTES = 1514 };
typedef struct BootRtl8168Load {
    u64 elapsed_ns;
    u32 transmitted, received, rx_descriptors;
    u16 irq_status;
    u8 phy_status, ready;
} BootRtl8168Load;
_Static_assert(sizeof(BootRtl8168Load) == 24, "RTL8168 load result ABI");

#endif
