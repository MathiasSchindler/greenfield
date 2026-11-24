#include "../net_commands.h"
#include "tcp_greenfield.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 port;
    if (args->count != 3 || !net_number(args->word[2], 65535, &port)) {
        BOOT_WARN("usage: tcpcheck HOST PORT\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, args->word[1], &dest)) boot_exit(1);
    u64 start = time_ns();
    i64 connection = tcp_connect(&net, dest, (unsigned short)port);
    if (connection < 0) die("tcpcheck: connection failed");
    u64 elapsed = time_ns() - start;
    tcp_finish((u64)connection);
    tcp_pump();
    Out out = {0};
    out_text(&out, "connected to "); out_ip(&out, dest);
    out_char(&out, ':'); out_u64(&out, port);
    out_text(&out, " in "); out_u64(&out, elapsed / 1000);
    out_text(&out, " us\n");
    out_flush(&out, 1);
    boot_exit(0);
}
