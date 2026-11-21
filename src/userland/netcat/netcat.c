#include "../net_commands.h"
#include "tcp_greenfield.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u32 port;
    if (args->count < 3 || args->count > 4 || !net_number(args->word[2], 65535, &port)) {
        BOOT_WARN("usage: netcat HOST PORT [TEXT]\n");
        boot_exit(2);
    }
    Net net;
    u32 dest;
    if (!net_open(&net, true) || !net_target(&net, args->word[1], &dest)) boot_exit(1);
    i64 connection = tcp_connect(&net, dest, (unsigned short)port);
    if (connection < 0) { BOOT_WARN("netcat: connection failed\n"); boot_exit(1); }
    u64 handle = (u64)connection, end = time_ns() + 5 * NET_SECOND;
    if (args->count == 4) {
        const char *text = args->word[3];
        usize len = 0;
        while (len < BOOT_WORD && text[len]) len++;
        while (len && time_ns() < end) {
            i64 n = tcp_send(handle, text, len);
            if (n == TCP_CLOSED) break;
            if (n > 0) { text += (usize)n; len -= (usize)n; }
            tcp_pump();
            if (len) net_idle();
        }
        if (len) { BOOT_WARN("netcat: send did not complete\n"); boot_exit(1); }
    }
    tcp_finish(handle);
    u8 data[256];
    while (time_ns() < end) {
        tcp_pump();
        i64 n = tcp_recv(handle, data, sizeof data);
        if (n > 0) write_all(1, data, (usize)n);
        else if (!n) {
            tcp_pump();
            boot_exit(0);
        } else if (n == TCP_CLOSED) {
            BOOT_WARN("netcat: connection reset\n");
            boot_exit(1);
        } else net_idle();
    }
    BOOT_WARN("netcat: timed out waiting for peer\n");
    boot_exit(1);
}
