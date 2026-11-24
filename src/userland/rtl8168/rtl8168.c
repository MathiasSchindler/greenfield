#include "../commands.h"
#include "rtl8168_info.h"

static void field(const char *label, u32 value, u32 width) {
    command_write(label, command_length(label));
    command_hex(value, width);
}

static void show_link(u8 link) {
    if (!(link & BOOT_RTL8168_LINK_VALID)) {
        COMMAND_TEXT(" link=unknown");
        return;
    }
    if (!(link & BOOT_RTL8168_LINK_UP)) {
        COMMAND_TEXT(" link=down");
        return;
    }
    COMMAND_TEXT(" link=up");
    switch (link & BOOT_RTL8168_SPEED_MASK) {
    case BOOT_RTL8168_SPEED_10: COMMAND_TEXT(" speed=10 Mb/s"); break;
    case BOOT_RTL8168_SPEED_100: COMMAND_TEXT(" speed=100 Mb/s"); break;
    case BOOT_RTL8168_SPEED_1000: COMMAND_TEXT(" speed=1000 Mb/s"); break;
    default: COMMAND_TEXT(" speed=unknown"); return;
    }
    if (link & BOOT_RTL8168_LINK_FULL) COMMAND_TEXT(" duplex=full");
    else COMMAND_TEXT(" duplex=half");
}

static void show_load(const BootRtl8168Load *result) {
    COMMAND_TEXT("rtl8168: load TX completions ");
    command_decimal(result->transmitted);
    COMMAND_TEXT(" frames, matched ");
    command_decimal(result->received);
    COMMAND_TEXT(" replies of ");
    command_decimal(BOOT_RTL8168_LOAD_FRAMES);
    COMMAND_TEXT(" (");
    command_decimal(BOOT_RTL8168_LOAD_FRAME_BYTES);
    COMMAND_TEXT(" bytes/frame, ");
    command_decimal(result->elapsed_ns / 1000000);
    COMMAND_TEXT(" ms");
    if (result->elapsed_ns) {
        u64 tenths = (u64)result->received * BOOT_RTL8168_LOAD_FRAME_BYTES * 80000 / result->elapsed_ns;
        COMMAND_TEXT(", ");
        command_decimal(tenths / 10);
        COMMAND_TEXT(".");
        command_decimal(tenths % 10);
        COMMAND_TEXT(" Mb/s per direction");
    }
    COMMAND_TEXT(")\n");
    COMMAND_TEXT("rtl8168: small-frame peer ready=");
    command_decimal(result->ready);
    COMMAND_TEXT(" load RX descriptors=");
    command_decimal(result->rx_descriptors);
    field(" ISR=0x", result->irq_status, 4);
    field(" PHYstatus=0x", result->phy_status, 2);
    COMMAND_TEXT("\n");
}

static _Noreturn void packet_test(bool load) {
    BootRtl8168Load result = {0};
    i64 status = boot_call(BOOT_RTL8168_TEST, load ? (usize)&result : 0, load ? sizeof result : 0);
    if (load && (status == 0 || result.elapsed_ns || result.phy_status)) show_load(&result);
    switch (status) {
    case 0:
        if (load) BOOT_PRINT("rtl8168: load complete\n");
        else BOOT_PRINT("rtl8168: transmitted probe and received matching reply\n");
        boot_exit(0);
    case BOOT_UNSUPPORTED: BOOT_WARN("rtl8168: packet test needs the experimental QEMU UEFI build without a guest IOMMU\n"); break;
    case BOOT_NOT_FOUND: BOOT_WARN("rtl8168: no Realtek 10ec:8168 Ethernet controller found\n"); break;
    case BOOT_NO_SPACE: BOOT_WARN("rtl8168: multiple matching controllers; inspect lspci\n"); break;
    case BOOT_RTL8168_TEST_PCI: BOOT_WARN("rtl8168: PCI preflight failed (BAR, power, interrupt or DMA state)\n"); break;
    case BOOT_RTL8168_TEST_IDENTITY: BOOT_WARN("rtl8168: XID 541 or a valid MAC address was not found\n"); break;
    case BOOT_RTL8168_TEST_RESET: BOOT_WARN("rtl8168: MAC reset did not complete\n"); break;
    case BOOT_RTL8168_TEST_PHY: BOOT_WARN("rtl8168: could not read or restart PHY control over OCP\n"); break;
    case BOOT_RTL8168_TEST_LINK: BOOT_WARN("rtl8168: PHY did not report link up within 5 seconds of restarting autonegotiation\n"); break;
    case BOOT_RTL8168_TEST_PEER: BOOT_WARN("rtl8168: no small-frame readiness reply from peer\n"); break;
    case BOOT_RTL8168_TEST_TX: BOOT_WARN("rtl8168: transmit descriptor did not complete\n"); break;
    case BOOT_RTL8168_TEST_RX: BOOT_WARN("rtl8168: did not receive all matching peer replies\n"); break;
    case BOOT_RTL8168_TEST_STOP: BOOT_WARN("rtl8168: cannot confirm DMA stopped; power off this VM before retrying\n"); break;
    default: BOOT_WARN("rtl8168: packet test rejected\n"); break;
    }
    boot_exit(1);
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count == 2 && command_is(args->word[1], "test")) packet_test(false);
    if (args->count == 2 && command_is(args->word[1], "load")) packet_test(true);
    if (args->count != 1) {
        BOOT_WARN("usage: rtl8168 [test|load]\n");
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
        show_link(info.link);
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
