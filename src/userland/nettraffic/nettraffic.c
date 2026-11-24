#include "../net_commands.h"

static void snapshot(BootNetTraffic *counts) {
    if (boot_call(BOOT_NET_TRAFFIC, (usize)counts, sizeof *counts))
        die("nettraffic: cannot read traffic counters");
}

static void row(const char *label, BootTrafficCount rx, BootTrafficCount tx) {
    Out out = {0};
    out_text(&out, label);
    out_text(&out, "  "); out_u64(&out, rx.frames);
    out_text(&out, "  "); out_u64(&out, rx.bytes);
    out_text(&out, "  "); out_u64(&out, tx.frames);
    out_text(&out, "  "); out_u64(&out, tx.bytes);
    out_char(&out, '\n');
    out_flush(&out, 1);
}

static void metric(const char *label, u64 value) {
    Out out = {0};
    out_text(&out, label);
    out_u64(&out, value);
    out_char(&out, '\n');
    out_flush(&out, 1);
}

BOOT_MAIN void _start(const BootArgs *args) {
    u32 seconds = 0;
    if (args->count != 1 && (args->count != 2 || !net_number(args->word[1], 60, &seconds))) {
        BOOT_WARN("usage: nettraffic [SECONDS (1..60)] [&]\n");
        boot_exit(2);
    }
    BootNetTraffic first = {0}, last;
    u64 start = 0;
    if (seconds) {
        Net net;
        if (!net_open(&net, false)) boot_exit(1);
        snapshot(&first);
        start = time_ns();
        u64 end = start + seconds * NET_SECOND;
        BOOT_PRINT("nettraffic: sampling\n");
        for (u64 now; (now = time_ns()) < end;) {
            i64 status = boot_call(BOOT_NET_IDLE, end - now, BOOT_NET_IDLE_DRAIN);
            if (status == BOOT_NET_LINK_CHANGED) die("nettraffic: link changed during sample");
            if (status) die("nettraffic: network wait failed");
        }
    }
    snapshot(&last);
    u64 elapsed = seconds ? time_ns() - start : 0;
    BOOT_PRINT("type  RX frames  RX bytes  TX frames  TX bytes\n");
    static const char *const labels[BOOT_TRAFFIC_COUNT] = {
        [BOOT_TRAFFIC_TOTAL] = "total",
        [BOOT_TRAFFIC_ARP] = "ARP", [BOOT_TRAFFIC_DHCP] = "DHCPv4", [BOOT_TRAFFIC_DNS] = "DNSv4",
        [BOOT_TRAFFIC_ICMP4] = "ICMPv4", [BOOT_TRAFFIC_TCP4] = "other TCPv4", [BOOT_TRAFFIC_UDP4] = "other UDPv4",
        [BOOT_TRAFFIC_IPV4_OTHER] = "other IPv4", [BOOT_TRAFFIC_IPV6] = "IPv6", [BOOT_TRAFFIC_ETH_OTHER] = "other Ethernet",
        [BOOT_TRAFFIC_UNICAST] = "unicast", [BOOT_TRAFFIC_MULTICAST] = "multicast", [BOOT_TRAFFIC_BROADCAST] = "broadcast",
    };
    for (usize i = 0; i < BOOT_TRAFFIC_COUNT; i++) {
        if (i == BOOT_TRAFFIC_ARP) BOOT_PRINT("by protocol:\n");
        if (i == BOOT_TRAFFIC_UNICAST) BOOT_PRINT("by destination MAC:\n");
        BootTrafficCount rx = {last.rx[i].frames - first.rx[i].frames, last.rx[i].bytes - first.rx[i].bytes};
        BootTrafficCount tx = {last.tx[i].frames - first.tx[i].frames, last.tx[i].bytes - first.tx[i].bytes};
        row(labels[i], rx, tx);
    }
    if (seconds) metric("sample us: ", elapsed / 1000);
    BOOT_PRINT("receive polling and scheduler:\n");
    metric("RX polls: ", last.polls - first.polls);
    metric("RX empty polls: ", last.empty_polls - first.empty_polls);
    metric("RX budget hits: ", last.budget_hits - first.budget_hits);
    metric("scheduler network service us: ", (last.service_ns - first.service_ns) / 1000);
    metric("network timer waits: ", last.timer_waits - first.timer_waits);
    metric("network timer wakes: ", last.timer_wakes - first.timer_wakes);
    metric("network polling wakes: ", last.polling_wakes - first.polling_wakes);
    metric("network interrupt-only waits: ", last.irq_waits - first.irq_waits);
    metric("NIC interrupts: ", last.interrupts - first.interrupts);
    metric("endpoint drops: ", last.endpoint_drops - first.endpoint_drops);
    boot_exit(0);
}
