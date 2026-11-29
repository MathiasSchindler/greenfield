#include "../net_commands.h"
#include "tcp_greenfield.h"
#include "net_ipv6.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 port;
    if (args->count != 3 || !net_number(args->word[2], 65535, &port)) {
        BOOT_WARN("usage: tcpcheck HOST PORT\n");
        boot_exit(2);
    }
    Net net;
    u32 dest = 0;
    u8 dest6[16];
    bool v6 = net_ipv6_parse(args->word[1], dest6);
    if (!net_open(&net, !v6) || (!v6 && !net_target(&net, args->word[1], &dest))) boot_exit(1);
    u64 start = time_ns();
    i64 connection = v6 ? tcp_connect6(&net, dest6, (unsigned short)port) :
                          tcp_connect(&net, dest, (unsigned short)port);
    if (connection < 0) die("tcpcheck: connection failed");
    u64 elapsed = time_ns() - start;
    tcp_finish((u64)connection);
    tcp_pump();
    Out out = {0};
    out_text(&out, "connected to ");
    if (v6) { out_char(&out, '['); out_text(&out, args->word[1]); out_char(&out, ']'); }
    else out_ip(&out, dest);
    out_char(&out, ':'); out_u64(&out, port);
    out_text(&out, " in "); out_u64(&out, elapsed / 1000);
    out_text(&out, " us\n");
    out_flush(&out, 1);
    boot_exit(0);
}
