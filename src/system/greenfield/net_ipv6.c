#include "net_ipv6.h"

#define MIN_VALID_LIFETIME (2 * 60 * 60 * NET_SECOND)

enum { ICMP6 = 58, RS = 133, RA = 134, NS = 135, NA = 136 };
static const u8 all_nodes[16] = {0xff, 2, [15] = 1};
static const u8 all_routers[16] = {0xff, 2, [15] = 2};
static const u8 unspecified[16];

static bool link_local(const u8 ip[16]) { return ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80; }

bool net_ipv6_parse(const char *s, u8 address[16]) {
    u8 bytes[16] = {0};
    usize n = 0, gap = 16;
    if (*s == ':') {
        if (*++s != ':') return false;
        s++;
        gap = 0;
    }
    while (*s) {
        u32 value = 0, digits = 0;
        while (*s && *s != ':') {
            u8 ch = (u8)*s++ | 32;
            u32 digit = ch >= '0' && ch <= '9' ? (u32)(ch - '0') :
                        ch >= 'a' && ch <= 'f' ? (u32)(ch - 'a') + 10 : 16;
            if (digit >= 16 || ++digits > 4) return false;
            value = (value << 4) | digit;
        }
        if (!digits || n == 16) return false;
        net_put16(bytes + n, value);
        n += 2;
        if (!*s) break;
        if (*++s == ':') {
            if (gap != 16) return false;
            gap = n;
            s++;
        } else if (!*s) return false;
    }
    if (gap == 16 ? n != 16 : n >= 16) return false;
    if (gap != 16) {
        memmove(bytes + gap + (16 - n), bytes + gap, n - gap);
        memset(bytes + gap, 0, 16 - n);
    }
    memcpy(address, bytes, 16);
    return true;
}

void net_ipv6_init(NetIpv6 *net, const u8 mac[6], u64 now) {
    *net = (NetIpv6){.link = {0xfe, 0x80}, .solicit_at = now, .link_ready = now + NET_SECOND};
    memcpy(net->mac, mac, 6);
    memcpy(net->link + 8, mac, 3);
    net->link[8] ^= 2;
    net->link[11] = 0xff;
    net->link[12] = 0xfe;
    memcpy(net->link + 13, mac + 3, 3);
}

bool net_ipv6_local(const NetIpv6 *net, const u8 address[16], u64 now) {
    return (!net->link_duplicate && net->did_link_dad && now >= net->link_ready &&
            !memcmp(address, net->link, 16)) ||
           (!net->global_duplicate && net->did_global_dad && now >= net->global_ready &&
            net->expires > now && !memcmp(address, net->global, 16));
}

bool net_ipv6_unicast(const u8 address[16]) {
    return address[0] != 0xff && memcmp(address, unspecified, 16) != 0;
}

u32 net_ipv6_sum(const u8 *ip, u8 protocol, usize len) {
    return net_sum(protocol + (u32)len, ip + 8, 32);
}

static bool emit(const NetIpv6 *net, const u8 src[16], const u8 dst[16],
                 const u8 *peer, const u8 *message, usize size) {
    u8 frame[NET_ETH_HEADER + NET_IP6 + 32] = {0};
    const u8 multicast[2] = {0x33, 0x33};
    if (peer) memcpy(frame, peer, 6);
    else {
        memcpy(frame, multicast, 2);
        memcpy(frame + 2, dst + 12, 4);
    }
    memcpy(frame + 6, net->mac, 6);
    net_put16(frame + 12, NET_IPV6);
    u8 *ip = frame + NET_ETH_HEADER, *icmp = ip + NET_IP6;
    ip[0] = 0x60;
    net_put16(ip + 4, (u32)size);
    ip[6] = ICMP6;
    ip[7] = 255;
    memcpy(ip + 8, src, 16);
    memcpy(ip + 24, dst, 16);
    memcpy(icmp, message, size);
    net_put16(icmp + 2, net_checksum(net_sum(net_ipv6_sum(ip, ICMP6, size), icmp, size)));
    return net_send(0, frame, NET_ETH_HEADER + NET_IP6 + size);
}

static bool solicit(const NetIpv6 *net, const u8 src[16], const u8 target[16]) {
    u8 group[16] = {0xff, 2, [11] = 1, [12] = 0xff};
    u8 ns[32] = {NS, [24] = 1, [25] = 1};
    memcpy(group + 13, target + 13, 3);
    memcpy(ns + 8, target, 16);
    memcpy(ns + 26, net->mac, 6);
    return emit(net, src, group, 0, ns, src == unspecified ? 24 : sizeof ns);
}

void net_ipv6_tick(NetIpv6 *net, u64 now) {
    if (!net->link_duplicate && !net->did_link_dad && now >= net->solicit_at) {
        if (solicit(net, unspecified, net->link)) {
            net->did_link_dad = true;
            net->link_ready = now + NET_SECOND;
            net->solicit_at = net->link_ready;
        } else net->solicit_at = now + NET_SECOND / 4;
    }
    if (net->expires > now && !net->global_duplicate && !net->did_global_dad &&
        now >= net->global_ready) {
        if (solicit(net, unspecified, net->global)) {
            net->did_global_dad = true;
            net->global_ready = now + NET_SECOND;
        } else net->global_ready = now + NET_SECOND / 4;
    }
    if (net->link_duplicate || !net->did_link_dad || now < net->solicit_at ||
        (net->preferred > now && net->router_until > now)) return;
    if (net->solicitations >= 3) net->solicitations = 0;
    u8 rs[16] = {RS, [8] = 1, [9] = 1};
    memcpy(rs + 10, net->mac, 6);
    if (emit(net, net->link, all_routers, 0, rs, sizeof rs)) net->solicitations++;
    net->solicit_at = now + (net->solicitations == 3 ? 60 : 4) * NET_SECOND;
}

u64 net_ipv6_deadline(const NetIpv6 *net, u64 now) {
    u64 next = net->link_duplicate ? 0 : net->solicit_at;
    if (net->preferred > now && net->router_until > now) next = min_size(net->preferred, net->router_until);
    if (!net->global_duplicate && net->expires > now && (!net->did_global_dad || now < net->global_ready))
        next = next ? min_size(next, net->global_ready) : net->global_ready;
    if (net->expires > now) next = next ? min_size(next, net->expires) : net->expires;
    return next;
}

bool net_ipv6_next_hop(const NetIpv6 *net, const u8 dest[16], u64 now, u8 src[16], u8 hop[16]) {
    if (!net_ipv6_unicast(dest)) return false;
    if (link_local(dest)) {
        if (!net_ipv6_local(net, net->link, now)) return false;
        memcpy(src, net->link, 16);
        memcpy(hop, dest, 16);
        return true;
    }
    if (net->preferred <= now || !net_ipv6_local(net, net->global, now)) return false;
    memcpy(src, net->global, 16);
    if (net->on_link && !memcmp(dest, net->global, 8)) memcpy(hop, dest, 16);
    else {
        if (net->router_until <= now) return false;
        memcpy(hop, net->router, 16);
    }
    return true;
}

void net_ipv6_probe(NetIpv6 *net, const u8 src[16], const u8 hop[16], u64 now) {
    if (!memcmp(hop, net->hop, 16) && (net->neighbor_until > now || net->query_until > now)) return;
    memcpy(net->hop, hop, 16);
    net->neighbor_until = 0;
    net->query_until = now + NET_SECOND;
    (void)solicit(net, src, hop);
}

static bool router_advert(NetIpv6 *net, const u8 *ip, const u8 *icmp, usize len, u64 now) {
    const u8 *src = ip + 8, *dst = ip + 24;
    if (len < 16 || src[0] != 0xfe || (src[1] & 0xc0) != 0x80 ||
        (memcmp(dst, all_nodes, 16) && memcmp(dst, net->link, 16))) return false;
    const u8 *prefix = 0;
    u32 lifetime = 0, preferred = 0;
    bool on_link = false;
    for (usize i = 16; i < len;) {
        if (len - i < 2) return false;
        const u8 *opt = icmp + i;
        usize size = (usize)opt[1] * 8;
        if (!size || size > len - i) return false;
        if (opt[0] == 3 && size == 32 && opt[2] == 64 && (opt[3] & 0x40) &&
            opt[16] != 0xff && (opt[16] != 0xfe || (opt[17] & 0xc0) != 0x80) &&
            net_get32(opt + 8) <= net_get32(opt + 4) &&
            (net->expires <= now || !memcmp(net->global, opt + 16, 8))) {
            prefix = opt + 16;
            lifetime = net_get32(opt + 4);
            preferred = net_get32(opt + 8);
            on_link = (opt[3] & 0x80) != 0;
        }
        i += size;
    }
    u32 router_life = net_get16(icmp + 6);
    if (net->router_until <= now || !memcmp(src, net->router, 16)) {
        memcpy(net->router, src, 16);
        net->router_until = now + (u64)router_life * NET_SECOND;
    }
    if (prefix) {
        u64 valid = (u64)lifetime * NET_SECOND;
        if (net->expires > now && valid < MIN_VALID_LIFETIME && valid < net->expires - now)
            valid = min_size(MIN_VALID_LIFETIME, net->expires - now);
        if (!valid) return true;
        if (net->expires <= now || memcmp(net->global, prefix, 8)) {
            net->global_ready = now;
            net->global_duplicate = net->did_global_dad = false;
        }
        memcpy(net->global, prefix, 8);
        memcpy(net->global + 8, net->link + 8, 8);
        net->expires = now + valid;
        net->preferred = now + min_size(valid, (u64)preferred * NET_SECOND);
        net->on_link = on_link;
    }
    return true;
}

bool net_ipv6_control(NetIpv6 *net, const u8 *frame, usize len, u64 now) {
    if (len < NET_ETH_HEADER + NET_IP6 + 4) return false;
    const u8 *ip = frame + NET_ETH_HEADER, *icmp = ip + NET_IP6;
    usize n = net_get16(ip + 4);
    if (ip[0] >> 4 != 6 || ip[6] != ICMP6 || n < 4 || n > len - NET_ETH_HEADER - NET_IP6 ||
        net_checksum(net_sum(net_ipv6_sum(ip, ICMP6, n), icmp, n))) return false;
    if (ip[7] != 255 || icmp[1]) return false;
    if (icmp[0] == RA) return router_advert(net, ip, icmp, n, now);
    if ((icmp[0] != NS && icmp[0] != NA) || n < 24 || !net_ipv6_unicast(icmp + 8)) return false;
    bool dad = !memcmp(ip + 8, unspecified, 16);
    if (!dad && !net_ipv6_unicast(ip + 8)) return false;
    const u8 *dst = ip + 24, *target = icmp + 8;
    const u8 solicited[13] = {0xff, 2, [11] = 1, [12] = 0xff};
    bool multicast = !memcmp(dst, solicited, sizeof solicited) && !memcmp(dst + 13, target + 13, 3);
    if (icmp[0] == NS && !multicast && (dad || memcmp(dst, target, 16))) return false;
    if (icmp[0] == NA && (dad || (dst[0] == 0xff && (icmp[4] & 0x40)))) return false;
    const u8 *target_mac = 0;
    for (usize i = 24; i < n;) {
        if (n - i < 2) return false;
        usize size = (usize)icmp[i + 1] * 8;
        if (!size || size > n - i || (icmp[i] == 1 && (dad || size != 8))) return false;
        if (icmp[i] == 2) {
            if (size != 8 || target_mac) return false;
            target_mac = icmp + i + 2;
        }
        i += size;
    }
    if (icmp[0] == NA || dad) {
        if (!memcmp(target, net->link, 16) && net->did_link_dad && now < net->link_ready)
            net->link_duplicate = true;
        if (!memcmp(target, net->global, 16) && net->did_global_dad && now < net->global_ready)
            net->global_duplicate = true;
    }
    if (icmp[0] == NA) {
        if ((icmp[4] & 0x40) && target_mac && !(target_mac[0] & 1) &&
            !memcmp(target_mac, frame + 6, 6) && net_ipv6_local(net, dst, now) &&
            net->query_until > now && !memcmp(target, net->hop, 16)) {
            memcpy(net->neighbor, target_mac, 6);
            net->neighbor_until = now + 30 * NET_SECOND;
        }
        return true;
    }
    if (!net_ipv6_local(net, target, now)) return false;
    u8 na[32] = {NA, [4] = dad ? 0x20 : 0x60, [24] = 2, [25] = 1};
    memcpy(na + 8, target, 16);
    memcpy(na + 26, net->mac, 6);
    (void)emit(net, target, dad ? all_nodes : ip + 8, dad ? 0 : frame + 6, na, sizeof na);
    return true;
}
