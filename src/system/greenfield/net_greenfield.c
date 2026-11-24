#include "net_greenfield.h"

u32 net_sum(u32 sum, const u8 *p, usize len) {
    for (; len >= 2; len -= 2, p += 2) sum += net_get16(p);
    if (len) sum += (u32)p[0] << 8;
    return sum;
}

u32 net_checksum(u32 sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return sum ^ 0xffffu;
}

bool net_ipv4(const char *text, u32 *address) {
    u32 value = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 part = 0, count = 0;
        while (*text >= '0' && *text <= '9') {
            if (++count > 3) return false;
            part = part * 10 + (u32)(*text++ - '0');
        }
        if (!count || part > 255 || *text != (i < 3 ? '.' : '\0')) return false;
        value = (value << 8) | part;
        if (i < 3) text++;
    }
    *address = value;
    return true;
}

bool net_bind(u32 protocol, u32 id, bool listener) {
    i64 result = boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(protocol, id), listener ? 2 : 1);
    if (!result) return true;
    if (result == BOOT_NO_MEMORY) BOOT_WARN("network: no memory for receive endpoint\n");
    else if (result == BOOT_NET_LINK_CHANGED) BOOT_WARN("network: link changed\n");
    else BOOT_WARN("network: cannot reserve receive endpoint\n");
    return false;
}

void net_unbind(u32 protocol, u32 id) {
    (void)boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(protocol, id), 0);
}

bool net_open(Net *net, bool need_lease) {
    memset(net, 0, sizeof *net);
    i64 opened = boot_call(BOOT_NET_OPEN, (usize)net->mac, sizeof net->mac);
    if (opened == BOOT_NET_LINK_CHANGED) {
        BOOT_WARN("network: link is down\n");
        return false;
    }
    if (opened) {
        BOOT_WARN("network: no usable Ethernet NIC\n");
        return false;
    }
    if (boot_call(BOOT_NET_CONFIG, (usize)&net->config, sizeof net->config))
        die("cannot read guest network configuration");
    if (need_lease && (net->config.kind == BOOT_NET_DEFAULT || !net->config.address ||
                       time_ns() >= net->config.expires)) {
        BOOT_WARN("network: no active lease; run dhcp\n");
        return false;
    }
    return true;
}

void net_idle(void) {
    net_wait(0);
}

void net_wait(u64 deadline) {
    u64 now = deadline ? time_ns() : 0;
    if (deadline && now >= deadline) return;
    i64 result = boot_call(BOOT_NET_IDLE, deadline ? deadline - now : 0, 0);
    if (result == BOOT_NET_LINK_CHANGED) die("network: link changed; recheck IPv4 configuration");
    if (result) die("guest network wait failed");
}

static bool unicast(u32 address) {
    return address >= 0x01000000u && address < 0xe0000000u && address >> 24 != 127;
}

bool net_config_valid(const BootNetConfig *config) {
    u32 host = ~config->mask;
    if (!unicast(config->address) || !config->mask || (host & (host + 1))) return false;
    if (host > 1 && (!(config->address & host) || (config->address & host) == host)) return false;
    if (config->gateway && (!unicast(config->gateway) || config->gateway == config->address ||
                            ((config->gateway ^ config->address) & config->mask) ||
                            (host > 1 && (!(config->gateway & host) || (config->gateway & host) == host))))
        return false;
    return !config->dns || unicast(config->dns);
}

bool net_send(Net *net, const u8 *packet, usize len) {
    (void)net;
    i64 n = boot_call(BOOT_NET_WRITE, (usize)packet, len);
    if (n == (i64)len) return true;
    if (n == BOOT_NO_SPACE) return false;
    if (n == BOOT_NET_LINK_CHANGED) die("network: link changed; recheck IPv4 configuration");
    die("guest Ethernet transmit failed");
}

static bool valid_arp(const u8 *p, usize len) {
    return len >= 42 && net_get16(p + 12) == 0x0806 && net_get16(p + 14) == 1 &&
           net_get16(p + 16) == 0x0800 && p[18] == 6 && p[19] == 4 &&
           !memcmp(p + 6, p + 22, 6);
}

bool net_answer_arp(u8 *p, usize len, const u8 *mac, u32 address) {
    if (!address || !valid_arp(p, len) || net_get16(p + 20) != 1 || net_get32(p + 38) != address)
        return false;
    memcpy(p, p + 6, 6);
    memcpy(p + 6, mac, 6);
    p[21] = 2;
    memcpy(p + 32, p + 22, 10);
    memcpy(p + 22, mac, 6);
    net_put32(p + 28, address);
    return net_send(0, p, 42);
}

static void arp(Net *net, u8 *p, usize len) {
    if (!valid_arp(p, len) || !net->config.address || net_get32(p + 38) != net->config.address) return;
    u32 op = net_get16(p + 20);
    if (net_get32(p + 28) == net->neighbor &&
        (op == 1 || (op == 2 && !memcmp(p + 32, net->mac, 6))))
        memcpy(net->neighbor_mac, p + 22, 6);
    if (op == 1) (void)net_answer_arp(p, len, net->mac, net->config.address);
}

static void arp_request(u8 *p, const u8 *mac, u32 from, u32 to) {
    memset(p, 0, 42);
    memset(p, 255, 6);
    memcpy(p + 6, mac, 6);
    net_put16(p + 12, 0x0806);
    net_put16(p + 14, 1);
    net_put16(p + 16, 0x0800);
    p[18] = 6;
    p[19] = 4;
    p[21] = 1;
    memcpy(p + 22, mac, 6);
    net_put32(p + 28, from);
    net_put32(p + 38, to);
}

static bool probe_address(Net *net, u32 address) {
    u8 request[42], frame[NET_MAX];
    arp_request(request, net->mac, 0, address);
    for (u32 i = 0; i < 3; i++) {
        u64 end = time_ns() + NET_SECOND / 5;
        if (!net_send(net, request, sizeof request)) return false;
        do {
            i64 n = boot_call(BOOT_NET_READ, (usize)frame, sizeof frame);
            if (n == BOOT_NET_LINK_CHANGED) die("network: link changed during address probe");
            if (n < 0) die("guest Ethernet receive failed during address probe");
            if (!n) { net_wait(end); continue; }
            if (!valid_arp(frame, (usize)n) || !memcmp(frame + 6, net->mac, 6)) continue;
            u32 op = net_get16(frame + 20), source = net_get32(frame + 28);
            if ((op == 1 || op == 2) && (source == address ||
                (!source && op == 1 && net_get32(frame + 38) == address))) return false;
        } while (time_ns() < end);
    }
    return true;
}

bool net_probe_address(Net *net, u32 address) {
    if (!net_bind(BOOT_NET_ARP, 0, false)) return false;
    bool clear = probe_address(net, address);
    net_unbind(BOOT_NET_ARP, 0);
    return clear;
}

void net_answer_echo(u8 *frame, usize header, usize len, const u8 *mac) {
    u8 *ip = frame + NET_ETH_HEADER, *icmp = frame + header;
    if (header != NET_ETH_HEADER + NET_IP_HEADER || len < 8 || icmp[0] != 8 || icmp[1] ||
        memcmp(frame, mac, 6) || !unicast(net_get32(ip + 12)) ||
        net_checksum(net_sum(0, icmp, len))) return;
    static u64 next;
    u64 now = time_ns();
    if (now < next) return;
    next = now + NET_SECOND / 4;
    u32 source = net_get32(ip + 12);
    net_put32(ip + 12, net_get32(ip + 16));
    net_put32(ip + 16, source);
    ip[8] = 64;
    net_put16(ip + 4, 0);
    net_put16(ip + 6, 0x4000);
    net_put16(ip + 10, 0);
    net_put16(ip + 10, net_checksum(net_sum(0, ip, NET_IP_HEADER)));
    icmp[0] = 0;
    net_put16(icmp + 2, 0);
    net_put16(icmp + 2, net_checksum(net_sum(0, icmp, len)));
    memcpy(frame, frame + 6, 6);
    memcpy(frame + 6, mac, 6);
    (void)net_send(0, frame, header + len);
}

bool net_poll(Net *net, NetPacket *packet) {
    for (u32 i = 0; i < 16; i++) {
        u8 *p = packet->frame;
        i64 n = boot_call(BOOT_NET_READ, (usize)p, sizeof packet->frame);
        if (n == BOOT_NET_LINK_CHANGED) die("network: link changed; recheck IPv4 configuration");
        if (n < 0) die("guest Ethernet receive failed");
        if (!n) return false;
        u32 type = net_get16(p + 12);
        if (type == 0x0806) { arp(net, p, (usize)n); continue; }
        if (type != 0x0800 || n < NET_ETH_HEADER + NET_IP_HEADER) continue;
        const u8 *ip = p + NET_ETH_HEADER;
        usize header = (usize)(ip[0] & 15u) * 4, len = net_get16(ip + 2);
        if ((ip[0] >> 4) != 4 || header < NET_IP_HEADER || len < header ||
            len > (usize)n - NET_ETH_HEADER || (net_get16(ip + 6) & 0x3fffu) ||
            net_checksum(net_sum(0, ip, header))) continue;
        packet->header = NET_ETH_HEADER + header;
        packet->len = len - header;
        packet->from = net_get32(ip + 12);
        packet->to = net_get32(ip + 16);
        packet->protocol = ip[9];
        if (packet->protocol == 1 && packet->to == net->config.address && packet->len >= 8 &&
            p[packet->header] == 8) {
            net_answer_echo(p, packet->header, packet->len, net->mac);
            continue;
        }
        return true;
    }
    return false;
}

bool net_route(Net *net, u32 dest) {
    u32 hop = ((net->config.address ^ dest) & net->config.mask) ? net->config.gateway : dest;
    static const u8 none[6] = {0};
    if (!hop) return false;
    if (hop == net->neighbor && memcmp(net->neighbor_mac, none, 6)) return true;
    if (!net_bind(BOOT_NET_ARP, 0, false)) return false;
    net->neighbor = hop;
    memset(net->neighbor_mac, 0, sizeof net->neighbor_mac);
    u8 p[42];
    arp_request(p, net->mac, net->config.address, hop);
    NetPacket packet;
    for (u32 i = 0; i < 2; i++) {
        u64 end = time_ns() + NET_SECOND / 4;
        (void)net_send(net, p, sizeof p);
        do {
            (void)net_poll(net, &packet);
            if (memcmp(net->neighbor_mac, none, 6)) {
                net_unbind(BOOT_NET_ARP, 0);
                return true;
            }
            net_wait(end);
        } while (time_ns() < end);
    }
    net_unbind(BOOT_NET_ARP, 0);
    return false;
}

static void ip_header(Net *net, u8 *frame, u32 from, u32 to, u8 protocol, u8 ttl, usize len) {
    u8 *ip = frame + NET_ETH_HEADER;
    if (to == 0xffffffffu) memset(frame, 255, 6);
    else memcpy(frame, net->neighbor_mac, 6);
    memcpy(frame + 6, net->mac, 6);
    net_put16(frame + 12, 0x0800);
    memset(ip, 0, NET_IP_HEADER);
    ip[0] = 0x45;
    net_put16(ip + 2, (u32)(len + NET_IP_HEADER));
    net_put16(ip + 6, 0x4000);
    ip[8] = ttl;
    ip[9] = protocol;
    net_put32(ip + 12, from);
    net_put32(ip + 16, to);
    net_put16(ip + 10, net_checksum(net_sum(0, ip, NET_IP_HEADER)));
}

bool net_ip_send(Net *net, u32 from, u32 to, u8 protocol, u8 ttl, const u8 *data, usize len) {
    u8 frame[NET_MAX];
    if (len > sizeof frame - NET_ETH_HEADER - NET_IP_HEADER) return false;
    ip_header(net, frame, from, to, protocol, ttl, len);
    memcpy(frame + NET_ETH_HEADER + NET_IP_HEADER, data, len);
    return net_send(net, frame, NET_ETH_HEADER + NET_IP_HEADER + len);
}

static u32 udp_sum(u32 from, u32 to, const u8 *p, usize len) {
    u32 sum = (from >> 16) + (from & 65535) + (to >> 16) + (to & 65535) + 17 + (u32)len;
    return net_checksum(net_sum(sum, p, len));
}

bool net_udp_send(Net *net, u32 from, u32 to, u32 sport, u32 dport, const u8 *data, usize len) {
    u8 frame[NET_MAX], *udp = frame + NET_ETH_HEADER + NET_IP_HEADER;
    if (!sport || sport > 65535 || !dport || dport > 65535 ||
        len > sizeof frame - NET_ETH_HEADER - NET_IP_HEADER - 8) return false;
    if (!net_bind(BOOT_NET_UDP, sport, false)) return false;
    ip_header(net, frame, from, to, 17, 64, len + 8);
    net_put16(udp, sport);
    net_put16(udp + 2, dport);
    net_put16(udp + 4, (u32)len + 8);
    net_put16(udp + 6, 0);
    memcpy(udp + 8, data, len);
    u32 sum = udp_sum(from, to, udp, len + 8);
    net_put16(udp + 6, sum ? sum : 65535);
    return net_send(net, frame, NET_ETH_HEADER + NET_IP_HEADER + 8 + len);
}

const u8 *net_udp_data(const NetPacket *packet, u32 sport, u32 dport, usize *len) {
    if (packet->protocol != 17 || packet->len < 8) return 0;
    const u8 *p = packet->frame + packet->header;
    usize size = net_get16(p + 4);
    if (net_get16(p) != sport || net_get16(p + 2) != dport || size < 8 || size != packet->len ||
        (net_get16(p + 6) && udp_sum(packet->from, packet->to, p, size))) return 0;
    *len = size - 8;
    return p + 8;
}

static bool quoted_echo(const u8 *p, usize len, u32 from, u32 dest, u32 id, u32 seq) {
    if (len < NET_IP_HEADER + 8 || p[0] != 0x45 || p[9] != 1 ||
        net_get32(p + 12) != from || net_get32(p + 16) != dest) return false;
    const u8 *echo = p + NET_IP_HEADER;
    return echo[0] == 8 && net_get16(echo + 4) == id && net_get16(echo + 6) == seq;
}

int net_echo_payload(Net *net, u32 dest, u8 ttl, u32 id, u32 seq, u32 *peer, u64 *elapsed, usize payload) {
    u8 request[8 + 1472] = {8};
    if (payload < 8 || payload > sizeof request - 8) die("invalid ICMP echo payload size");
    usize size = 8 + payload;
    if (!net_bind(BOOT_NET_ICMP, id, false)) return 0;
    net_put16(request + 4, id);
    net_put16(request + 6, seq);
    u64 start = time_ns(), end = start + NET_SECOND;
    net_put32(request + 8, (u32)(start >> 32));
    net_put32(request + 12, (u32)start);
    net_put16(request + 2, net_checksum(net_sum(0, request, size)));
    do {
        if (net_ip_send(net, net->config.address, dest, 1, ttl, request, size)) break;
        net_wait(end);
    } while (time_ns() < end);
    NetPacket packet;
    do {
        if (!net_poll(net, &packet)) { net_wait(end); continue; }
        if (packet.protocol != 1 || packet.to != net->config.address || packet.len < 8) continue;
        const u8 *p = packet.frame + packet.header;
        if (net_checksum(net_sum(0, p, packet.len))) continue;
        int result = 0;
        if (p[0] == 0 && !p[1] && packet.from == dest && packet.len == size &&
            !memcmp(p + 4, request + 4, size - 4))
            result = 1;
        if ((p[0] == 3 || (p[0] == 11 && !p[1])) &&
            quoted_echo(p + 8, packet.len - 8, net->config.address, dest, id, seq))
            result = p[0] == 11 ? 2 : 3;
        if (result) {
            *peer = packet.from;
            *elapsed = time_ns() - start;
            return result;
        }
    } while (time_ns() < end);
    return 0;
}

int net_echo(Net *net, u32 dest, u8 ttl, u32 id, u32 seq, u32 *peer, u64 *elapsed) {
    return net_echo_payload(net, dest, ttl, id, seq, peer, elapsed, 8);
}
