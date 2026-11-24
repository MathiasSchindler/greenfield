#include "../net_commands.h"

enum { DHCP_HEADER = 240, DISCOVER = 1, OFFER = 2, REQUEST = 3, DECLINE = 4, ACK = 5, NAK = 6 };

typedef struct Reply {
    BootNetConfig config;
    u32 server, seconds, t1, t2, kind;
} Reply;

static bool send_request(Net *net, u32 xid, u8 kind, const Reply *offer, u32 client, u32 dest) {
    u8 p[300] = {0};
    p[0] = 1;
    p[1] = 1;
    p[2] = 6;
    net_put32(p + 4, xid);
    if (!client) net_put16(p + 10, 0x8000);
    net_put32(p + 12, client);
    memcpy(p + 28, net->mac, 6);
    net_put32(p + 236, 0x63825363);
    usize n = DHCP_HEADER;
    p[n++] = 53; p[n++] = 1; p[n++] = kind;
    p[n++] = 55; p[n++] = 6;
    p[n++] = 1; p[n++] = 3; p[n++] = 6; p[n++] = 51;
    p[n++] = 58; p[n++] = 59;
    if (offer) {
        p[n++] = 50; p[n++] = 4;
        net_put32(p + n, offer->config.address); n += 4;
        p[n++] = 54; p[n++] = 4;
        net_put32(p + n, offer->server); n += 4;
    }
    p[n] = 255;
    return net_udp_send(net, client, dest, 68, 67, p, sizeof p);
}

static bool decode(Net *net, u32 xid, const u8 *p, usize size, Reply *out) {
    if (size < DHCP_HEADER || p[0] != 2 || p[1] != 1 || p[2] != 6 ||
        net_get32(p + 4) != xid || memcmp(p + 28, net->mac, 6) ||
        net_get32(p + 236) != 0x63825363) return false;
    *out = (Reply){0};
    out->config.address = net_get32(p + 16);
    for (usize i = DHCP_HEADER; i < size;) {
        u32 kind = p[i++];
        if (!kind) continue;
        if (kind == 255) return out->kind && out->server;
        if (i == size) return false;
        usize len = p[i++];
        if (len > size - i) return false;
        switch (kind) {
        case 53: if (len == 1) out->kind = p[i]; break;
        case 54: if (len == 4) out->server = net_get32(p + i); break;
        case 1: if (len == 4) out->config.mask = net_get32(p + i); break;
        case 3: if (len >= 4 && len % 4 == 0) out->config.gateway = net_get32(p + i); break;
        case 6: if (len >= 4 && len % 4 == 0) out->config.dns = net_get32(p + i); break;
        case 51: if (len == 4) out->seconds = net_get32(p + i); break;
        case 58: if (len == 4) out->t1 = net_get32(p + i); break;
        case 59: if (len == 4) out->t2 = net_get32(p + i); break;
        }
        i += len;
    }
    return false;
}

static bool exchange(Net *net, u32 xid, u8 kind, const Reply *offer, Reply *reply,
                     u32 client, u32 dest, u32 server) {
    NetPacket packet;
    for (u32 attempt = 0; attempt < 3; attempt++) {
        u64 end = time_ns() + NET_SECOND;
        if (client && end > net->config.expires) end = net->config.expires;
        do {
            if (time_ns() >= end) return false;
            if (send_request(net, xid, kind, offer, client, dest)) break;
            net_wait(end);
        } while (time_ns() < end);
        do {
            if (net_poll(net, &packet)) {
                usize len;
                const u8 *p = net_udp_data(&packet, 67, 68, &len);
                if (!p || !decode(net, xid, p, len, reply)) continue;
                if (kind == DISCOVER && reply->kind == OFFER && reply->config.address) return true;
                if (kind == REQUEST && (!server || reply->server == server)) {
                    if (reply->kind == NAK) return false;
                    if (reply->kind == ACK &&
                        (reply->config.address == (offer ? offer->config.address : client) ||
                         (client && !reply->config.address))) return true;
                }
            } else net_wait(end);
        } while (time_ns() < end);
    }
    return false;
}

static void show(const BootNetConfig *config) {
    Out out = {0};
    out_text(&out, "address "); out_ip(&out, config->address);
    out_text(&out, " mask "); out_ip(&out, config->mask);
    out_text(&out, " gateway "); out_ip(&out, config->gateway);
    out_text(&out, " dns "); out_ip(&out, config->dns);
    out_char(&out, '\n');
    out_flush(&out, 1);
}

static void install(const BootNetConfig *config) {
    if (boot_call(BOOT_NET_SET_CONFIG, (usize)config, sizeof *config))
        die("cannot install guest network configuration");
}

static void set_deadlines(Reply *lease) {
    u64 now = time_ns(), interval = (u64)lease->seconds * NET_SECOND;
    u64 t1 = (u64)lease->t1 * NET_SECOND, t2 = (u64)lease->t2 * NET_SECOND;
    if (!t2 || t2 >= interval) t2 = interval - interval / 8;
    if (!t1 || t1 >= t2) t1 = min_size(interval / 2, t2 / 2);
    interval = min_size(interval, (u64)-1 - now);
    lease->config.expires = now + interval;
    lease->config.renew_at = now + min_size(t1, interval);
    lease->config.rebind_at = now + min_size(t2, interval);
    lease->config.kind = BOOT_NET_DHCP;
    lease->config.server = lease->server;
}

BOOT_MAIN void _start(const BootArgs *args) {
    bool inspect = args->count == 2 && text_equal(args->word[1], "show");
    bool renew = args->count == 2 && text_equal(args->word[1], "renew");
    bool manual = args->count == 6 && text_equal(args->word[1], "static");
    if (args->count != 1 && !inspect && !renew && !manual) {
        BOOT_WARN("usage: dhcp [show|renew|static ADDRESS MASK GATEWAY DNS]\n"); boot_exit(2);
    }
    Net net;
    if (!net_open(&net, inspect || renew)) boot_exit(1);
    if (manual) {
        BootNetConfig c = {.kind = BOOT_NET_STATIC, .expires = (u64)-1};
        if (!net_ipv4(args->word[2], &c.address) || !net_ipv4(args->word[3], &c.mask) ||
            !net_ipv4(args->word[4], &c.gateway) || !net_ipv4(args->word[5], &c.dns) ||
            !net_config_valid(&c)) {
            BOOT_WARN("network: invalid static IPv4 configuration\n"); boot_exit(2);
        }
        if (!net_probe_address(&net, c.address)) {
            BOOT_WARN("network: possible IPv4 address conflict; configuration unchanged\n"); boot_exit(1);
        }
        install(&c);
        net.config = c;
    } else if (!inspect) {
        u32 xid = (u32)time_ns();
        for (usize i = 0; i < sizeof net.mac; i++) xid = (xid * 16777619u) ^ net.mac[i];
        Reply offer = {0}, lease = {0};
        bool ok;
        if (renew) {
            if (net.config.kind != BOOT_NET_DHCP) {
                BOOT_WARN("dhcp: static IPv4 has no lease to renew\n"); boot_exit(1);
            }
            u32 server = time_ns() < net.config.rebind_at ? net.config.server : 0;
            u32 dest = server ? server : 0xffffffffu;
            ok = (!server || net_route(&net, dest)) &&
                exchange(&net, xid, REQUEST, 0, &lease, net.config.address, dest, server);
            if (!ok && lease.kind == NAK) {
                BootNetConfig unset = {.kind = BOOT_NET_DHCP};
                install(&unset);
            }
            if (!lease.config.address) lease.config.address = net.config.address;
            if (!lease.config.mask) lease.config.mask = net.config.mask;
            if (!lease.config.gateway) lease.config.gateway = net.config.gateway;
            if (!lease.config.dns) lease.config.dns = net.config.dns;
        } else {
            if (!exchange(&net, xid, DISCOVER, 0, &offer, 0, 0xffffffffu, 0)) {
                BOOT_WARN("dhcp: no offer received\n");
                boot_exit(1);
            }
            ok = exchange(&net, xid, REQUEST, &offer, &lease, 0, 0xffffffffu, offer.server);
        }
        if (!ok) {
            BOOT_WARN("dhcp: no lease acknowledged\n");
            boot_exit(1);
        }
        if (!lease.seconds || !net_config_valid(&lease.config)) {
            BOOT_WARN("dhcp: server sent an invalid lease\n");
            boot_exit(1);
        }
        if (!renew && !net_probe_address(&net, lease.config.address)) {
            (void)send_request(&net, xid, DECLINE, &lease, 0, 0xffffffffu);
            BOOT_WARN("dhcp: possible IPv4 address conflict; lease not installed\n");
            boot_exit(1);
        }
        set_deadlines(&lease);
        install(&lease.config);
        net.config = lease.config;
    }
    show(&net.config);
    boot_exit(0);
}
