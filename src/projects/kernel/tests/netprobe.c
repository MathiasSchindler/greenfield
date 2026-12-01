#include "../../../userland/commands.h"

static const u8 guest_ip[4] = {10, 0, 2, 15};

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
    u8 mac[6], ip[4];
    u32 port, seq, expect;
} Peer;

static void send_tcp(const u8 *mac, const Peer *peer, u8 flags, const u8 *data, usize len) {
    u8 frame[512];
    usize n = 54 + len;
    for (usize i = 0; i < 54; i++) frame[i] = 0;
    copy(frame, peer->mac, 6);
    copy(frame + 6, mac, 6);
    put16(frame + 12, 0x0800);
    u8 *ip = frame + 14, *tcp = ip + 20;
    ip[0] = 0x45;
    put16(ip + 2, (u32)(n - 14));
    ip[8] = 64;
    ip[9] = 6;
    copy(ip + 12, guest_ip, 4);
    copy(ip + 16, peer->ip, 4);
    put16(ip + 10, checksum(sum16(0, ip, 20)));
    put16(tcp, 18443);
    put16(tcp + 2, peer->port);
    put32(tcp + 4, peer->seq);
    put32(tcp + 8, peer->expect);
    tcp[12] = 5u << 4;
    tcp[13] = flags;
    put16(tcp + 14, 1460);
    copy(tcp + 20, data, len);
    put16(tcp + 16, checksum(sum16(sum16(26u + (u32)len, ip + 12, 8), tcp, 20 + len)));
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

static void check_ap_rx(void) {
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

static void serve(const BootArgs *args, bool pinned) {
    static const char response[] = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                                   "Content-Length: 17\r\nConnection: close\r\n\r\n"
                                   "greenfield guest\n";
    u8 mac[6], frame[1514];
    Peer peer;
    bool connected = false;
    if (boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac)) {
        BOOT_WARN("netprobe: missing supported virtio NIC\n");
        boot_exit(1);
    }
    if (pinned && boot_call(BOOT_NET_QUEUE, 0, 0)) {
        BOOT_WARN("netprobe: cannot pin virtio queue pair\n");
        boot_exit(1);
    }
    if (args && args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"hold", 5))
        hold_endpoint();
    if (boot_call(BOOT_NET_BIND, BOOT_NET_ENDPOINT(BOOT_NET_TCP, 18443), 2)) {
        BOOT_WARN("netprobe: cannot bind TCP port\n");
        boot_exit(1);
    }
    if (args && args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"fault", 6))
        __asm__ volatile("ud2");
    BOOT_PRINT("netprobe: ready\n");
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
            BOOT_PRINT("netprobe: ARP reply sent\n");
        }
        if (n < 54 || be16(frame + 12) != 0x0800 || frame[14] != 0x45 ||
            frame[23] != 6 || !same(frame + 30, guest_ip, 4)) continue;
        const u8 *ip = frame + 14, *tcp = ip + 20;
        usize ip_len = be16(ip + 2);
        if (ip_len < 40 || ip_len > (usize)n - 14 || (be16(ip + 6) & 0x3fffu) ||
            checksum(sum16(0, ip, 20)) || be16(tcp + 2) != 18443 ||
            checksum(sum16(sum16((u32)ip_len - 14, ip + 12, 8), tcp, ip_len - 20))) continue;
        usize header = (usize)(tcp[12] >> 4) * 4;
        if (header < 20 || header > ip_len - 20) continue;
        const u8 *data = tcp + header;
        usize len = ip_len - 20 - header;
        if ((tcp[13] & 0x17) == 2) {
            if (!connected) {
                u32 lo, hi;
                __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
                peer.seq = lo ^ hi;
                peer.expect = be32(tcp + 4) + 1;
                peer.port = be16(tcp);
                copy(peer.mac, frame + 6, 6);
                copy(peer.ip, ip + 12, 4);
                connected = true;
            }
            if (be16(tcp) == peer.port && same(ip + 12, peer.ip, 4) &&
                be32(tcp + 4) + 1 == peer.expect) send_tcp(mac, &peer, 0x12, 0, 0);
            continue;
        }
        if (!connected || be16(tcp) != peer.port || !same(ip + 12, peer.ip, 4) ||
            (tcp[13] & 0x17) != 0x10 || be32(tcp + 4) != peer.expect ||
            be32(tcp + 8) != peer.seq + 1 || len < 14 || len > 1024 ||
            !same(data, (const u8 *)"GET /health ", 12) ||
            data[len - 4] != '\r' || data[len - 3] != '\n' ||
            data[len - 2] != '\r' || data[len - 1] != '\n') continue;
        peer.seq++;
        peer.expect += (u32)len;
        send_tcp(mac, &peer, 0x19, (const u8 *)response, sizeof response - 1);
        BOOT_PRINT("netprobe: HTTP response sent\n");
        return;
    }
}

static _Noreturn void serve_pinned(void *arg) {
    if (boot_call(BOOT_CPU_ID, 0, 0) != (i64)(usize)arg) boot_exit(1);
    i64 before = boot_call(BOOT_NET_STATS, BOOT_NET_LOCAL_WAKES, 0);
    BOOT_PRINT("netprobe: running on pinned CPU\n");
    serve(0, true);
    if (arg && (before < 0 || boot_call(BOOT_NET_STATS, BOOT_NET_LOCAL_WAKES, 0) <= before)) {
        BOOT_WARN("netprobe: pinned receive did not wake on its own CPU\n");
        boot_exit(1);
    }
    store(&pinned_done, 1);
    (void)boot_call(BOOT_WAKE_ONE, (usize)&pinned_done, 0);
    for (;;) (void)boot_call(BOOT_WAIT32, (usize)&pinned_done, 1);
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"loan", 5))
        check_tx_loan();
    else if (args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"ap-rx", 6))
        check_ap_rx();
    else if (args->count == 2 && same((const u8 *)args->word[1], (const u8 *)"pinned", 7)) {
        BootCpuInfo info;
        if (boot_call(BOOT_CPU_INFO, (usize)&info, sizeof info)) boot_exit(1);
        u32 cpu = info.online > 1 ? 1 : 0;
        BootThread thread = {.entry = (usize)serve_pinned, .arg = cpu, .cpu = cpu};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) boot_exit(1);
        while (!load(&pinned_done)) (void)boot_call(BOOT_WAIT32, (usize)&pinned_done, 0);
    } else serve(args, false);
    boot_exit(0);
}
