#include "../commands.h"

static void ipv4(const char *label, u32 address) {
    command_write(label, command_length(label));
    for (u32 i = 32; i;) {
        i -= 8;
        command_decimal((address >> i) & 255u);
        if (i) COMMAND_TEXT(".");
        else COMMAND_TEXT("\n");
    }
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) { BOOT_WARN("usage: netinfo\n"); boot_exit(1); }
    BootNetInfo info;
    if (boot_call(BOOT_NET_INFO, (usize)&info, sizeof info)) {
        BOOT_WARN("netinfo: cannot read network inventory\n");
        boot_exit(1);
    }
    if (info.state == BOOT_NET_ABSENT) COMMAND_TEXT("driver: none (no PCI network device)\n");
    else if (info.state == BOOT_NET_UNSUPPORTED) COMMAND_TEXT("driver: none (unsupported PCI network device)\n");
    else {
        if (info.driver == BOOT_PCI_RTL8168) COMMAND_TEXT("driver: rtl8168h");
        else if (info.driver == BOOT_PCI_RTL8153) COMMAND_TEXT("driver: rtl8153");
        else COMMAND_TEXT("driver: virtio-net");
        if (info.state == BOOT_NET_INACTIVE) COMMAND_TEXT(" (not active)");
        COMMAND_TEXT("\n");
    }
    if (info.state == BOOT_NET_UP) COMMAND_TEXT("link: up\n");
    else if (info.state == BOOT_NET_DOWN) COMMAND_TEXT("link: down\n");
    else COMMAND_TEXT("link: unknown\n");
    if (info.config.address) {
        if (info.config.kind == BOOT_NET_DHCP) COMMAND_TEXT("IPv4: DHCP\n");
        else if (info.config.kind == BOOT_NET_STATIC) COMMAND_TEXT("IPv4: static\n");
        else COMMAND_TEXT("IPv4: emulator default\n");
        ipv4("address: ", info.config.address);
        ipv4("netmask: ", info.config.mask);
        ipv4("gateway: ", info.config.gateway);
        ipv4("DNS: ", info.config.dns);
    } else COMMAND_TEXT("IPv4: not configured\n");
    static const struct { usize key; const char *label; } counters[] = {
        {BOOT_NET_IRQS, "interrupts: "}, {BOOT_NET_ENDPOINT_DROPS, "endpoint drops: "},
        {BOOT_NET_TX_FULL, "TX queue full: "}, {BOOT_NET_TX_RESETS, "TX resets: "},
        {BOOT_NET_TX_COMPLETED, "TX completions: "}, {BOOT_NET_RX_ACCEPTED, "RX frames: "},
        {BOOT_NET_RX_REJECTED, "RX rejected descriptors: "}, {BOOT_NET_RX_RING_FAULTS, "RX ring faults: "},
        {BOOT_NET_USB_TX_TRANSFERS, "USB TX transfers: "}, {BOOT_NET_USB_RX_TRANSFERS, "USB RX transfers: "},
        {BOOT_NET_LINK_MBPS, "link speed (Mb/s): "}, {BOOT_NET_LINK_CHANGES, "link changes: "},
    };
    usize count = info.driver == BOOT_PCI_RTL8153 ? sizeof counters / sizeof *counters :
        info.driver == BOOT_PCI_RTL8168 ? 8 : 4;
    for (usize i = 0; i < count; i++) {
        i64 value = boot_call(BOOT_NET_STATS, counters[i].key, 0);
        if (value < 0) { BOOT_WARN("netinfo: cannot read network counters\n"); boot_exit(1); }
        command_write(counters[i].label, command_length(counters[i].label));
        command_decimal((u64)value);
        COMMAND_TEXT("\n");
    }
    if (info.driver == BOOT_PCI_RTL8153 && info.state != BOOT_NET_INACTIVE) {
        i64 gigabit = boot_call(BOOT_NET_STATS, BOOT_NET_GIGABIT, 0);
        if (gigabit < 0) { BOOT_WARN("netinfo: cannot read gigabit negotiation status\n"); boot_exit(1); }
        COMMAND_TEXT("gigabit full duplex advertised locally: ");
        if (gigabit & BOOT_NET_GIGABIT_LOCAL) COMMAND_TEXT("yes\n");
        else COMMAND_TEXT("no\n");
        COMMAND_TEXT("gigabit full duplex advertised by peer: ");
        if (!(gigabit & BOOT_NET_GIGABIT_PEER_VALID)) COMMAND_TEXT("unknown (negotiation incomplete or link down)\n");
        else if (gigabit & BOOT_NET_GIGABIT_PEER) COMMAND_TEXT("yes\n");
        else COMMAND_TEXT("no\n");
        if (gigabit & BOOT_NET_GIGABIT_FAULT) COMMAND_TEXT("gigabit master/slave configuration fault\n");
    }
    boot_exit(0);
}
