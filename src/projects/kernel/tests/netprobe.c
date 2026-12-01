#include "../../../userland/commands.h"

static const u8 guest_ip[4] = {10, 0, 2, 15};
static const u8 guest_ip6[16] = {0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 15};

static u32 be16(const u8 *p) {
    return (u32)p[0] << 8 | p[1];
}

static u32 be32(const u8 *p) {
    return be16(p) << 16 | be16(p + 2);
}

static void put16(u8 *p, u32 v) {
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}

static void put32(u8 *p, u32 v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}

static bool same(const u8 *a, const u8 *b, usize n) {
    for (usize i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

static void copy(u8 *dst, const u8 *src, usize n) {
    for (usize i = 0; i < n; i++) dst[i] = src[i];
}

static u32 sum16(u32 sum, const u8 *p, usize n) {
    for (; n >= 2; n -= 2, p += 2) sum += be16(p);
    if (n) sum += (u32)p[0] << 8;
    return sum;
}

static u32 checksum(u32 sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return sum ^ 0xffffu;
}

typedef struct Peer {
    u8 mac[6], ip[16];
    u32 port, seq, expect;
    bool ipv6;
} Peer;

static void send_tcp(const u8 *mac, const Peer *peer, u8 flags, const u8 *data, usize len) {
    u8 frame[512];
    usize header = peer->ipv6 ? 40 : 20, tcp_len = 20 + len, n = 14 + header + tcp_len;
    for (usize i = 0; i < n - len; i++) frame[i] = 0;
    copy(frame, peer->mac, 6);
    copy(frame + 6, mac, 6);
    u8 *ip = frame + 14, *tcp = ip + header;
    u32 pseudo;
    if (peer->ipv6) {
        put16(frame + 12, 0x86dd);
        ip[0] = 0x60;
        put16(ip + 4, (u32)tcp_len);
        ip[6] = 6;
        ip[7] = 64;
        copy(ip + 8, guest_ip6, 16);
        copy(ip + 24, peer->ip, 16);
        pseudo = sum16(6 + (u32)tcp_len, ip + 8, 32);
    } else {
        put16(frame + 12, 0x0800);
        ip[0] = 0x45;
        put16(ip + 2, (u32)(n - 14));
        ip[8] = 64;
        ip[9] = 6;
        copy(ip + 12, guest_ip, 4);
        copy(ip + 16, peer->ip, 4);
        put16(ip + 10, checksum(sum16(0, ip, 20)));
        pseudo = sum16(6 + (u32)tcp_len, ip + 12, 8);
    }
    put16(tcp, 18443);
    put16(tcp + 2, peer->port);
    put32(tcp + 4, peer->seq);
    put32(tcp + 8, peer->expect);
    tcp[12] = 5u << 4;
    tcp[13] = flags;
    put16(tcp + 14, 1460);
    copy(tcp + 20, data, len);
    put16(tcp + 16, checksum(sum16(pseudo, tcp, tcp_len)));
    for (usize attempt = 0; attempt < 10000; attempt++) {
        i64 sent = boot_call(BOOT_NET_WRITE, (usize)frame, n);
        if (sent == (i64)n) return;
        if (sent != BOOT_NO_SPACE) break;
        cpu_relax();
    }
    BOOT_WARN("netprobe: TCP transmit failed\n");
    boot_exit(1);
}

static void reply_arp(u8 *frame, const u8 *mac) {
    copy(frame, frame + 6, 6);
    copy(frame + 6, mac, 6);
    frame[21] = 2;
    copy(frame + 32, frame + 22, 10);
    copy(frame + 22, mac, 6);
    copy(frame + 28, guest_ip, 4);
    if (boot_call(BOOT_NET_WRITE, (usize)frame, 42) != 42) {
        BOOT_WARN("netprobe: ARP transmit failed\n");
        boot_exit(1);
    }
}

static _Noreturn void hold_endpoint(void) {
    if (boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(BOOT_NET_UDP, 9002), 1)) boot_exit(1);
    i64 drops = boot_call(BOOT_NET_STATS, BOOT_NET_ENDPOINT_DROPS, 0);
    if (drops < 0) boot_exit(1);
    BOOT_PRINT("netprobe: UDP endpoint stalled\n");
    // The fixture overflows the eight-slot queue by four, then sends a fifth drop after HTTP completes.
    bool released = false;
    for (u32 i = 0; i < 200; i++) {
        i64 count = boot_call(BOOT_NET_STATS, BOOT_NET_ENDPOINT_DROPS, 0);
        if (count < drops) break;
        if (count - drops == 5) { released = true; break; }
        if (boot_call(BOOT_SLEEP, 10, 0)) break;
    }
    if (!released) {
        BOOT_WARN("netprobe: did not observe the UDP release marker\n");
        boot_exit(1);
    }
    u8 packet[BOOT_NET_FRAME_MAX];
    for (u32 i = 0; i < 8; i++) {
        i64 n = boot_call(BOOT_NET_READ, (usize)packet, sizeof packet);
        if (n != 43 || packet[23] != 17 || be16(packet + 36) != 9002 || packet[42] != (u8)i)
            boot_exit(1);
    }
    if (boot_call(BOOT_NET_READ, (usize)packet, sizeof packet) ||
        boot_call(BOOT_NET_STATS, BOOT_NET_ENDPOINT_DROPS, 0) <= drops) boot_exit(1);
    BOOT_PRINT("netprobe: UDP queue isolated and drained in order\n");
    boot_exit(0);
}

static u32 pinned_done;

enum { AP_RX_PORT = 19000, AP_RX_ROUNDS = 24, AP_RX_WORKERS = 3 };
static u32 ap_rx_ready, ap_rx_done;
static u32 ap_rx_busy[2];

static _Noreturn void compete_with_rx(void *arg) {
    u32 *progress = &ap_rx_busy[(usize)arg];
    for (;;) {
        fetch_add(progress, 1);
        for (u32 n = 0; n < 128; n++) cpu_relax();
    }
}

static _Noreturn void serve_ap_rx(void *arg) {
    u32 cpu = (u32)(usize)arg;
    u8 mac[6], frame[BOOT_NET_FRAME_MAX];
    if (boot_call(BOOT_CPU_ID, 0, 0) != cpu ||
        boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac) ||
        (cpu == 1 && boot_call(BOOT_NET_QUEUE, 0, 0)) ||
        boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(BOOT_NET_UDP, AP_RX_PORT + cpu), 1))
        boot_exit(1);
    fetch_add(&ap_rx_ready, 1);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&ap_rx_ready, 0);
    for (u32 i = 0; i < AP_RX_ROUNDS;) {
        i64 n = boot_call(BOOT_NET_READ, (usize)frame, sizeof frame);
        if (n < 0) boot_exit(1);
        if (!n) {
            if (boot_call(BOOT_NET_IDLE, BOOT_NET_NO_DEADLINE, 0)) boot_exit(1);
            continue;
        }
        if (n != 44 || be16(frame + 12) != 0x0800 || frame[14] != 0x45 || frame[23] != 17 ||
            be16(frame + 36) != AP_RX_PORT + cpu || frame[42] != i || frame[43] != cpu)
            boot_exit(1);
        for (u32 j = 0; j < 6; j++) {
            u8 byte = frame[j];
            frame[j] = frame[j + 6];
            frame[j + 6] = byte;
        }
        u32 address = be32(frame + 26), port = be16(frame + 34);
        put32(frame + 26, be32(frame + 30));
        put32(frame + 30, address);
        put16(frame + 34, AP_RX_PORT + cpu);
        put16(frame + 36, port);
        if (boot_call(BOOT_NET_WRITE, (usize)frame, (usize)n) != n) boot_exit(1);
        i++;
    }
    fetch_add(&ap_rx_done, 1);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&ap_rx_done, 0);
    for (;;) if (boot_call(BOOT_NET_IDLE, BOOT_NET_NO_DEADLINE, 0)) boot_exit(1);
}

static void check_ap_rx(bool compete) {
    i64 handoffs = boot_call(BOOT_NET_STATS, BOOT_NET_RX_HANDOFFS, 0);
    i64 repolls = boot_call(BOOT_NET_STATS, BOOT_NET_AP_REPOLLS, 0);
    if (handoffs < 0 || repolls < 0) boot_exit(1);
    for (u32 cpu = 1; cpu <= AP_RX_WORKERS; cpu++) {
        BootThread thread = {.entry = (usize)serve_ap_rx, .arg = cpu, .cpu = cpu};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) boot_exit(1);
    }
    u32 seen;
    while ((seen = load(&ap_rx_ready)) != AP_RX_WORKERS)
        (void)boot_call(BOOT_WAIT32, (usize)&ap_rx_ready, seen);
    u32 before[2];
    if (compete) for (usize i = 0; i < 2; i++) {
        BootThread thread = {.entry = (usize)compete_with_rx, .arg = i, .cpu = 2};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) boot_exit(1);
        while (!(before[i] = load(&ap_rx_busy[i]))) cpu_relax();
    }
    BOOT_PRINT("netprobe: AP receive burst ready\n");
    while ((seen = load(&ap_rx_done)) != AP_RX_WORKERS)
        (void)boot_call(BOOT_WAIT32, (usize)&ap_rx_done, seen);
    i64 after_handoffs = boot_call(BOOT_NET_STATS, BOOT_NET_RX_HANDOFFS, 0);
    i64 after_repolls = boot_call(BOOT_NET_STATS, BOOT_NET_AP_REPOLLS, 0);
    if (after_handoffs < handoffs || after_repolls < repolls) boot_exit(1);
    COMMAND_TEXT("netprobe: AP receive handoffs=");
    command_decimal((u64)(after_handoffs - handoffs));
    COMMAND_TEXT(" repolls=");
    command_decimal((u64)(after_repolls - repolls));
    COMMAND_TEXT("\n");
    if (compete) {
        BootCpuInfo info;
        if (load(&ap_rx_busy[0]) <= before[0] || load(&ap_rx_busy[1]) <= before[1] ||
            boot_call(BOOT_CPU_INFO, (usize)&info, sizeof info)) boot_exit(1);
        i64 scale = boot_call(BOOT_CLOCK_SCALE, 0, 0);
        u64 samples = info.rx_wake_samples[2];
        if (scale <= 0 || !samples) boot_exit(1);
        COMMAND_TEXT("netprobe: CPU 2 wakes=");
        command_decimal(samples);
        COMMAND_TEXT(" preferred=");
        command_decimal(info.rx_wake_preferred[2]);
        COMMAND_TEXT(" mean_ns=");
        command_decimal((u64)(((__uint128_t)(info.rx_wake_ticks[2] / samples) * (u64)scale) >> 32));
        COMMAND_TEXT(" max_ns=");
        command_decimal((u64)(((__uint128_t)info.rx_wake_max[2] * (u64)scale) >> 32));
        COMMAND_TEXT("\n");
    }
    /* Leave live network waiters for process teardown to remove. */
    if (boot_call(BOOT_SLEEP, 5, 0)) boot_exit(1);
    BOOT_PRINT("netprobe: AP receive burst complete\n");
}

static u32 loan_phase;
enum { LOAN_REGION = 2 * MiB };

static _Noreturn void try_loan_unmap(void *arg) {
    while (!load(&loan_phase)) (void)boot_call(BOOT_WAIT32, (usize)&loan_phase, 0);
    usize start = (usize)arg;
    if (boot_call(BOOT_CPU_ID, 0, 0) != 1 ||
        boot_call(BOOT_VM_DECOMMIT, start, VM_GRANULE) != BOOT_NO_SPACE ||
        boot_call(BOOT_VM_DECOMMIT, start + VM_GRANULE, VM_GRANULE) != BOOT_NO_SPACE ||
        boot_call(BOOT_VM_RELEASE, start, LOAN_REGION) != BOOT_NO_SPACE ||
        boot_call(BOOT_VM_DECOMMIT, start + 2 * VM_GRANULE, VM_GRANULE)) {
        BOOT_WARN("netprobe: remote unmap did not respect TX loan boundaries\n");
        boot_exit(1);
    }
    store(&loan_phase, 2);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&loan_phase, 0);
    for (;;) (void)boot_call(BOOT_WAIT32, (usize)&loan_phase, 2);
}

static void check_tx_loan(void) {
    u8 mac[6];
    if (boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac)) boot_exit(1);
    i64 reserved = boot_call(BOOT_VM_RESERVE, 0, LOAN_REGION);
    if (reserved <= 0 || boot_call(BOOT_VM_COMMIT, (usize)reserved, VM_GRANULE)) boot_exit(1);
    usize start = (usize)reserved;
    u8 *tail = (u8 *)(start + VM_GRANULE - 23);
    static BootNetFrame frame = {.len = 60, .tail_len = 46,
                                .bytes = {255, 255, 255, 255, 255, 255, [12] = 0x88, [13] = 0xb5}};
    frame.tail = tail;
    copy(frame.bytes + 6, mac, sizeof mac);
    if (boot_call(BOOT_NET_BATCH, (usize)&frame, 1) != BOOT_INVALID) {
        BOOT_WARN("netprobe: TX loan accepted an unmapped tail page\n");
        boot_exit(1);
    }
    if (boot_call(BOOT_VM_DECOMMIT, start, VM_GRANULE) ||
        boot_call(BOOT_VM_COMMIT, start, LOAN_REGION)) boot_exit(1);
    tail[0] = 42;
    tail[23] = 43;
    BootThread worker = {.entry = (usize)try_loan_unmap, .arg = start, .cpu = 1};
    if (boot_call(BOOT_THREAD_START, (usize)&worker, sizeof worker)) boot_exit(1);
    if (boot_call(BOOT_NET_BATCH, (usize)&frame, 1) != 1 ||
        boot_call(BOOT_NET_TX_PENDING, (usize)tail, 46) != 1) boot_exit(1);
    store(&loan_phase, 1);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&loan_phase, 0);
    while (load(&loan_phase) == 1) (void)boot_call(BOOT_WAIT32, (usize)&loan_phase, 1);
    i64 scale = boot_call(BOOT_CLOCK_SCALE, 0, 0);
    if (scale <= 0) boot_exit(1);
    u64 wait_started = boot_clock_ns((u64)scale);
    for (;;) {
        i64 pending = boot_call(BOOT_NET_TX_PENDING, (usize)tail, 46);
        if (!pending) break;
        if (pending != 1 || boot_clock_ns((u64)scale) - wait_started > 1000000000) boot_exit(1);
        if (boot_call(BOOT_SLEEP, 1, 0)) boot_exit(1);
    }
    if (boot_call(BOOT_VM_DECOMMIT, start, 2 * VM_GRANULE) ||
        boot_call(BOOT_VM_COMMIT, start, 2 * VM_GRANULE) || tail[0] || tail[23] ||
        boot_call(BOOT_VM_RELEASE, start, LOAN_REGION)) boot_exit(1);
    BOOT_PRINT("netprobe: remote unmap rejected busy TX loan; pages reusable after reset\n");
}

enum { HTTP_PORT = 18443, SHARED_GATE_PORT = 18444, SHARED_REQUESTS = 128, SHARED_PEERS = 8 };
static u32 shared_mask, shared_ready, shared_replies, shared_quotes;

static void check_shared_quote(const u8 *icmp, usize len, bool ipv6, const Peer peers[SHARED_PEERS]) {
    usize header = ipv6 ? 40 : 20, address_len = ipv6 ? 16 : 4;
    if (len < 8 + header + 8 || icmp[0] != (ipv6 ? 2 : 3) || icmp[1] != (ipv6 ? 0 : 4)) return;
    const u8 *ip = icmp + 8, *tcp = ip + header;
    for (usize i = 0; i < SHARED_PEERS; i++) {
        const Peer *p = &peers[i];
        if (p->port && p->ipv6 == ipv6 && p->port == be16(tcp + 2) &&
            p->seq == be32(tcp + 4) && same(ip + (ipv6 ? 24 : 16), p->ip, address_len)) {
            fetch_add(&shared_quotes, 1);
            return;
        }
    }
    BOOT_WARN("netprobe: quoted TCP packet reached the wrong worker\n");
    boot_exit(1);
}

static void serve(const BootArgs *args, bool pinned, u32 mask) {
    static const char response[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                                   "Content-Length: 17\r\nConnection: close\r\n\r\n"
                                   "greenfield guest\n";
    u8 mac[6], frame[1514];
    Peer peers[SHARED_PEERS];
    for (usize i = 0; i < SHARED_PEERS; i++) peers[i].port = 0;
    u32 cpu = mask ? (u32)boot_call(BOOT_CPU_ID, 0, 0) : 0;
    if (boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac)) {
        BOOT_WARN("netprobe: missing supported virtio NIC\n");
        boot_exit(1);
    }
    if (pinned && (!mask || cpu == 1) && boot_call(BOOT_NET_QUEUE, 0, 0)) {
        BOOT_WARN("netprobe: cannot pin virtio queue pair\n");
        boot_exit(1);
    }
    if (args && args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"hold", 5))
        hold_endpoint();
    if (mask) {
        u32 different = mask == (1u << cpu) ? mask | 1u : 1u << cpu;
        if (boot_call(BOOT_NET_BIND_SHARED, HTTP_PORT, mask & ~(1u << cpu)) != BOOT_INVALID ||
            boot_call(BOOT_NET_BIND_SHARED, HTTP_PORT, mask) ||
            boot_call(BOOT_NET_BIND_SHARED, HTTP_PORT, different) != BOOT_NO_SPACE ||
            boot_call(BOOT_NET_BIND_SHARED, HTTP_PORT, mask) ||
            boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(BOOT_NET_TCP, HTTP_PORT), 0) != BOOT_NO_SPACE)
            boot_exit(1);
        fetch_add(&shared_ready, 1);
        (void)boot_call(BOOT_WAKE_ONE, (usize)&shared_ready, 0);
    } else if (boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(BOOT_NET_TCP, HTTP_PORT), 2)) {
        BOOT_WARN("netprobe: cannot bind TCP port\n");
        boot_exit(1);
    }
    if (args && args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"fault", 6))
        __asm__ volatile("ud2");
    if (!mask) BOOT_PRINT("netprobe: ready\n");
    for (;;) {
        i64 n = boot_call(BOOT_NET_READ, (usize)frame, sizeof frame);
        if (n < 0) {
            BOOT_WARN("netprobe: receive failed\n");
            boot_exit(1);
        }
        if (!n) {
            if (boot_call(BOOT_NET_IDLE, BOOT_NET_NO_DEADLINE, 0)) {
                BOOT_WARN("netprobe: network wait failed\n");
                boot_exit(1);
            }
            continue;
        }
        if (n >= 42 && be16(frame + 12) == 0x0806 && be16(frame + 14) == 1 &&
            be16(frame + 16) == 0x0800 && frame[18] == 6 && frame[19] == 4 &&
            be16(frame + 20) == 1 && same(frame + 38, guest_ip, 4)) {
            reply_arp(frame, mac);
            if (!mask) BOOT_PRINT("netprobe: ARP reply sent\n");
        }
        if (n < 34) continue;
        bool ipv6 = mask && be16(frame + 12) == 0x86dd;
        usize ip_header = ipv6 ? 40 : 20, address_len = ipv6 ? 16 : 4;
        if ((usize)n < 14 + ip_header) continue;
        const u8 *ip = frame + 14, *tcp = ip + ip_header;
        const u8 *remote = ip + (ipv6 ? 8 : 12);
        if (ipv6 ? (ip[0] >> 4 != 6 || !same(remote + 16, guest_ip6, 16)) :
                   (be16(frame + 12) != 0x0800 || ip[0] != 0x45 || !same(remote + 4, guest_ip, 4) ||
                    (be16(ip + 6) & 0x3fffu) || checksum(sum16(0, ip, 20)))) continue;
        usize ip_len = ipv6 ? ip_header + be16(ip + 4) : be16(ip + 2);
        if (ip_len < ip_header || ip_len > (usize)n - 14) continue;
        usize transport_len = ip_len - ip_header;
        u8 protocol = ip[ipv6 ? 6 : 9];
        if (mask && protocol == (ipv6 ? 58 : 1)) check_shared_quote(tcp, transport_len, ipv6, peers);
        if (protocol != 6 || transport_len < 20 || be16(tcp + 2) != HTTP_PORT ||
            checksum(sum16(sum16(6 + (u32)transport_len, remote, 2 * address_len), tcp, transport_len))) continue;
        usize header = (usize)(tcp[12] >> 4) * 4;
        if (header < 20 || header > transport_len) continue;
        const u8 *data = tcp + header;
        usize len = transport_len - header;
        u32 port = be16(tcp);
        if (!port) continue;
        Peer *peer = 0, *free = 0;
        for (usize i = 0, limit = mask ? SHARED_PEERS : 1; i < limit; i++) {
            Peer *p = &peers[i];
            if (!p->port) { if (!free) free = p; continue; }
            if (p->port == port && p->ipv6 == ipv6 && same(remote, p->ip, address_len)) { peer = p; break; }
        }
        if ((tcp[13] & 0x17) == 2) {
            if (!peer && free) {
                peer = free;
                peer->seq = (u32)boot_tsc();
                peer->expect = be32(tcp + 4) + 1;
                peer->port = port;
                peer->ipv6 = ipv6;
                copy(peer->mac, frame + 6, 6);
                copy(peer->ip, remote, address_len);
            }
            if (peer && be32(tcp + 4) + 1 == peer->expect) send_tcp(mac, peer, 0x12, 0, 0);
            continue;
        }
        if (!peer || (tcp[13] & 0x17) != 0x10 || be32(tcp + 4) != peer->expect ||
            be32(tcp + 8) != peer->seq + 1 || len < 14 || len > 1024 ||
            !same(data, (const u8 *)"GET /health ", 12) ||
            data[len - 4] != '\r' || data[len - 3] != '\n' ||
            data[len - 2] != '\r' || data[len - 1] != '\n') continue;
        peer->seq++;
        peer->expect += (u32)len;
        if (mask) {
            char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n0\n";
            reply[sizeof reply - 3] = (char)('0' + cpu);
            send_tcp(mac, peer, 0x19, (const u8 *)reply, sizeof reply - 1);
            peer->port = 0;
            if (fetch_add(&shared_replies, 1) == SHARED_REQUESTS - 1)
                (void)boot_call(BOOT_WAKE_ONE, (usize)&shared_replies, 0);
            continue;
        }
        send_tcp(mac, peer, 0x19, (const u8 *)response, sizeof response - 1);
        BOOT_PRINT("netprobe: HTTP response sent\n");
        return;
    }
}

static _Noreturn void serve_pinned(void *arg) {
    if (boot_call(BOOT_CPU_ID, 0, 0) != (i64)(usize)arg) boot_exit(1);
    i64 before = boot_call(BOOT_NET_STATS, BOOT_NET_LOCAL_WAKES, 0);
    BOOT_PRINT("netprobe: running on pinned CPU\n");
    serve(0, true, 0);
    if (arg && (before < 0 || boot_call(BOOT_NET_STATS, BOOT_NET_LOCAL_WAKES, 0) <= before)) {
        BOOT_WARN("netprobe: pinned receive did not wake on its own CPU\n");
        boot_exit(1);
    }
    store(&pinned_done, 1);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&pinned_done, 0);
    for (;;) (void)boot_call(BOOT_WAIT32, (usize)&pinned_done, 1);
}

static _Noreturn void serve_shared(void *arg) {
    if (boot_call(BOOT_CPU_ID, 0, 0) != (i64)(usize)arg) boot_exit(1);
    serve(0, true, shared_mask);
    boot_exit(1);
}

static void await_count(u32 *count, u32 expected) {
    u32 seen;
    while ((seen = load(count)) != expected) (void)boot_call(BOOT_WAIT32, (usize)count, seen);
}

static void await_shared_gate(void) {
    u8 mac[6], packet[BOOT_NET_FRAME_MAX];
    u32 key = BOOT_NET_ENDPOINT(BOOT_NET_UDP, SHARED_GATE_PORT);
    if (boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac) || boot_call(BOOT_NET_BIND, key, 1)) boot_exit(1);
    BOOT_PRINT("netprobe: shared listener incomplete\n");
    for (;;) {
        i64 n = boot_call(BOOT_NET_READ, (usize)packet, sizeof packet);
        if (n < 0) boot_exit(1);
        if (n >= 43 && packet[23] == 17 && be16(packet + 36) == SHARED_GATE_PORT && packet[42] == 'g') break;
        if (!n && boot_call(BOOT_NET_IDLE, BOOT_NET_NO_DEADLINE, 0)) boot_exit(1);
    }
    if (boot_call(BOOT_NET_BIND, key, 0)) boot_exit(1);
}

static void check_shared(u32 width) {
    const u32 cpus[] = {1, 2, 3, 0};
    if (width != 1 && width != 2 && width != 4) boot_exit(1);
    for (u32 i = 0; i < width; i++) shared_mask |= 1u << cpus[i];
    for (u32 i = 0; i < width; i++) {
        if (i && i + 1 == width) {
            await_count(&shared_ready, i);
            await_shared_gate();
        }
        BootThread thread = {.entry = (usize)serve_shared, .arg = cpus[i], .cpu = cpus[i]};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) boot_exit(1);
    }
    await_count(&shared_ready, width);
    BOOT_PRINT("netprobe: shared listener ready\n");
    await_count(&shared_replies, SHARED_REQUESTS);
    if (load(&shared_quotes) != SHARED_REQUESTS) boot_exit(1);
    BOOT_PRINT("netprobe: shared replies complete\n");
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"loan", 5))
        check_tx_loan();
    else if (args->count == 2 && command_is(args->word[1], "ap-rx"))
        check_ap_rx(false);
    else if (args->count == 2 && command_is(args->word[1], "ap-rx-busy"))
        check_ap_rx(true);
    else if (args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"pinned", 7)) {
        BootCpuInfo info;
        if (boot_call(BOOT_CPU_INFO, (usize)&info, sizeof info)) boot_exit(1);
        u32 cpu = info.online > 1 ? 1 : 0;
        BootThread thread = {.entry = (usize)serve_pinned, .arg = cpu, .cpu = cpu};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) boot_exit(1);
        while (!load(&pinned_done)) (void)boot_call(BOOT_WAIT32, (usize)&pinned_done, 0);
    } else if (args->count == 3 && command_is(args->word[1], "shared") && !args->word[2][1])
        check_shared((u32)(args->word[2][0] - '0'));
    else serve(args, false, 0);
    boot_exit(0);
}
