#include "../commands.h"
#include "rtl8168_info.h"

static void field(const char *label, u32 value, u32 width) {
    command_write(label, command_length(label));
    command_hex(value, width);
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: rtl8168\n");
        boot_exit(1);
    }
    BootRtl8168Info info;
    i64 status = boot_call(BOOT_RTL8168_INFO, (usize)&info, sizeof info);
    if (status) {
        if (status == BOOT_NOT_FOUND) BOOT_WARN("rtl8168: no Realtek 10ec:8168 Ethernet controller found\n");
        else if (status == BOOT_NO_SPACE) BOOT_WARN("rtl8168: multiple matching controllers; inspect lspci\n");
        else BOOT_WARN("rtl8168: cannot read diagnostics\n");
        boot_exit(1);
    }
    field("rtl8168: ", info.bus, 2);
    field(":", info.slot, 2);
    field(".", info.function, 1);
    field(" 10ec:8168 rev=", info.revision, 2);
    field(" subsystem=", info.subsystem_vendor, 4);
    field(":", info.subsystem_device, 4);
    field("\nPCI command=0x", info.pci_command, 4);
    field(" status=0x", info.pci_status, 4);
    if (info.pci_command & 4) COMMAND_TEXT(" bus-master=on");
    else COMMAND_TEXT(" bus-master=off");
    if (info.power == BOOT_RTL8168_POWER_UNKNOWN) COMMAND_TEXT(" power=unknown");
    else field(" power=D", info.power, 1);
    field(" MSI=0x", info.msi, 2);
    field(" MSI-X=0x", info.msix, 2);
    field(" PCIe=0x", info.pcie, 2);
    COMMAND_TEXT("\nBAR dwords:");
    for (usize i = 0; i < 6; i++) field(" ", info.bars[i], 8);
    COMMAND_TEXT("\n");
    if (info.bar2) {
        field("BAR2 base=0x", (u32)(info.bar2 >> 32), 8);
        field("", (u32)info.bar2, 8);
        COMMAND_TEXT("\n");
    }
    if (info.state >= BOOT_RTL8168_UNREADABLE) {
        field("TxConfig=0x", info.tx_config, 8);
        if (info.state != BOOT_RTL8168_UNREADABLE) field(" XID=0x", info.xid, 3);
        COMMAND_TEXT("\n");
    }
    switch (info.state) {
    case BOOT_RTL8168_PCI_ONLY: COMMAND_TEXT("Registers skipped: UEFI boot is required.\n"); break;
    case BOOT_RTL8168_LAYOUT: COMMAND_TEXT("Registers skipped: unverified PCI revision or BAR layout.\n"); break;
    case BOOT_RTL8168_MEM_OFF: COMMAND_TEXT("Registers skipped: PCI memory decoding is disabled.\n"); break;
    case BOOT_RTL8168_POWER: COMMAND_TEXT("Registers skipped: PCI power state is not confirmed D0.\n"); break;
    case BOOT_RTL8168_BAD_BAR: COMMAND_TEXT("Registers skipped: BAR2 is unassigned or unsafe to map.\n"); break;
    case BOOT_RTL8168_UNREADABLE: COMMAND_TEXT("Registers skipped: TxConfig read returned all ones.\n"); break;
    case BOOT_RTL8168_OTHER_XID: COMMAND_TEXT("Registers skipped: chip is not the verified XID 541.\n"); break;
    case BOOT_RTL8168_REGISTERS:
        field("ChipCmd=0x", info.chip_command, 2);
        field(" PHYstatus=0x", info.phy_status, 2);
        if (info.phy_status & 2) COMMAND_TEXT(" link=up");
        else COMMAND_TEXT(" link=down");
        COMMAND_TEXT("\nMAC=");
        for (usize i = 0; i < sizeof info.mac; i++) field(i ? ":" : "", info.mac[i], 2);
        COMMAND_TEXT("\n");
        break;
    default:
        BOOT_WARN("rtl8168: unknown diagnostic status\n");
        boot_exit(1);
    }
    boot_exit(0);
}
