#include "../net_commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    enum { MAX_PROBES = 60 };
    u32 count = 20, payload = 8;
    if (args->count < 2 || args->count > 4 ||
        (args->count >= 3 && !net_number(args->word[2], MAX_PROBES, &count)) ||
        (args->count == 4 && (!net_number(args->word[3], 1472, &payload) || payload < 8))) {
        BOOT_WARN("usage: netbench HOST [COUNT (1..60) [ICMP_BYTES (8..1472)]] [&]\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, args->word[1], &dest)) boot_exit(1);
    if (!net_route(&net, dest)) die("netbench: no route or ARP reply");
    u64 rtt[MAX_PROBES], sum = 0;
    u32 received = 0, errors = 0, id = (u32)time_ns() & 65535;
    for (u32 seq = 1; seq <= count; seq++) {
        u32 peer;
        u64 ns;
        int result = net_echo_payload(&net, dest, 64, id, seq, &peer, &ns, payload);
        if (result != 1) {
            if (result) errors++;
            continue;
        }
        sum += ns;
        u32 i = received++;
        for (; i && ns < rtt[i - 1]; i--) rtt[i] = rtt[i - 1];
        rtt[i] = ns;
    }
    Out out = {0};
    out_ip(&out, dest);
    out_text(&out, ": payload "); out_u64(&out, payload);
    out_text(&out, " bytes, attempted "); out_u64(&out, count);
    out_text(&out, " received "); out_u64(&out, received);
    out_text(&out, " lost "); out_u64(&out, count - received);
    out_text(&out, " ICMP errors "); out_u64(&out, errors);
    out_char(&out, '\n');
    if (received) {
        out_text(&out, "RTT us: min "); out_u64(&out, rtt[0] / 1000);
        out_text(&out, " mean "); out_u64(&out, sum / received / 1000);
        out_text(&out, " p95 "); out_u64(&out, rtt[(received * 95 + 99) / 100 - 1] / 1000);
        out_text(&out, " max "); out_u64(&out, rtt[received - 1] / 1000);
        out_char(&out, '\n');
    }
    out_flush(&out, 1);
    boot_exit(received ? 0 : 1);
}
