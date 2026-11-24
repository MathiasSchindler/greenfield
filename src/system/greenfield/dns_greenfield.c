#include "net_greenfield.h"
#include "tcp_greenfield.h"

enum { DNS_HEADER = 12, DNS_LIMIT = 512, DNS_TCP_LIMIT = 4096, DNS_NAME = 254 };

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c; }

static usize encode(const char *name, u8 *out, char *canonical) {
    usize total = 0, at = 0, used = 1, label = 0;
    for (; *name; name++) {
        char ch = lower(*name);
        if (ch == '.') {
            if (!label) return 0;
            if (!name[1]) break;
            out[at] = (u8)label;
            label = 0;
            if (used >= 254 || total >= DNS_NAME - 1) return 0;
            at = used++;
        } else {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') ||
                ++label > 63 || used >= 254 || total >= DNS_NAME - 1) return 0;
            out[used++] = (u8)ch;
        }
        canonical[total++] = ch;
    }
    out[at] = (u8)label;
    if (!total) return 0;
    canonical[total] = 0;
    out[used++] = 0;
    net_put16(out + used, 1);
    net_put16(out + used + 2, 1);
    return used + 4;
}

static bool name_read(const u8 *p, usize size, usize *cursor, char *out) {
    usize at = *cursor, used = 0;
    bool jumped = false;
    for (usize parts = 0; parts < 128 && at < size; parts++) {
        u32 n = p[at++];
        if ((n & 192u) == 192u) {
            if (at == size) return false;
            usize reference = ((usize)(n & 63u) << 8) | p[at++];
            if (reference < DNS_HEADER || reference >= at - 2) return false;
            if (!jumped) *cursor = at;
            jumped = true;
            at = reference;
            continue;
        }
        if (n > 63 || n > size - at || (n && used + n + 1 >= DNS_NAME)) return false;
        if (!n) {
            if (!jumped) *cursor = at;
            if (used) used--;
            out[used] = 0;
            return true;
        }
        for (usize i = 0; i < n; i++) {
            char ch = lower((char)p[at++]);
            if (ch <= ' ' || ch == '.' || ch > '~') return false;
            out[used++] = ch;
        }
        out[used++] = '.';
    }
    return false;
}

static usize match_question(const u8 *p, usize size, u32 id, const char *question) {
    if (size < DNS_HEADER || net_get16(p) != id ||
        (net_get16(p + 2) & 0xf80fu) != 0x8000u || net_get16(p + 4) != 1) return 0;
    char name[DNS_NAME];
    usize at = DNS_HEADER;
    if (!name_read(p, size, &at, name) || !text_equal(name, question) || size - at < 4 ||
        net_get16(p + at) != 1 || net_get16(p + at + 2) != 1) return 0;
    return at + 4;
}

static bool answer(const u8 *p, usize size, usize first, const char *question, u32 *address) {
    char name[DNS_NAME], want[DNS_NAME];
    for (usize i = 0;; i++) {
        want[i] = question[i];
        if (!want[i]) break;
    }
    for (u32 alias = 0; alias < 8; alias++) {
        usize at = first;
        bool followed = false;
        for (u32 i = 0; i < net_get16(p + 6); i++) {
            if (!name_read(p, size, &at, name) || size - at < 10) return false;
            u32 type = net_get16(p + at), class = net_get16(p + at + 2);
            usize n = net_get16(p + at + 8);
            at += 10;
            if (n > size - at) return false;
            if (class == 1 && text_equal(name, want)) {
                if (type == 1 && n == 4) {
                    *address = net_get32(p + at);
                    return true;
                }
                if (type == 5) {
                    usize end = at + n;
                    if (!name_read(p, size, &at, want) || at != end) return false;
                    followed = true;
                    break;
                }
            }
            at += n;
        }
        if (!followed) return false;
    }
    return false;
}

static bool tcp_read_exact(u64 fd, u8 *buf, usize size, u64 end) {
    while (size && time_ns() < end) {
        tcp_pump();
        i64 n = tcp_recv(fd, buf, size);
        if (n == TCP_AGAIN) tcp_wait(end);
        else if (n <= 0) return false;
        else { buf += (usize)n; size -= (usize)n; }
    }
    return !size;
}

static bool resolve_tcp(Net *net, u8 *wire, usize query_size, u32 id,
                        const char *question, u32 *address) {
    u64 end = time_ns() + 3 * NET_SECOND;
    i64 fd = tcp_connect_until(net, net->config.dns, 53, end);
    if (fd < 0) return false;
    net_put16(wire, (u32)query_size);
    u8 reply[DNS_TCP_LIMIT];
    bool ok = false;
    if (tcp_send((u64)fd, wire, query_size + 2) == (i64)query_size + 2 &&
        tcp_read_exact((u64)fd, reply, 2, end)) {
        usize len = net_get16(reply);
        if (len >= DNS_HEADER && len <= sizeof reply && tcp_read_exact((u64)fd, reply, len, end)) {
            usize start = match_question(reply, len, id, question);
            ok = start && !(reply[2] & 2) && answer(reply, len, start, question, address);
        }
    }
    tcp_close((u64)fd);
    tcp_pump();
    return ok;
}

bool net_resolve(Net *net, const char *name, u32 *address) {
    u8 wire[DNS_LIMIT + 2] = {0}, *query = wire + 2;
    char canonical[DNS_NAME];
    usize size = encode(name, query + DNS_HEADER, canonical);
    if (!size || !net->config.dns || !net_route(net, net->config.dns)) return false;
    u64 now = time_ns();
    u32 id = (u32)now & 65535, port = 49152 + ((u32)(now >> 16) & 16383);
    net_put16(query, id);
    net_put16(query + 2, 0x0100);
    net_put16(query + 4, 1);
    NetPacket packet;
    for (u32 i = 0; i < 2; i++) {
        (void)net_udp_send(net, net->config.address, net->config.dns, port, 53, query, size + DNS_HEADER);
        u64 deadline = time_ns() + NET_SECOND;
        do {
            if (net_poll(net, &packet)) {
                if (packet.from != net->config.dns || packet.to != net->config.address) continue;
                usize len;
                const u8 *p = net_udp_data(&packet, 53, port, &len);
                usize first = p && len <= DNS_LIMIT ? match_question(p, len, id, canonical) : 0;
                if (!first) continue;
                if (p[2] & 2) return resolve_tcp(net, wire, size + DNS_HEADER, id, canonical, address);
                if (answer(p, len, first, canonical, address)) return true;
            } else net_wait(deadline);
        } while (time_ns() < deadline);
    }
    return false;
}
