#include "../net_commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 hops = 8;
    if (args->count < 2 || args->count > 3 ||
        (args->count == 3 && !net_number(args->word[2], 16, &hops))) {
        BOOT_WARN("usage: traceroute HOST [HOPS (1..16)]\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, args->word[1], &dest)) boot_exit(1);
    if (!net_route(&net, dest)) { BOOT_WARN("traceroute: no route or ARP reply\n"); boot_exit(1); }
    u32 id = (u32)time_ns() & 65535;
    for (u32 hop = 1; hop <= hops; hop++) {
        u64 elapsed;
        u32 peer;
        int result = net_echo(&net, dest, (u8)hop, id, hop, &peer, &elapsed);
        Out out = {0};
        out_u64(&out, hop);
        out_text(&out, "  ");
        if (!result) out_char(&out, '*');
        else {
            out_ip(&out, peer);
            out_text(&out, "  ");
            out_u64(&out, elapsed / 1000);
            out_text(&out, " us");
            if (result == 3) out_text(&out, " unreachable");
        }
        out_char(&out, '\n');
        out_flush(&out, 1);
        if (result == 1 || result == 3) boot_exit(result == 1 ? 0 : 1);
    }
    boot_exit(1);
}
