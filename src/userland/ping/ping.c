#include "../net_commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 count = 1;
    if (args->count < 2 || args->count > 3 ||
        (args->count == 3 && !net_number(args->word[2], 8, &count))) {
        BOOT_WARN("usage: ping HOST [COUNT (1..8)]\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, args->word[1], &dest)) boot_exit(1);
    if (!net_route(&net, dest)) { BOOT_WARN("ping: no route or ARP reply\n"); boot_exit(1); }
    bool received = false;
    u32 id = (u32)time_ns() & 65535;
    for (u32 seq = 1; seq <= count; seq++) {
        u32 peer;
        u64 elapsed;
        int result = net_echo(&net, dest, 64, id, seq, &peer, &elapsed);
        Out out = {0};
        if (result == 1) {
            received = true;
            out_text(&out, "reply from "); out_ip(&out, peer);
            out_text(&out, " seq="); out_u64(&out, seq);
            out_text(&out, " time="); out_u64(&out, elapsed / 1000);
            out_text(&out, " us\n");
        } else if (result) {
            out_text(&out, "no echo reply; ICMP error from "); out_ip(&out, peer);
            out_char(&out, '\n');
        } else out_text(&out, "ping: timed out\n");
        out_flush(&out, 1);
    }
    boot_exit(received ? 0 : 1);
}
