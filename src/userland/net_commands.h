#ifndef GREENFIELD_NET_COMMANDS_H
#define GREENFIELD_NET_COMMANDS_H

#include "net_greenfield.h"

static inline void out_ip(Out *out, u32 address) {
    for (u32 shift = 32; shift;) {
        shift -= 8;
        out_u64(out, (address >> shift) & 255);
        if (shift) out_char(out, '.');
    }
}

static inline void net_error(const char *message) {
    Out out = {0};
    out_text(&out, message);
    out_char(&out, '\n');
    out_flush(&out, 2);
}

static inline bool net_number(const char *text, u32 max, u32 *out) {
    u32 value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return false;
        u32 digit = (u32)(*text - '0');
        if (digit > max || value > (max - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (!value) return false;
    *out = value;
    return true;
}

static inline bool net_target(Net *net, const char *name, u32 *addr) {
    if ((net_ipv4(name, addr) || net_resolve(net, name, addr)) &&
        *addr && *addr < 0xe0000000u && *addr != net->config.address &&
        (net->config.mask >= 0xfffffffeu || ((*addr ^ net->config.address) & net->config.mask) ||
         (*addr | net->config.mask) != 0xffffffffu))
        return true;
    net_error("cannot resolve a unicast IPv4 destination");
    return false;
}

#endif
