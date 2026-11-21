#include "../net_commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 2) { BOOT_WARN("usage: dig NAME\n"); boot_exit(2); }
    Net net;
    if (!net_open(&net, true)) boot_exit(1);
    u32 address;
    if (!net_resolve(&net, args->word[1], &address)) {
        BOOT_WARN("dig: no IPv4 answer from the configured DNS server\n");
        boot_exit(1);
    }
    Out out = {0};
    out_text(&out, args->word[1]);
    out_text(&out, " A ");
    out_ip(&out, address);
    out_char(&out, '\n');
    out_flush(&out, 1);
    boot_exit(0);
}
