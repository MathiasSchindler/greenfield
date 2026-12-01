#include "kernel_boot.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static i64 fixture_call(usize op, usize arg, usize len);
#define boot_call fixture_call
#include "../../../system/greenfield/tcp_greenfield.c"

static TcpLoop *const loop = &default_loop;
#undef boot_call

static u64 ticks = NET_SECOND;
static const u8 peer_ip[4] = {192, 0, 2, 1};
static const u8 peer_ip6[16] = {0xfe, 0x80, [15] = 1};
static const u8 host_ip[4] = {192, 0, 2, 2};
static const u8 host_mac[6] = {2, 0, 0, 0, 0, 2};
static _Alignas(CACHE_LINE) u8 arena[TCP_POOL_OFFSET + TCP_POOL_SIZE];
static bool fixture_v6;
static u64 fixture_expires = (u64)-1;

#ifndef GREENFIELD_TCP_FUZZ
enum { WAN_BYTES = 2 * MiB, WAN_EVENTS = 256, WAN_LINK_BPS = 1000000 };
typedef struct WanEvent { u64 time; u32 left, right, cumulative; bool ack; } WanEvent;
static WanEvent events[WAN_EVENTS];
static u8 wan_received[WAN_BYTES];
static u8 wan_loan[VM_GRANULE];
static u32 wan_isn, wan_next, wan_segments, wan_dropped;
static u32 wan_link_bps, wan_bytes;
static u64 wan_link_at;
static bool wan, wan_loss;

static void wan_schedule(u64 at, u32 left, u32 right, bool ack);

static void wan_batch(const BootNetFrame *frames, usize len) {
    for (usize i = 0; i < len; i++) {
        const u8 *frame = frames[i].bytes, *tcp = frame + ETHER + IP;
        if (get16(frame + 12) != 0x0800 || !(tcp[13] & PSH)) continue;
        u32 left = get32(tcp + 4) - wan_isn;
        u32 header = ETHER + IP + (tcp[12] >> 4) * 4u;
        assert(frames[i].len > header && left + frames[i].len - header <= wan_bytes);
        u32 split = frames[i].len - frames[i].tail_len;
        assert(split >= header);
        for (u32 j = header; j < frames[i].len; j++) {
            u8 byte = j < split ? frame[j] : frames[i].tail[j - split];
            assert(byte == (u8)((left + j - header) * 31));
        }
        /* Lost frames still consume time on the data link. */
        wan_link_at = max_size(ticks, wan_link_at) +
                      (frames[i].len + 24) * 8 * NET_SECOND / wan_link_bps;
        wan_segments++;
        if (wan_loss && wan_segments % 100 == 91) { wan_dropped++; continue; }
        wan_schedule(wan_link_at, left, left + frames[i].len - header, false);
    }
}
#endif

static i64 fixture_call(usize op, usize arg, usize len) {
#ifndef GREENFIELD_TCP_FUZZ
    if (wan && op == BOOT_NET_BATCH && !(len & 0x100u)) wan_batch((const BootNetFrame *)arg, len);
#endif
    if (op == BOOT_NET_CONFIG) {
        assert(len == sizeof(BootNetConfig));
        *(BootNetConfig *)arg = (BootNetConfig){.address = get32(host_ip), .expires = fixture_expires};
        return 0;
    }
    (void)arg;
    return op == BOOT_NET_BATCH && (len & 0x100u) ? 0 : (i64)len;
}

void *vm_reserve(usize len) { assert(len <= sizeof arena); return arena; }
bool vm_commit(void *p, usize len) { (void)p; (void)len; return true; }
void vm_release(void *p, usize len) { (void)p; (void)len; abort(); }
u64 time_ns(void) { return ticks; }
void warn(const char *msg) { (void)msg; }
_Noreturn void die(const char *msg) { fputs(msg, stderr); abort(); }
int platform_random_bytes(u8 *out, usize len) {
    static u8 b;
    for (usize i = 0; i < len; i++) out[i] = b++;
    return 0;
}
bool net_bind(u32 protocol, u32 id, bool accepts) { (void)protocol; (void)id; (void)accepts; return true; }
void net_unbind(u32 protocol, u32 id) { (void)protocol; (void)id; }
bool net_open(Net *net, bool lease) {
    (void)lease;
    *net = (Net){.config = {.address = get32(host_ip), .expires = fixture_expires}};
    memcpy(net->mac, host_mac, sizeof host_mac);
    return true;
}
bool net_route(Net *net, u32 address) { (void)net; (void)address; return true; }
bool net_send(Net *net, const u8 *packet, usize len) { (void)net; (void)packet; (void)len; return true; }
u32 net_sum(u32 sum, const u8 *p, usize len) { return sum16(sum, p, len); }
u32 net_checksum(u32 sum) { return checksum(sum); }
i64 net_wait_status(u64 deadline) { ticks = max_size(ticks + 1, deadline); return 0; }
bool net_answer_arp(u8 *p, usize len, const u8 *src, u32 address) {
    (void)p; (void)len; (void)src; (void)address; return false;
}
void net_answer_echo(u8 *p, usize header, usize len, const u8 *src) {
    (void)p; (void)header; (void)len; (void)src;
}

static void reset_fixture(void) {
    loop->queued = 0;
    if (loop->storage) for (usize i = 0; i < CONNECTIONS; i++) free_conn(loop, &connections[i]);
    if (loop->storage) memset(loop->storage->time_wait, 0, sizeof loop->storage->time_wait);
    loop->listener = 0;
    loop->unavailable = false;
    loop->challenge_period = loop->challenges = 0;
    assert(tcp_listen_connections(8080));
    assert(!loop->connections_used && loop->free_count == CONNECTIONS && !loop->ahead_used);
}

static void feed(u16 port, u32 seq, u32 ack, u8 flags, const u8 *options, usize opts,
                 const u8 *payload, usize len) {
    u8 packet[1514] = {0};
    usize ip_size = fixture_v6 ? NET_IP6 : IP, header = TCP + opts, total = ip_size + header + len;
    assert(!(opts % 4) && opts <= 40 && total <= sizeof packet - ETHER);
    memcpy(packet, loop->mac, 6);
    packet[6] = 2;
    u8 *ip = packet + ETHER, *tcp = ip + ip_size;
    u32 sum;
    if (fixture_v6) {
        put16(packet + 12, NET_IPV6);
        ip[0] = 0x60; ip[6] = 6; ip[7] = 64;
        put16(ip + 4, (u32)(header + len));
        memcpy(ip + 8, peer_ip6, 16);
        memcpy(ip + 24, loop->ipv6.link, 16);
        sum = net_ipv6_sum(ip, 6, header + len);
    } else {
        put16(packet + 12, 0x0800);
        ip[0] = 0x45; ip[8] = 64; ip[9] = 6;
        put16(ip + 2, (u32)total);
        memcpy(ip + 12, peer_ip, 4);
        memcpy(ip + 16, loop->guest_ip, 4);
        put16(ip + 10, checksum(sum16(0, ip, IP)));
        sum = sum16(6 + (u32)(header + len), ip + 12, 8);
    }
    put16(tcp, port);
    put16(tcp + 2, loop->listener);
    put32(tcp + 4, seq);
    put32(tcp + 8, ack);
    tcp[12] = (u8)(header / 4 << 4);
    tcp[13] = flags;
    put16(tcp + 14, 4096);
    if (opts) memcpy(tcp + TCP, options, opts);
    if (len) memcpy(tcp + header, payload, len);
    put16(tcp + 16, checksum(sum16(sum, tcp, header + len)));
    incoming(loop, packet, ETHER + total, 0, 0);
}

static Conn *flow(u16 port) {
    Conn key = {.local = loop->listener, .remote = port, .ipv6 = fixture_v6};
    memcpy(key.ip, fixture_v6 ? peer_ip6 : peer_ip, fixture_v6 ? 16 : 4);
    if (fixture_v6) memcpy(key.local_ip, loop->ipv6.link, 16);
    u16 slot = loop->storage->flow[flow_slot(loop, &key)];
    return slot ? &connections[slot - 1] : 0;
}

#ifndef GREENFIELD_TCP_FUZZ
static void check_key(void) {
    u8 key[16], message[64];
    for (u8 i = 0; i < sizeof message; i++) {
        if (i < sizeof key) key[i] = i;
        message[i] = i;
    }
    assert(siphash24(key, message, 0) == 0x726fdb47dd0e0e31ull);
    assert(siphash24(key, message, 15) == 0xa129ca6149be45e5ull);
    assert(siphash24(key, message, 63) == 0x958a324ceb064572ull);
}

static void check_admission(void) {
    for (u16 i = 0; i < HANDSHAKES; i++) feed((u16)(49152 + i), i, 0, SYN, 0, 0, 0, 0);
    assert(loop->connections_used == HANDSHAKES && !loop->buffers_used);
    const u16 overflow = 53210;
    static const u8 offers[] = {2, 4, 5, 180, 3, 3, 7, 1, 4, 2, 0, 0};
    feed(overflow, 9, 0, SYN, offers, sizeof offers, 0, 0);
    assert(loop->connections_used == HANDSHAKES && !flow(overflow) && loop->queued == 1);
    u32 reply = get32(loop->outgoing[0].bytes + ETHER + IP + 4);
    feed(overflow, 10, reply + 1, ACK, 0, 0, 0, 0);
    Conn *c = flow(overflow);
    assert(c && c->scaled && c->peer_shift == 7 && c->sack && c->rx_capacity == RX_SIZE);
    assert(tcp_accept() > 0);
}

static void check_sender_limits(void) {
    for (u32 v6 = 0; v6 < 2; v6++) {
        u32 floor = v6 ? 1220 : 536;
        Conn c = {.ipv6 = v6 != 0, .timestamps = true};
        init_sender(&c, 64);
        assert(c.peer_mss == floor - 12 && c.path_mss == c.peer_mss);
        init_sender(&c, 1460);
        shrink_path(&c, 512);
        assert(c.path_mss == floor - 12);
        shrink_path(&c, 1230);
        assert(c.path_mss == floor - 12);
    }
}

#ifdef GREENFIELD_TCP_LARGE_POOLS
static void check_capacity(void) {
    enum { SESSIONS = 256, FIRST_PORT = 50000 };
    for (u32 round = 0; round < 4; round++) {
        reset_fixture();
        for (u16 i = 0; i < SESSIONS; i++) {
            u16 port = (u16)(FIRST_PORT + i + SESSIONS * round);
            feed(port, 900, 0, SYN, 0, 0, 0, 0);
            Conn *c = flow(port);
            assert(c);
            tcp_pump();
            const u8 byte = (u8)i;
            feed(port, 901, c->snd + 1, ACK, 0, 0, &byte, 1);
        }
        assert(connections_used == SESSIONS && buffers_used == SESSIONS);
        for (u16 i = 0; i < SESSIONS; i++) {
            i64 handle = tcp_accept();
            u8 byte;
            assert(handle > 0);
            u32 index = connections[handle - 1].remote - FIRST_PORT - SESSIONS * round;
            assert(index < SESSIONS && tcp_recv((u64)handle, &byte, 1) == 1 && byte == (u8)index);
        }
        assert(tcp_accept() == TCP_AGAIN);
        for (u16 i = 0; i < SESSIONS; i++) {
            u16 port = (u16)(FIRST_PORT + i + SESSIONS * round);
            Conn *c = flow(port);
            assert(c);
            feed(port, c->rcv, c->snd, RST, 0, 0, 0, 0);
            assert(!flow(port));
            tcp_close((u64)(c - connections + 1));
        }
        assert(!connections_used && !buffers_used);
    }
    puts("PASS: four rounds of 256 concurrent TCP flows and payload slots");
}
#endif

static void check_lease_renewal(void) {
    const u16 port = 48103;
    fixture_expires = ticks + NET_SECOND;
    reset_fixture();
    feed(port, 900, 0, SYN, 0, 0, 0, 0);
    Conn *c = flow(port);
    assert(c);
    tcp_pump();
    const u32 ack = c->snd + 1;
    feed(port, 901, ack, ACK, 0, 0, 0, 0);
    i64 handle = tcp_accept();
    assert(handle > 0);

    ticks = fixture_expires;
    fixture_expires += NET_SECOND;
    tcp_pump();
    const u8 data = 42;
    feed(port, 901, ack, ACK, 0, 0, &data, 1);
    u8 received;
    assert(tcp_recv((u64)handle, &received, 1) == 1 && received == data);

    ticks = fixture_expires;
    tcp_pump();
    assert(!loop->ipv4_enabled && !flow(port));
    fixture_expires = (u64)-1;
    ticks += NET_SECOND;
    tcp_pump();
    feed(port + 1, 900, 0, SYN, 0, 0, 0, 0);
    assert(flow(port + 1));
}

static void check_options_and_reset(void) {
    reset_fixture();
    const u16 port = 48100;
    u8 opens[] = {3, 3, 4, 1, 4, 2, 8, 10, 0, 0, 0, 20, 0, 0, 0, 0};
    feed(port, 900, 0, SYN, opens, sizeof opens, 0, 0);
    Conn *c = flow(port);
    assert(c && c->timestamps);
    tcp_pump();
    u32 ack = c->snd + 1;
    u8 ts[] = {8, 10, 0, 0, 0, 20, 0, 0, 0, 0, 1, 1};
    feed(port, 901, ack, ACK, ts, sizeof ts, 0, 0);
    assert(c->state == ESTABLISHED && c->window == (4096u << 4));
    i64 handle = tcp_accept();
    ts[5] = 19;
    const u8 data[] = {1, 2, 3};
    feed(port, 901, ack, ACK, ts, sizeof ts, data, sizeof data);
    assert(c->rcv == 901);
    ts[5] = 21;
    feed(port, 902, ack, ACK, ts, sizeof ts, data + 1, 2);
    assert(c->ahead_count == 1 && c->rx_ahead == 2);
    const u8 *reply = loop->outgoing[loop->queued - 1].bytes + ETHER + IP;
    TcpOptions parsed;
    assert(tcp_options_parse(reply + TCP, (usize)(reply[12] >> 4) * 4 - TCP, &parsed));
    assert(parsed.count == 1 && parsed.blocks[0].left == 902 && parsed.blocks[0].right == 904);
    feed(port, 901, ack, ACK, ts, sizeof ts, data, 1);
    u8 received[3];
    assert(tcp_recv((u64)handle, received, sizeof received) == 3 && !memcmp(data, received, 3));
    assert(!loop->ahead_used && !c->ahead_count);
    feed(port, c->rcv + 1, ack, RST, 0, 0, 0, 0);
    assert(c->state == ESTABLISHED);
    feed(port, c->rcv, ack, RST, 0, 0, 0, 0);
    assert(c->state == DEAD && !flow(port));
    tcp_close((u64)handle);
}

static void check_fin_reassembly(void) {
    reset_fixture();
    const u16 port = 48101;
    feed(port, 900, 0, SYN, 0, 0, 0, 0);
    Conn *c = flow(port);
    assert(c);
    tcp_pump();
    u32 ack = c->snd + 1;
    feed(port, 901, ack, ACK, 0, 0, 0, 0);
    i64 handle = tcp_accept();
    assert(handle > 0);
    const u8 data[] = {1, 2, 3};
    feed(port, 903, ack, ACK, 0, 0, data + 2, 1);
    assert(c->rx_ahead == 1);
    feed(port, 902, ack, ACK | FIN, 0, 0, 0, 0);
    assert(!c->rx_ahead);
    feed(port, 901, ack, ACK, 0, 0, data, 1);
    u8 received;
    assert(tcp_recv((u64)handle, &received, 1) == 1 && received == data[0]);
    assert(tcp_recv((u64)handle, &received, 1) == 0);
    tcp_close((u64)handle);
}

static void wan_schedule(u64 at, u32 left, u32 right, bool ack) {
    for (usize slot = 0; slot < WAN_EVENTS; slot++) if (!events[slot].time) {
        events[slot] = (WanEvent){at + NET_SECOND / 20, left, right, wan_next, ack};
        return;
    }
    abort();
}

static void wan_deliver(u16 port, WanEvent event) {
    if (!event.ack) {
        memset(wan_received + event.left, 1, event.right - event.left);
        while (wan_next < wan_bytes && wan_received[wan_next]) wan_next++;
        wan_schedule(ticks, event.left, event.right, true);
        return;
    }
    u8 options[12] = {5, 10};
    usize size = 0;
    if (event.left > event.cumulative) {
        put32(options + 2, wan_isn + event.left);
        put32(options + 6, wan_isn + event.right);
        size = sizeof options;
    }
    feed(port, 901, wan_isn + event.cumulative, ACK, options, size, 0, 0);
}

static u64 check_wan(u32 bytes_to_send, u32 link_bps, bool loss, bool loan) {
    reset_fixture();
    assert(bytes_to_send <= sizeof wan_received);
    memset(events, 0, sizeof events);
    memset(wan_received, 0, sizeof wan_received);
    wan_next = wan_segments = wan_dropped = 0;
    wan_link_bps = link_bps;
    wan_bytes = bytes_to_send;
    wan_link_at = 0;
    wan_loss = loss;
    const u16 port = 48102;
    static const u8 opts[] = {2, 4, MSS >> 8, MSS & 255, 4, 2, 3, 3, 6, 1, 0, 0};
    feed(port, 900, 0, SYN, opts, sizeof opts, 0, 0);
    Conn *c = flow(port);
    assert(c);
    tcp_pump();
    ticks += NET_SECOND / 10;
    feed(port, 901, c->snd + 1, ACK, 0, 0, 0, 0);
    i64 handle = tcp_accept();
    assert(handle > 0);
    wan_isn = c->snd;
    wan = true;
    u64 start = ticks, fast_before = loop->fast_retransmits, timeout_before = loop->timeout_retransmits;
    u32 offered = 0;
    for (; ticks - start <= 12 * NET_SECOND && c->snd - wan_isn < wan_bytes; ticks += 1000000) {
        for (usize i = 0; i < WAN_EVENTS; i++) if (events[i].time && events[i].time <= ticks) {
            WanEvent event = events[i];
            events[i].time = 0;
            wan_deliver(port, event);
        }
        if (offered < wan_bytes && (!loan || !tcp_loan_done((u64)handle))) {
            u8 bytes[MSS];
            u8 *body = loan ? wan_loan : bytes;
            usize size = min_size(wan_bytes - offered, loan ? sizeof wan_loan : sizeof bytes);
            for (usize i = 0; i < size; i++) body[i] = (u8)((offered + i) * 31);
            i64 n = loan ? tcp_send_loan((u64)handle, body, size) : tcp_send((u64)handle, body, size);
            assert(n == TCP_AGAIN || (n > 0 && (usize)n <= size));
            if (n > 0) offered += (u32)n;
        }
        tcp_pump();
    }
    wan = false;
    if (wan_next != wan_bytes || c->snd - wan_isn != wan_bytes)
        fprintf(stderr, "WAN deadline: %u/%u bytes received, %u bytes acknowledged, %u/%u segments lost\n",
                wan_next, wan_bytes, c->snd - wan_isn, wan_dropped, wan_segments);
    assert(wan_next == wan_bytes && c->snd - wan_isn == wan_bytes);
    if (loss) assert(wan_dropped >= 3 && loop->fast_retransmits > fast_before);
    else assert(!wan_dropped && loop->fast_retransmits == fast_before && loop->timeout_retransmits == timeout_before);
    u64 goodput = 8ull * wan_bytes * NET_SECOND / (ticks - start);
    fprintf(stderr, "WAN (%s): 100 ms path RTT, %llu/%u bit/s, %u/%u dropped segments\n",
            loan ? "loan" : "copy", (unsigned long long)goodput, link_bps, wan_dropped, wan_segments);
    tcp_close((u64)handle);
    return goodput;
}

int main(void) {
    check_key();
    reset_fixture();
    check_admission();
    check_sender_limits();
#ifdef GREENFIELD_TCP_LARGE_POOLS
    check_capacity();
#endif
    check_lease_renewal();
    check_options_and_reset();
    check_fin_reassembly();
    u64 baseline = check_wan(512 * KiB, WAN_LINK_BPS, false, false),
        lossy = check_wan(512 * KiB, WAN_LINK_BPS, true, false);
    assert(baseline >= 8 * WAN_LINK_BPS / 10 && baseline <= WAN_LINK_BPS);
    assert(lossy >= 8 * baseline / 10 && lossy <= WAN_LINK_BPS);
    puts("PASS: WAN transfer sustained at least 80% of lossless goodput under 1% deterministic data loss");
    u64 broadband = check_wan(WAN_BYTES, 10000000, false, false);
    assert(broadband >= 5000000 && broadband <= 10000000);
    u64 loaned = check_wan(WAN_BYTES, 10000000, false, true);
    assert(loaned >= 2500000 && loaned <= 10000000);
    reset_fixture();
    puts("PASS: SipHash vectors, stateless overflow, negotiated windows, PAWS, SACK, FIN and reset validation");
    return 0;
}
#else
int LLVMFuzzerTestOneInput(const u8 *data, usize len) {
    if (!len) return 0;
    ticks = NET_SECOND;
    reset_fixture();
    fixture_v6 = (data[0] & 128) != 0;
    if (fixture_v6) { ipv6.did_link_dad = true; ipv6.link_ready = ticks; }
    if (len >= 2 && data[0] & 1) {
        usize options = min_size(data[1] & 63u, min_size(40, len - 2)) & ~(usize)3;
        usize n = min_size(len - 2 - options, 128);
        const u16 port = (u16)(49152 + (data[0] >> 2 & 7));
        if (data[0] & 2) {
            feed(port, 1900, 0, SYN, 0, 0, 0, 0);
            tcp_pump();
            Conn *syn = flow(port);
            if (syn && data[0] & 4)
                feed(port, syn->rcv, syn->snd + 1, ACK, 0, 0, 0, 0);
        }
        Conn *c = flow(port);
        u32 seq = c ? c->rcv + (data[1] >> 6) : data[1];
        u32 ack = c ? c->snd + (u32)c->sent : data[0];
        u8 flags = c ? (u8)(data[0] >> 1) : SYN;
        feed(port, seq, ack, flags, data + 2, options, data + 2 + options, n);
        tcp_pump();
    } else {
        u8 packet[1514];
        len = min_size(len, sizeof packet);
        memcpy(packet, data, len);
        incoming(packet, len, 0, 0);
    }
    return 0;
}
#endif
