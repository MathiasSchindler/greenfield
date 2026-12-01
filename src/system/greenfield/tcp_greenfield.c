#include "tcp_greenfield.h"
#include "kernel_boot.h"
#include "memory.h"
#include "platform.h"
#include "crypto/siphash.h"
#include "tcp_options.h"
#include "net_ipv6.h"

enum {
#ifdef GREENFIELD_TCP_LARGE_POOLS
    CONNECTIONS = 512, FLOW_SLOTS = 1024, TIME_SETS = 256, TIME_WAYS = 4,
    HANDSHAKES = 64, BUFFERS = 256,
#else
    CONNECTIONS = 48, FLOW_SLOTS = 128, TIME_SETS = 16, TIME_WAYS = 4,
    HANDSHAKES = 8, BUFFERS = 16,
#endif
    RX_BASE = 8192, RX_SIZE = 128 * KiB, MSS = 1460, TX_SIZE = 128 * KiB,
    RX_SHIFT = 2, RX_RANGES = 8, TX_RANGES = 8, AHEAD_MAX = 32 * KiB, AHEAD_POOL = BUFFERS * AHEAD_MAX,
    ETHER = 14, IP = 20, TCP = 20, MIN_MTU4 = 576, MIN_MTU6 = 1280,
    MIN_MSS4 = MIN_MTU4 - IP - TCP, MIN_MSS6 = MIN_MTU6 - NET_IP6 - TCP,
    FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16, MAX_RETRIES = 12
};
enum { FREE, HANDSHAKE, CONNECTING, WAIT_DATA, ESTABLISHED, DEAD };
#define RETRY_NS 200000000ull
#define MAX_RETRY_NS (2 * NET_SECOND)
#define HANDSHAKE_NS (2 * NET_SECOND)
#define ACCEPT_NS (5 * NET_SECOND)
#define LINGER_NS 3000000000ull
#define SLOW_ACK_NS (NET_SECOND / 50)
#define TIME_WAIT_NS (60 * NET_SECOND)
#define PAWS_AGE (24ull * 24 * 60 * 60 * NET_SECOND)
#define STALL_NS (20 * NET_SECOND)

typedef struct Payload {
    bool used;
    u8 rx[RX_SIZE], tx[TX_SIZE], ahead[RX_SIZE / 8];
} Payload;

#ifdef GREENFIELD_TCP_CLOSE_RESERVE
enum { CLOSE_BUFFERS = 8 };
typedef struct CloseBuffer {
    bool used;
    u8 tx[MSS];
} CloseBuffer;
#endif

typedef struct Conn {
    Payload *payload;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    u64 probe_delivered, probe_readable, probe_observed, probe_tx_at;
    u32 probe_tx_seq;
    bool probe_read_drained;
#endif
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    CloseBuffer *retained;
#endif
    u8 mac[6], ip[16], local_ip[16];
    u32 local, remote, window, snd, rcv, state, peer_mss, window_seq, window_ack;
    u32 max_window, path_mss, rx_capacity;
    TcpRange ahead[RX_RANGES], sacked[TX_RANGES];
    u32 recent_ts, last_reordered;
    usize rx_head, rx_len, rx_ahead, tx_head, tx_len, sent, resend, cwnd, ssthresh;
#ifdef GREENFIELD_TCP_DIRECT_RX
    u8 *read_buf;
    usize read_cap, *read_done;
#endif
    const u8 *loan;
    usize loan_at, loan_len;
    u64 retry, linger, accept_deadline, measured_at, last_data_at, srtt, rttvar, rto, next_challenge;
    u64 recent_ts_at, stall_deadline, pace_at;
    u32 measured_end, receive_fin, recover_end;
    u8 flight, retries, dup_acks;
    u8 ahead_count, sack_count, peer_shift;
    bool accepted, ack, eof, closing, finish, fin_sent, outbound, fin_pending;
    bool fast_recovery, fast_pending, mtu_recovery;
    bool scaled, timestamps, sack, ipv6, waiting_payload;
} Conn;

typedef struct TimeWait {
    u64 expires;
    u8 ip[16], local_ip[16];
    u16 local, remote;
    u32 snd, rcv;
    bool ipv6;
} TimeWait;
_Static_assert(sizeof(TimeWait) <= 64, "compact TIME-WAIT entry");

typedef struct TcpStorage {
    Conn connections[CONNECTIONS];
    TimeWait time_wait[TIME_SETS][TIME_WAYS];
    u16 flow[FLOW_SLOTS], free_slots[CONNECTIONS];
} TcpStorage;

#define TCP_POOL_OFFSET ((sizeof(TcpStorage) + VM_GRANULE - 1) & ~(usize)(VM_GRANULE - 1))
#define TCP_POOL_SIZE ((BUFFERS * sizeof(Payload) + VM_GRANULE - 1) & ~(usize)(VM_GRANULE - 1))
_Static_assert(CONNECTIONS <= 65535 && FLOW_SLOTS > CONNECTIONS, "TCP flow index capacity");

struct TcpLoop {
    u8 guest_ip[4];
    u8 mac[6];
    NetIpv6 ipv6;
    u64 lease_end;
    unsigned short listener;
    bool active, listen_on_handshake;
    bool ipv6_enabled, ipv4_enabled;
    bool unavailable;
    u64 reopen_at;
    u64 challenge_period;
    u32 challenges;
    TcpStorage *storage;
    Payload *pool;
    usize pool_committed;
    u8 keys[3][16];
    usize free_count;
    u32 pending_handshakes;
    u32 buffers_used, buffers_peak;
    u32 connections_used, connections_peak;
    u64 connection_full;
    usize ahead_used;
    u64 fast_retransmits, timeout_retransmits, reordered_bytes;
    u64 bad_checksums, backlog_full, payload_full, tx_deferrals, older_acks;
    u64 tx_loan_bytes;
#ifdef GREENFIELD_TCP_DIRECT_RX
    u64 direct_rx_bytes;
#endif
#ifdef GREENFIELD_TCP_FAIR_TX
    usize tx_turn;
    bool tx_more;
#endif
    u64 slow_ack_drained, slow_ack_cwnd, slow_ack_window, slow_ack_recovery;
    u64 slow_ack_tx_busy, slow_ack_runnable;
    u64 reclaimed_closes;
    u64 reclaimed_idle, handshake_timeouts, idle_timeouts;
    u64 resets_sent, resets_received, cookie_accepted;
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    CloseBuffer close_pool[CLOSE_BUFFERS];
    u64 retained_closes, retained_in_use;
#endif
    u32 ephemeral;
    BootNetFrame outgoing[BOOT_NET_BATCH_MAX];
    usize queued;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    u64 tx_wait_at;
    u64 probe_rx_at[BOOT_NET_BATCH_MAX];
#endif
    BootNetFrame receive[BOOT_NET_BATCH_MAX];
    u32 cpu_mask;
};
static TcpLoop default_loop;

TcpLoop *tcp_default_loop(void) { return &default_loop; }

TcpLoop *tcp_loop_create(void) {
    usize size = (sizeof(TcpLoop) + VM_GRANULE - 1) & ~(usize)(VM_GRANULE - 1);
    TcpLoop *loop = vm_reserve(size);
    if (!loop) return 0;
    if (vm_commit(loop, size)) return loop;
    vm_release(loop, size);
    return 0;
}

#define connections (loop->storage->connections)
#ifdef GREENFIELD_TCP_FAIR_TX
enum { TX_TURN = 4 };
#else
enum { TX_TURN = BOOT_NET_BATCH_MAX };
#endif
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
static void release_payload(TcpLoop *loop, Conn *c);

static bool retain_close(TcpLoop *loop) {
    if (loop->retained_in_use == CLOSE_BUFFERS) return false;
    Conn *oldest = 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == ESTABLISHED && c->closing && !c->outbound && c->payload &&
            !c->loan && c->tx_len && c->tx_len <= MSS &&
            (!oldest || c->linger < oldest->linger)) oldest = c;
    }
    if (!oldest) return false;
    for (usize i = 0; i < CLOSE_BUFFERS; i++) {
        CloseBuffer *p = &loop->close_pool[i];
        if (p->used) continue;
        usize first = min_size(oldest->tx_len, TX_SIZE - oldest->tx_head);
        memcpy(p->tx, oldest->payload->tx + oldest->tx_head, first);
        if (first < oldest->tx_len)
            memcpy(p->tx + first, oldest->payload->tx, oldest->tx_len - first);
        oldest->tx_head = 0;
        oldest->retained = p;
        p->used = true;
        loop->retained_closes++;
        loop->retained_in_use++;
        release_payload(loop, oldest);
        return true;
    }
    die("TCP closing-buffer accounting mismatch");
}
#endif

static u32 get16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static u32 get32(const u8 *p) { return get16(p) << 16 | get16(p + 2); }
static void put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void put32(u8 *p, u32 v) { put16(p, v >> 16); put16(p + 2, v); }

static bool ensure_storage(TcpLoop *loop) {
    if (loop->storage) return true;
    if (platform_random_bytes(loop->keys[0], sizeof loop->keys[0]) ||
        platform_random_bytes(loop->keys[1], sizeof loop->keys[1]) ||
        platform_random_bytes(loop->keys[2], sizeof loop->keys[2])) {
        warn("TCP: kernel randomness unavailable");
        return false;
    }
    usize size = TCP_POOL_OFFSET + TCP_POOL_SIZE;
    TcpStorage *p = vm_reserve(size);
    if (!p) { warn("TCP: cannot reserve connection pool"); return false; }
    if (!vm_commit(p, TCP_POOL_OFFSET)) {
        vm_release(p, size);
        warn("TCP: cannot commit connection pool");
        return false;
    }
    loop->storage = p;
    loop->pool = (Payload *)((u8 *)p + TCP_POOL_OFFSET);
    for (usize i = 0; i < CONNECTIONS; i++) loop->storage->free_slots[i] = (u16)(CONNECTIONS - i - 1);
    loop->free_count = CONNECTIONS;
    loop->ephemeral = (u32)siphash24(loop->keys[1], loop->guest_ip, sizeof loop->guest_ip);
    return true;
}

static usize tuple(TcpLoop *loop, u8 out[36], const Conn *c) {
    usize n = c->ipv6 ? 16 : 4;
    memcpy(out, c->ipv6 ? c->local_ip : loop->guest_ip, n);
    memcpy(out + n, c->ip, n);
    put16(out + 2 * n, c->local);
    put16(out + 2 * n + 2, c->remote);
    return 2 * n + 4;
}

static u64 flow_hash(TcpLoop *loop, const Conn *c) {
    u8 bytes[36];
    usize size = tuple(loop, bytes, c);
    return siphash24(loop->keys[0], bytes, size);
}

static bool flow_equal(const Conn *a, const Conn *b) {
    return a->ipv6 == b->ipv6 && a->local == b->local && a->remote == b->remote &&
        !memcmp(a->ip, b->ip, a->ipv6 ? 16 : 4) &&
        (!a->ipv6 || !memcmp(a->local_ip, b->local_ip, 16));
}

static usize flow_slot(TcpLoop *loop, const Conn *c) {
    usize slot = flow_hash(loop, c) % FLOW_SLOTS;
    while (loop->storage->flow[slot] && !flow_equal(&connections[loop->storage->flow[slot] - 1], c))
        slot = (slot + 1) % FLOW_SLOTS;
    return slot;
}

static void flow_remove(TcpLoop *loop, Conn *c) {
    usize hole = flow_slot(loop, c);
    for (usize p = (hole + 1) % FLOW_SLOTS; loop->storage->flow[p]; p = (p + 1) % FLOW_SLOTS) {
        Conn *other = &connections[loop->storage->flow[p] - 1];
        usize home = flow_hash(loop, other) % FLOW_SLOTS;
        if ((hole + FLOW_SLOTS - home) % FLOW_SLOTS >= (p + FLOW_SLOTS - home) % FLOW_SLOTS) continue;
        loop->storage->flow[hole] = loop->storage->flow[p];
        hole = p;
    }
    loop->storage->flow[hole] = 0;
}

static u32 initial_sequence(TcpLoop *loop, const Conn *c, u64 now) {
    u8 bytes[36];
    usize size = tuple(loop, bytes, c);
    return (u32)(now / 4000) + (u32)siphash24(loop->keys[1], bytes, size);
}

static Conn *allocate_conn(TcpLoop *loop) {
    if (!loop->free_count) return 0;
    return &connections[loop->storage->free_slots[--loop->free_count]];
}

static bool claim_payload(TcpLoop *loop, Conn *c) {
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    if (loop->buffers_used == BUFFERS && (c->state != WAIT_DATA || !retain_close(loop))) {
        loop->payload_full++;
        return false;
    }
#endif
    for (usize i = 0; i < BUFFERS; i++) {
        usize end = (i + 1) * sizeof(Payload);
        if (end > loop->pool_committed) {
            end = (end + VM_GRANULE - 1) & ~(usize)(VM_GRANULE - 1);
            if (!vm_commit((u8 *)loop->pool + loop->pool_committed, end - loop->pool_committed)) {
                if (!loop->payload_full) warn("TCP: cannot commit payload pool");
                break;
            }
            loop->pool_committed = end;
        }
        Payload *p = &loop->pool[i];
        if (p->used) continue;
        p->used = true;
        memset(p->ahead, 0, sizeof p->ahead);
        c->payload = p;
        loop->buffers_peak = (u32)max_size(loop->buffers_peak, ++loop->buffers_used);
        return true;
    }
    loop->payload_full++;
    return false;
}

static void release_payload(TcpLoop *loop, Conn *c) {
    if (!c->payload) return;
    c->payload->used = false;
    c->payload = 0;
    loop->ahead_used -= c->rx_ahead;
    c->rx_ahead = 0;
    c->ahead_count = 0;
    loop->buffers_used--;
}

static void release_buffers(TcpLoop *loop, Conn *c) {
    release_payload(loop, c);
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    if (c->retained) {
        c->retained->used = false;
        c->retained = 0;
        loop->retained_in_use--;
    }
#endif
}

static void claim_conn(TcpLoop *loop, Conn *c, u32 state) {
    c->state = state;
    usize slot = flow_slot(loop, c);
    if (loop->storage->flow[slot]) die("TCP flow already registered");
    loop->storage->flow[slot] = (u16)(c - connections + 1);
    if (state == HANDSHAKE) loop->pending_handshakes++;
    loop->connections_used++;
    loop->connections_peak = (u32)max_size(loop->connections_peak, loop->connections_used);
}

static void free_conn(TcpLoop *loop, Conn *c) {
    if (c->state == FREE) return;
    if (c->state == HANDSHAKE) loop->pending_handshakes--;
    if (c->state != DEAD) flow_remove(loop, c);
    release_buffers(loop, c);
    if (c->outbound && c->local) net_unbind(BOOT_NET_TCP, c->local);
    c->state = FREE;
    loop->storage->free_slots[loop->free_count++] = (u16)(c - connections);
    loop->connections_used--;
}

static void retain_time_wait(TcpLoop *loop, const Conn *c, u64 now);

static Conn *reclaim_closed_slot(TcpLoop *loop) {
    Conn *oldest = 0;
    // The application, response data, and local FIN are all done; only the peer FIN is missing.
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == ESTABLISHED && c->closing && !c->outbound && !c->payload &&
            !c->tx_len && c->fin_sent && !c->flight && !c->ack &&
            (!oldest || c->linger < oldest->linger)) oldest = c;
    }
    if (oldest) {
        retain_time_wait(loop, oldest, time_ns());
        free_conn(loop, oldest);
        loop->reclaimed_closes++;
    }
    return oldest;
}

static u32 sum16(u32 sum, const u8 *p, usize n) {
    for (; n >= 2; n -= 2, p += 2) sum += get16(p);
    if (n) sum += (u32)p[0] << 8;
    return sum;
}

static u32 checksum(u32 sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return sum ^ 0xffffu;
}

static void copy_owned_tx(u8 *dst, const Conn *c, usize offset, usize n) {
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    if (c->retained) {
        memcpy(dst, c->retained->tx + c->tx_head + offset, n);
        return;
    }
#endif
    usize start = (c->tx_head + offset) % TX_SIZE, first = min_size(n, TX_SIZE - start);
    memcpy(dst, c->payload->tx + start, first);
    if (first < n) memcpy(dst + first, c->payload->tx, n - first);
}

#ifdef GREENFIELD_DOCS_BENCH_TRACE
BootNetLatency tcp_tx_wait_latency, tcp_probe_device_latency;
#endif

static bool flush_packets(TcpLoop *loop) {
    if (!loop->queued) return true;
    i64 n = boot_call(BOOT_NET_BATCH, (usize)loop->outgoing, loop->queued);
    if (n < 0 || (usize)n > loop->queued) {
        tcp_loop_transport_error(loop, n);
        return false;
    }
    loop->queued -= (usize)n;
    if (loop->queued) loop->tx_deferrals++;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    for (usize i = 0; i < (usize)n; i++)
        if (loop->probe_rx_at[i] && loop->outgoing[i].device_ns >= loop->probe_rx_at[i])
            boot_net_latency_record(&tcp_probe_device_latency, loop->outgoing[i].device_ns - loop->probe_rx_at[i]);
    if (n && loop->queued) memmove(loop->probe_rx_at, loop->probe_rx_at + (usize)n, loop->queued * sizeof *loop->probe_rx_at);
    if (n && loop->tx_wait_at) {
        boot_net_latency_record(&tcp_tx_wait_latency, time_ns() - loop->tx_wait_at);
        loop->tx_wait_at = 0;
    }
    if (loop->queued && !loop->tx_wait_at) loop->tx_wait_at = time_ns();
#endif
    if (n && loop->queued) memmove(loop->outgoing, loop->outgoing + (usize)n, loop->queued * sizeof *loop->outgoing);
    return loop->queued == 0;
}

static usize write_options(const Conn *c, u8 *p, u8 flags, usize data_len) {
    usize n = 0;
    if (flags & SYN) {
        p[n++] = 2; p[n++] = 4;
        put16(p + n, c->ipv6 ? MSS - (NET_IP6 - IP) : MSS); n += 2;
        if (c->sack) { p[n++] = 4; p[n++] = 2; }
        if (c->scaled) { p[n++] = 3; p[n++] = 3; p[n++] = RX_SHIFT; }
    }
    if (c->timestamps) {
        p[n++] = 8; p[n++] = 10;
        put32(p + n, (u32)(time_ns() / 1000000)); n += 4;
        put32(p + n, c->recent_ts); n += 4;
    }
    if (c->sack && c->ahead_count && !data_len && !(flags & (SYN | RST))) {
        u8 count = (u8)min_size(c->ahead_count, c->timestamps ? 3 : 4), newest = 0;
        p[n++] = 5; p[n++] = (u8)(2 + 8 * count);
        for (u8 i = 0; i < c->ahead_count; i++)
            if (c->last_reordered - c->ahead[i].left < c->ahead[i].right - c->ahead[i].left)
                newest = i;
        for (u8 i = 0; i < count; i++) {
            u8 index = i == 0 ? newest : i - 1 < newest ? (u8)(i - 1) : i;
            put32(p + n, c->ahead[index].left);
            put32(p + n + 4, c->ahead[index].right);
            n += 8;
        }
    }
    while (n % 4) p[n++] = 0;
    return n;
}

static bool segment(TcpLoop *loop, Conn *c, u32 seq, u8 flags, usize offset, usize n) {
    if (loop->unavailable) return false;
    if (loop->queued == BOOT_NET_BATCH_MAX && !flush_packets(loop)) return false;
    BootNetFrame *packet = &loop->outgoing[loop->queued];
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    loop->probe_rx_at[loop->queued] = 0;
    packet->delivered_ns = 0;
    if (n && c->probe_tx_at && (u32)(c->probe_tx_seq - seq) < n) {
        loop->probe_rx_at[loop->queued] = c->probe_tx_at;
        packet->delivered_ns = 1;
        c->probe_tx_at = 0;
    }
#endif
    u8 *frame = packet->bytes;
    packet->tail_len = 0;
    usize ip_size = c->ipv6 ? NET_IP6 : IP;
    u8 *ip = frame + ETHER, *tcp = ip + ip_size;
    memset(frame, 0, ETHER + ip_size + TCP);
    usize header = TCP + write_options(c, tcp + TCP, flags, n);
    memcpy(frame, c->mac, 6);
    memcpy(frame + 6, loop->mac, 6);
    if (c->ipv6) {
        put16(frame + 12, NET_IPV6);
        ip[0] = 0x60;
        put16(ip + 4, (u32)(header + n));
        ip[6] = 6; ip[7] = 64;
        memcpy(ip + 8, c->local_ip, 16);
        memcpy(ip + 24, c->ip, 16);
    } else {
        put16(frame + 12, 0x0800);
        ip[0] = 0x45;
        put16(ip + 2, (u32)(IP + header + n));
        put16(ip + 6, 0x4000);
        ip[8] = 64; ip[9] = 6;
        memcpy(ip + 12, loop->guest_ip, 4);
        memcpy(ip + 16, c->ip, 4);
        put16(ip + 10, checksum(sum16(0, ip, IP)));
    }
    put16(tcp, c->local);
    put16(tcp + 2, c->remote);
    put32(tcp + 4, seq);
    put32(tcp + 8, c->rcv);
    tcp[12] = (u8)(header / 4 << 4);
    tcp[13] = flags;
    u32 window = c->rx_capacity ? c->rx_capacity : RX_BASE;
    window = c->closing ? window : window - (u32)c->rx_len;
    put16(tcp + 14, flags & SYN ? (u32)min_size(window, 65535) : window >> (c->scaled ? RX_SHIFT : 0));
    if (n) {
        usize owned = c->loan ? (offset < c->loan_at ? min_size(n, c->loan_at - offset) : 0) : n;
        if (owned) copy_owned_tx(tcp + header, c, offset, owned);
        if (owned < n) {
            packet->tail = c->loan + (offset + owned - c->loan_at);
            packet->tail_len = (u32)(n - owned);
        }
    }
    usize buffered = header + n - packet->tail_len;
    u32 pseudo = c->ipv6 ? net_ipv6_sum(ip, 6, header + n) : sum16(6 + (u32)(header + n), ip + 12, 8);
    u32 sum = sum16(pseudo, tcp, buffered);
    if (packet->tail_len) {
        const u8 *p = packet->tail;
        usize len = packet->tail_len;
        if (buffered & 1) { sum += *p++; len--; }
        sum = sum16(sum, p, len);
    }
    put16(tcp + 16, checksum(sum));
    packet->len = (u32)(ETHER + ip_size + header + n);
    if (flags & RST) loop->resets_sent++;
    loop->queued++;
    return true;
}

static Conn *reclaim_idle_slot(TcpLoop *loop) {
    Conn *oldest = 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == WAIT_DATA && !c->closing && !c->waiting_payload &&
            (!oldest || c->accept_deadline < oldest->accept_deadline)) oldest = c;
    }
    if (!oldest || !segment(loop, oldest, oldest->snd, RST | ACK, 0, 0)) return 0;
    free_conn(loop, oldest);
    loop->reclaimed_idle++;
    return oldest;
}

static bool expire_unaccepted(TcpLoop *loop, Conn *c, u64 now) {
    if (c->accepted || now < c->accept_deadline) return false;
    if (c->state == HANDSHAKE) loop->handshake_timeouts++;
    if (c->state == WAIT_DATA && !c->closing) {
        loop->idle_timeouts++;
        if (!c->waiting_payload && !segment(loop, c, c->snd, RST | ACK, 0, 0) && loop->unavailable) return true;
    }
    free_conn(loop, c);
    return true;
}

static TimeWait *time_wait_lookup(TcpLoop *loop, const Conn *c, u64 now) {
    TimeWait *set = loop->storage->time_wait[flow_hash(loop, c) % TIME_SETS];
    for (usize i = 0; i < TIME_WAYS; i++) {
        TimeWait *entry = &set[i];
        if (entry->expires > now && entry->local == c->local && entry->remote == c->remote &&
            entry->ipv6 == c->ipv6 && !memcmp(entry->ip, c->ip, c->ipv6 ? 16 : 4) &&
            (!c->ipv6 || !memcmp(entry->local_ip, c->local_ip, 16))) return entry;
    }
    return 0;
}

static void retain_time_wait(TcpLoop *loop, const Conn *c, u64 now) {
    if (c->outbound) return;
    TimeWait *set = loop->storage->time_wait[flow_hash(loop, c) % TIME_SETS];
    TimeWait *entry = set;
    for (usize i = 1; i < TIME_WAYS; i++)
        if (set[i].expires < entry->expires) entry = &set[i];
    *entry = (TimeWait){.expires = now + TIME_WAIT_NS, .local = (u16)c->local, .remote = (u16)c->remote,
                        .snd = c->snd, .rcv = c->rcv, .ipv6 = c->ipv6};
    memcpy(entry->ip, c->ip, 16);
    memcpy(entry->local_ip, c->local_ip, 16);
}

static bool seq_before(u32 a, u32 b) { return (a - b) >= (1u << 31); }

static u32 min_mss(const Conn *c) { return c->ipv6 ? MIN_MSS6 : MIN_MSS4; }

static u32 tcp_ip_header(const Conn *c) {
    return (c->ipv6 ? NET_IP6 : IP) + TCP + (c->timestamps ? 12u : 0u);
}

static u32 min_payload(const Conn *c) {
    return (c->ipv6 ? MIN_MTU6 : MIN_MTU4) - tcp_ip_header(c);
}

static void init_sender(Conn *c, u32 mss) {
    /* MSS offers exclude TCP options; all sender limits count actual payload. */
    c->peer_mss = (u32)min_size(max_size(mss, min_mss(c)) - (c->timestamps ? 12u : 0u),
                               1500 - tcp_ip_header(c));
    c->path_mss = c->peer_mss;
    c->cwnd = 2 * c->peer_mss;
    c->ssthresh = TX_SIZE;
    c->rto = RETRY_NS;
    c->rx_capacity = c->scaled ? RX_SIZE : RX_BASE;
}

static void negotiate(Conn *c, const TcpOptions *o, u64 now) {
    c->scaled = o->scale != TCP_NO_SCALE;
    c->peer_shift = c->scaled ? o->scale : 0;
    c->sack = o->sack;
    c->timestamps = o->timestamps;
    c->recent_ts = o->timestamp;
    c->recent_ts_at = now;
    init_sender(c, o->mss);
}

static void shrink_path(Conn *c, u32 mss) {
    mss = (u32)max_size(mss, min_payload(c));
    if (mss >= c->path_mss) return;
    c->path_mss = mss;
    c->resend = 0;
    c->mtu_recovery = true;
    c->fast_pending = c->fast_recovery = false;
    c->dup_acks = 0;
}

static void icmp(TcpLoop *loop, u8 *frame, usize len) {
    u8 *p = frame + ETHER + IP;
    if (len < 8) return;
    if (p[0] == 8) { net_answer_echo(frame, ETHER + IP, len, loop->mac); return; }
    if (p[0] != 3 || p[1] != 4 || len < 8 + IP + 8 || checksum(sum16(0, p, len)))
        return;
    const u8 *quoted = p + 8;
    const u8 *tcp = quoted + IP;
    u32 mtu = get16(p + 6), original = get16(quoted + 2);
    if (quoted[0] != 0x45 || quoted[9] != 6 || get16(quoted + 6) != 0x4000 ||
        checksum(sum16(0, quoted, IP)) || memcmp(quoted + 12, loop->guest_ip, 4) ||
        mtu >= original || original > IP + TCP + MSS) return;
    if (!mtu) mtu = original > 1280 ? 1280 : MIN_MTU4;
    if (mtu < MIN_MTU4 || mtu >= original) return;
    u32 local = get16(tcp), remote = get16(tcp + 2), seq = get32(tcp + 4);
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        u32 header = tcp_ip_header(c);
        if (mtu <= header || original <= header) continue;
        u32 offset = seq - c->snd, payload_size = original - header;
        if (c->ipv6 || c->state != ESTABLISHED || c->flight != PSH || offset >= c->sent ||
            payload_size > c->sent - offset || local != c->local || remote != c->remote ||
            memcmp(c->ip, quoted + 16, 4)) continue;
        if (mtu - header < c->path_mss) shrink_path(c, mtu - header);
        return;
    }
}

static void ack_data(TcpLoop *loop, Conn *c, u32 ack, usize progress, u64 now) {
    if (progress == c->sent && progress <= c->path_mss && c->last_data_at &&
        now - c->last_data_at >= SLOW_ACK_NS) {
        if (c->tx_len == c->sent) loop->slow_ack_drained++;
        else if (c->mtu_recovery || c->retries || c->fast_recovery) loop->slow_ack_recovery++;
        else if (c->window <= c->sent && c->window <= c->cwnd) loop->slow_ack_window++;
        else if (c->cwnd <= c->sent) loop->slow_ack_cwnd++;
        else if (loop->queued) loop->slow_ack_tx_busy++;
        else loop->slow_ack_runnable++;
    }
    if (c->measured_at && !seq_before(ack, c->measured_end)) {
        u64 sample = max_size(now - c->measured_at, NET_SECOND / 1000);
        if (!c->srtt) {
            c->srtt = sample;
            c->rttvar = sample / 2;
        } else {
            u64 diff = c->srtt > sample ? c->srtt - sample : sample - c->srtt;
            c->rttvar = (3 * c->rttvar + diff) / 4;
            c->srtt = (7 * c->srtt + sample) / 8;
        }
        c->rto = min_size(MAX_RETRY_NS, max_size(RETRY_NS, c->srtt + 4 * c->rttvar));
        c->measured_at = 0;
    }
    usize mss = c->peer_mss;
    usize gain = c->cwnd < c->ssthresh ? min_size(progress, mss) :
                 max_size(1, mss * min_size(progress, mss) / c->cwnd);
    c->cwnd = min_size(TX_SIZE, c->cwnd + gain);
    if (c->loan) {
        if (progress <= c->loan_at) c->loan_at -= progress;
        else {
            usize released = progress - c->loan_at;
            c->loan_len -= released;
            c->loan = c->loan_len ? c->loan + released : 0;
            c->loan_at = 0;
        }
    }
    c->tx_head = (c->tx_head + progress) % TX_SIZE;
    c->tx_len -= progress;
    c->resend = c->resend > progress ? c->resend - progress : 0;
}

static void closed(TcpLoop *loop, Conn *c) {
    c->loan = 0;
    c->loan_len = 0;
    if (c->accepted && !c->closing) {
        if (c->state != DEAD) flow_remove(loop, c);
        c->state = DEAD;
        if (!c->rx_len) release_payload(loop, c);
    } else free_conn(loop, c);
}

bool tcp_loop_available(TcpLoop *loop) { return !loop->unavailable; }

void tcp_loop_transport_error(TcpLoop *loop, i64 status) {
    if (loop->unavailable) return;
    if (loop->lease_end && loop->lease_end != (u64)-1 && time_ns() >= loop->lease_end)
        warn("network: IPv4 lease expired; renew or reacquire it");
    else if (status == BOOT_NET_LINK_CHANGED)
        warn("network: link changed; waiting for IPv4 configuration");
    else warn("network: Ethernet I/O failed; attempting to reopen listener");
    loop->unavailable = true;
    loop->reopen_at = time_ns() + NET_SECOND / 4;
    loop->queued = 0;
    for (usize i = 0; loop->storage && i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state != FREE) closed(loop, c);
    }
}

static bool bind_listener(TcpLoop *loop, unsigned short port) {
    if (!loop->cpu_mask) return net_bind(BOOT_NET_TCP, port, true);
    i64 status = boot_call(BOOT_NET_BIND_SHARED, port, loop->cpu_mask);
    if (status) warn("TCP: cannot join shared listener");
    return !status;
}

static bool reopen_listener(TcpLoop *loop, u64 now) {
    if (!loop->listener || now < loop->reopen_at) return false;
    loop->reopen_at = now + NET_SECOND;
    Net net;
    if (!net_open(&net, false) || !bind_listener(loop, loop->listener)) return false;
    if (get32(loop->guest_ip) != net.config.address) memset(loop->storage->time_wait, 0, sizeof loop->storage->time_wait);
    put32(loop->guest_ip, net.config.address);
    memcpy(loop->mac, net.mac, sizeof loop->mac);
    if (loop->ipv6_enabled) net_ipv6_init(&loop->ipv6, loop->mac, now);
    loop->lease_end = net.config.expires;
    loop->ipv4_enabled = net.config.address && now < loop->lease_end;
    loop->unavailable = false;
    warn("network: TCP listener reopened");
    return true;
}

static Conn peer_conn(const u8 *frame, u32 local, u32 remote, bool v6) {
    Conn c = {.local = local, .remote = remote, .ipv6 = v6};
    memcpy(c.mac, frame + 6, 6);
    memcpy(c.ip, frame + ETHER + (v6 ? 8 : 12), v6 ? 16 : 4);
    if (v6) memcpy(c.local_ip, frame + ETHER + 24, 16);
    return c;
}

static Conn *reserve_inbound(TcpLoop *loop) {
    if (!loop->free_count) (void)reclaim_closed_slot(loop);
    if (!loop->free_count) (void)reclaim_idle_slot(loop);
    if (loop->unavailable || !loop->free_count) { loop->connection_full++; return 0; }
    return allocate_conn(loop);
}

static const u16 cookie_mss[2][8] = {
    {MIN_MSS4, 768, 1024, 1200, 1280, 1360, 1440, MSS},
    {MIN_MSS6, 1240, 1280, 1320, 1360, 1400, 1420, 1440},
};
#define COOKIE_BUCKET (16 * NET_SECOND)

static u32 cookie(TcpLoop *loop, const Conn *c, u32 isn, u8 state, u64 bucket) {
    u8 bytes[45];
    usize n = tuple(loop, bytes, c);
    put32(bytes + n, isn);
    put32(bytes + n + 4, (u32)bucket);
    bytes[n + 8] = state;
    return ((u32)siphash24(loop->keys[2], bytes, n + 9) & 0xffffff00u) | state;
}

static bool consume_cookie(TcpLoop *loop, Conn *c, u32 seq, u32 ack, u64 now) {
    u32 value = ack - 1;
    u8 state = (u8)value;
    u64 bucket = now / COOKIE_BUCKET;
    if (value != cookie(loop, c, seq - 1, state, bucket) &&
        (!bucket || value != cookie(loop, c, seq - 1, state, bucket - 1))) return false;
    u8 scale = (state >> 3) & 15;
    c->scaled = scale != TCP_NO_SCALE;
    c->peer_shift = c->scaled ? scale : 0;
    c->sack = (state & 128) != 0;
    init_sender(c, cookie_mss[c->ipv6][state & 7]);
    c->snd = ack;
    c->rcv = seq;
    c->window_seq = seq;
    c->window_ack = ack;
    c->accept_deadline = now + ACCEPT_NS;
    return true;
}

static bool in_window(const Conn *c, u32 seq) {
    usize window = c->closing ? c->rx_capacity : c->rx_capacity - c->rx_len;
    if (c->scaled) window &= ~((1u << RX_SHIFT) - 1);
    return seq == c->rcv || seq - c->rcv < window;
}

static void ipv6_too_big(TcpLoop *loop, const u8 *ip, const u8 *icmp, usize n, u64 now) {
    if (n < 8 + NET_IP6 + 8 || icmp[0] != 2 || icmp[1] ||
        !net_ipv6_local(&loop->ipv6, ip + 24, now) || !net_ipv6_unicast(ip + 8) ||
        checksum(sum16(net_ipv6_sum(ip, 58, n), icmp, n))) return;
    const u8 *quoted = icmp + 8, *tcp = quoted + NET_IP6;
    u32 mtu = get32(icmp + 4), total = NET_IP6 + get16(quoted + 4);
    if (quoted[0] >> 4 != 6 || quoted[6] != 6 || mtu >= total || total > 1500) return;
    Conn peer = {.ipv6 = true, .local = get16(tcp), .remote = get16(tcp + 2)};
    memcpy(peer.local_ip, quoted + 8, 16);
    memcpy(peer.ip, quoted + 24, 16);
    u16 slot = loop->storage->flow[flow_slot(loop, &peer)];
    if (!slot) return;
    Conn *c = &connections[slot - 1];
    u32 offset = get32(tcp + 4) - c->snd;
    u32 header = tcp_ip_header(c);
    mtu = (u32)max_size(mtu, MIN_MTU6);
    if (total <= header || mtu >= total || c->state != ESTABLISHED || c->flight != PSH ||
        offset >= c->sent || total - header > c->sent - offset) return;
    if (mtu - header < c->path_mss) shrink_path(c, mtu - header);
}

static void challenge_ack(TcpLoop *loop, Conn *c, u64 now) {
    if (now < c->next_challenge) return;
    if (now >= loop->challenge_period) { loop->challenge_period = now + NET_SECOND; loop->challenges = 0; }
    if (loop->challenges >= 32) return;
    c->next_challenge = now + NET_SECOND / 4;
    loop->challenges++;
    (void)segment(loop, c, c->snd + (u32)c->sent, ACK, 0, 0);
}

static bool rx_marked(const Payload *p, usize i) { return p->ahead[i / 8] & (1u << (i % 8)); }

static bool add_range(TcpRange *ranges, u8 *count, u8 cap, u32 left, u32 right) {
    u8 begin = 0, end;
    while (begin < *count && seq_before(ranges[begin].right, left)) begin++;
    end = begin;
    while (end < *count && !seq_before(right, ranges[end].left)) {
        if (seq_before(ranges[end].left, left)) left = ranges[end].left;
        if (seq_before(right, ranges[end].right)) right = ranges[end].right;
        end++;
    }
    if (begin == end && *count == cap) return false;
    memmove(ranges + begin + 1, ranges + end, (*count - (usize)end) * sizeof *ranges);
    ranges[begin] = (TcpRange){left, right};
    *count = (u8)(*count + 1 - (end - begin));
    return true;
}

static void trim_ranges(TcpRange *ranges, u8 *count, u32 before) {
    u8 i = 0;
    while (i < *count && !seq_before(before, ranges[i].right)) i++;
    if (i) {
        *count -= i;
        memmove(ranges, ranges + i, *count * sizeof *ranges);
    }
    if (*count && seq_before(ranges[0].left, before)) ranges[0].left = before;
}

static void remember_sack(Conn *c, const TcpOptions *o) {
    if (!c->sack) return;
    trim_ranges(c->sacked, &c->sack_count, c->snd);
    for (u8 i = 0; i < o->count; i++) {
        u32 left = o->blocks[i].left - c->snd, right = o->blocks[i].right - c->snd;
        if (!left || left >= right || right > c->sent) continue;
        (void)add_range(c->sacked, &c->sack_count, TX_RANGES, o->blocks[i].left, o->blocks[i].right);
    }
}

static usize sack_hole(const Conn *c, usize start, usize *len) {
    usize end = start + *len;
    for (u8 i = 0; i < c->sack_count; i++) {
        usize left = c->sacked[i].left - c->snd, right = c->sacked[i].right - c->snd;
        if (right <= start) continue;
        if (left > start) { end = min_size(end, left); break; }
        start = right;
        if (start >= end) break;
    }
    *len = end > start ? end - start : 0;
    return start;
}

static void receive_data(TcpLoop *loop, Conn *c, u32 seq, const u8 *data, usize n, bool fin, usize window) {
    c->ack = true;
    if (c->eof) return;
    u32 overlap = c->rcv - seq;
    if (overlap && overlap < (1u << 31)) {
        if (overlap > n) return;
        data += overlap;
        n -= overlap;
        seq = c->rcv;
    }
    usize offset = seq - c->rcv;
    if (offset >= window) return;
    if (c->closing) {
        if (!offset) {
            c->rcv += (u32)min_size(n, window);
            if (fin && n < window) { c->rcv++; c->eof = true; }
        }
        return;
    }
    if (fin && n < window - offset && !c->fin_pending) {
        c->receive_fin = seq + (u32)n;
        c->fin_pending = true;
    }
    if (c->fin_pending) {
        window = min_size(window, c->receive_fin - c->rcv);
        usize tail = (c->rx_head + c->rx_len) % RX_SIZE;
        /* Discard buffered data beyond the first admitted FIN. */
        while (c->ahead_count && seq_before(c->receive_fin, c->ahead[c->ahead_count - 1].right)) {
            TcpRange *last = &c->ahead[c->ahead_count - 1];
            u32 first = seq_before(last->left, c->receive_fin) ? c->receive_fin : last->left;
            for (u32 at = first; at != last->right; at++) {
                usize i = (tail + (u32)(at - c->rcv)) % RX_SIZE;
                c->payload->ahead[i / 8] &= (u8)~(1u << (i % 8));
                c->rx_ahead--; loop->ahead_used--;
            }
            if (first == last->left) c->ahead_count--;
            else last->right = first;
        }
    }
    if (offset > window) return;
    usize count = min_size(n, window - offset), tail = (c->rx_head + c->rx_len) % RX_SIZE;
    Payload *p = c->payload;
    if (offset) {
        if (!count || count > AHEAD_MAX - c->rx_ahead || count > AHEAD_POOL - loop->ahead_used ||
            !add_range(c->ahead, &c->ahead_count, RX_RANGES, seq, seq + (u32)count)) return;
        c->last_reordered = seq;
        for (usize j = 0; j < count; j++) {
            usize i = (tail + offset + j) % RX_SIZE;
            if (rx_marked(p, i)) continue;
            p->rx[i] = data[j];
            p->ahead[i / 8] |= (u8)(1u << (i % 8));
            c->rx_ahead++;
            loop->ahead_used++;
            loop->reordered_bytes++;
        }
        /* Don't coalesce all duplicate ACKs into one when a batch spans a gap. */
        c->ack = !segment(loop, c, c->snd + (u32)c->sent, ACK, 0, 0);
        return;
    }
#ifdef GREENFIELD_TCP_DIRECT_RX
    bool direct = count && c->read_done && !*c->read_done && !c->rx_len &&
                  !c->rx_ahead && count <= c->read_cap;
    if (direct) {
        memcpy(c->read_buf, data, count);
        *c->read_done = count;
        loop->direct_rx_bytes += count;
    } else
#endif
    if (!c->rx_ahead) {
        usize first = min_size(count, RX_SIZE - tail);
        memcpy(p->rx + tail, data, first);
        memcpy(p->rx, data + first, count - first);
    } else {
        /* Preserve the first copy of bytes already buffered across the gap. */
        for (usize j = 0; j < count; j++) {
            usize i = (tail + j) % RX_SIZE;
            if (!rx_marked(p, i)) p->rx[i] = data[j];
            else {
                p->ahead[i / 8] &= (u8)~(1u << (i % 8));
                c->rx_ahead--;
                loop->ahead_used--;
            }
        }
        for (; c->rx_ahead && count < window; count++) {
            usize i = (tail + count) % RX_SIZE;
            if (!rx_marked(p, i)) break;
            p->ahead[i / 8] &= (u8)~(1u << (i % 8));
            c->rx_ahead--;
            loop->ahead_used--;
        }
    }
#ifdef GREENFIELD_TCP_DIRECT_RX
    if (!direct)
#endif
        c->rx_len += count;
    c->rcv += (u32)count;
    if (c->ahead_count) trim_ranges(c->ahead, &c->ahead_count, c->rcv);
    if (c->fin_pending && c->rcv == c->receive_fin) {
        c->fin_pending = false;
        c->eof = true;
        c->rcv++;
    }
}

static void incoming(TcpLoop *loop, u8 *packet, usize len, u64 delivered, u64 observed) {
#ifndef GREENFIELD_DOCS_BENCH_TRACE
    (void)delivered;
    (void)observed;
#endif
    if (len < ETHER) return;
    u32 type = get16(packet + 12);
    if (type == 0x0806) { (void)net_answer_arp(packet, len, loop->mac, get32(loop->guest_ip)); return; }
    bool v6 = type == NET_IPV6;
    usize ip_size = v6 ? NET_IP6 : IP, payload;
    if ((v6 ? !loop->ipv6_enabled : type != 0x0800 || !loop->ipv4_enabled) || len < ETHER + ip_size) return;
    const u8 *ip = packet + ETHER, *tcp = ip + ip_size;
    u64 now = time_ns();
    u32 pseudo;
    if (v6) {
        payload = get16(ip + 4);
        if (ip[0] >> 4 != 6 || payload > len - ETHER - NET_IP6) return;
        if (ip[6] == 58) {
            if (!net_ipv6_control(&loop->ipv6, packet, len, now)) ipv6_too_big(loop, ip, tcp, payload, now);
            return;
        }
        if (ip[6] != 6 || !net_ipv6_unicast(ip + 8) || !net_ipv6_local(&loop->ipv6, ip + 24, now)) return;
        pseudo = net_ipv6_sum(ip, 6, payload);
    } else {
        usize total = get16(ip + 2);
        if (ip[0] != 0x45 || total < IP || total > len - ETHER ||
            (get16(ip + 6) & 0x3fffu) || memcmp(ip + 16, loop->guest_ip, 4)) return;
        if (checksum(sum16(0, ip, IP))) { loop->bad_checksums++; return; }
        if (ip[9] == 1) { icmp(loop, packet, total - IP); return; }
        if (ip[9] != 6 || !ip[12] || ip[12] >= 224) return;
        payload = total - IP;
        pseudo = sum16(6 + (u32)payload, ip + 12, 8);
    }
    if (payload < TCP || memcmp(packet, loop->mac, 6)) return;
    if (checksum(sum16(pseudo, tcp, payload))) {
        loop->bad_checksums++;
        return;
    }
    usize header = (usize)(tcp[12] >> 4) * 4;
    if (header < TCP || header > payload) return;
    const u8 *data = tcp + header;
    TcpOptions options;
    if (!tcp_options_parse(tcp + TCP, header - TCP, &options)) return;
    usize n = payload - header;
    u8 flags = tcp[13];
    u32 port = get16(tcp), local = get16(tcp + 2), seq = get32(tcp + 4), ack = get32(tcp + 8);
    if (!port) return;
    Conn peer = peer_conn(packet, local, port, v6);
    u16 entry = loop->storage->flow[flow_slot(loop, &peer)];
    Conn *c = entry ? &connections[entry - 1] : 0;
    if (!c && loop->listener == local) {
        TimeWait *wait = time_wait_lookup(loop, &peer, now);
        if (wait) {
            if ((flags & (FIN | ACK | SYN | RST)) == (FIN | ACK) && seq + (u32)n + 1 == wait->rcv) {
                peer.rcv = wait->rcv;
                (void)segment(loop, &peer, wait->snd, ACK, 0, 0);
            }
            return;
        }
    }

    if ((flags & (SYN | ACK | FIN | RST)) == SYN) {
        if (c) {
            if (c->state == ESTABLISHED && in_window(c, seq)) challenge_ack(loop, c, now);
            return;
        }
        if (!loop->listener || local != loop->listener) return;
        if (loop->pending_handshakes < HANDSHAKES) c = reserve_inbound(loop);
        if (!c) {
            loop->backlog_full++;
            u8 state = 0;
            while (state < 7 && cookie_mss[v6][state + 1] <= options.mss) state++;
            state |= (u8)(options.scale << 3);
            if (options.sack) state |= 128;
            peer.scaled = options.scale != TCP_NO_SCALE;
            peer.sack = options.sack;
            peer.rx_capacity = peer.scaled ? RX_SIZE : RX_BASE;
            peer.rcv = seq + 1;
            (void)segment(loop, &peer, cookie(loop, &peer, seq, state, now / COOKIE_BUCKET), SYN | ACK, 0, 0);
            return;
        }
        *c = peer;
        c->snd = initial_sequence(loop, c, now);
        c->rcv = seq + 1;
        c->window = c->max_window = get16(tcp + 14);
        negotiate(c, &options, now);
        c->accept_deadline = now + HANDSHAKE_NS;
        claim_conn(loop, c, HANDSHAKE);
        c->flight = SYN;
        return;
    }
    if (!c) {
        if (!loop->listener || local != loop->listener || (flags & (ACK | SYN | RST)) != ACK) return;
        if (!consume_cookie(loop, &peer, seq, ack, now)) return;
        c = reserve_inbound(loop);
        if (!c) return;
        *c = peer;
        c->window = c->max_window = get16(tcp + 14) << c->peer_shift;
        claim_conn(loop, c, WAIT_DATA);
        loop->cookie_accepted++;
    }
    if (!c->accepted && expire_unaccepted(loop, c, now)) return;
    if (c->state == CONNECTING) {
        if (!c->retries || ack != c->snd + 1) return;
        if ((flags & (RST | ACK)) == (RST | ACK)) { loop->resets_received++; closed(loop, c); return; }
        if ((flags & (SYN | ACK | FIN)) != (SYN | ACK)) return;
        c->snd = ack;
        c->rcv = seq + 1;
        c->window = c->max_window = get16(tcp + 14);
        c->window_seq = seq;
        c->window_ack = ack;
        negotiate(c, &options, now);
        c->state = ESTABLISHED;
        c->flight = 0;
        c->sent = 0;
        c->ack = true;
        return;
    }
    if (flags & SYN) {
        if (c->outbound && (flags & (SYN | ACK | RST)) == (SYN | ACK) && seq + 1 == c->rcv)
            c->ack = true;
        else if (c->state == ESTABLISHED && in_window(c, seq)) challenge_ack(loop, c, now);
        return;
    }
    if (flags & RST) {
        if (seq == c->rcv) { loop->resets_received++; closed(loop, c); }
        else if (c->state == ESTABLISHED && in_window(c, seq)) challenge_ack(loop, c, now);
        return;
    }
    if (!(flags & ACK)) return;
    if (c->timestamps && (!options.timestamps ||
        (now - c->recent_ts_at < PAWS_AGE && seq_before(options.timestamp, c->recent_ts)))) {
        if (c->state == ESTABLISHED && in_window(c, seq)) challenge_ack(loop, c, now);
        return;
    }

    if (c->state == HANDSHAKE) {
        if (seq != c->rcv || !c->sent || ack != c->snd + 1) return;
        c->window_seq = seq;
        c->window_ack = ack;
    }

    usize window = c->closing ? c->rx_capacity : c->rx_capacity - c->rx_len;
    if (c->scaled) window &= ~((1u << RX_SHIFT) - 1);
    usize occupied = n + ((flags & FIN) != 0);
    u32 overlap = c->rcv - seq;
    bool acceptable = seq == c->rcv || (window && seq - c->rcv < window) ||
                      (window && occupied && overlap < occupied);
    if (!acceptable || (!window && occupied)) {
        c->ack = true;
        return;
    }
    u32 progress = ack - c->snd;
    bool older_ack = progress > c->sent && c->snd - ack <= c->max_window;
    if (older_ack) {
        /* A delayed ACK must not update send state, but it can carry new data. */
        loop->older_acks++;
        progress = 0;
    } else if (progress > c->sent) { challenge_ack(loop, c, now); return; }
    if (progress) {
        if (c->flight == PSH) ack_data(loop, c, ack, progress, now);
        c->dup_acks = 0;
        if (progress == c->sent) c->mtu_recovery = false;
        if (c->fast_recovery) {
            if (seq_before(ack, c->recover_end)) {
                c->cwnd = c->ssthresh + c->peer_mss;
                c->fast_pending = true;
            } else {
                c->cwnd = c->ssthresh;
                c->fast_recovery = c->fast_pending = false;
            }
        }
        c->sent -= progress;
        c->snd = ack;
        if (c->state == HANDSHAKE) {
#ifdef GREENFIELD_TCP_FAST_START
            // Fit the initial flight in one batch; fall back after a SYN-ACK retry.
            c->cwnd = (c->retries == 1 ? (usize)BOOT_NET_BATCH_MAX : 1) * c->peer_mss;
#endif
            c->state = WAIT_DATA;
            loop->pending_handshakes--;
            c->accept_deadline = now + ACCEPT_NS;
        }
        if (!c->tx_len) {
            c->flight = 0;
            if (c->closing) release_buffers(loop, c);
        }
        c->retry = c->sent ? now + c->rto : 0;
        c->retries = 0;
    } else if (!older_ack && !c->mtu_recovery && c->flight == PSH && c->sent && !c->retries && c->window &&
               !occupied && seq == c->rcv && (get16(tcp + 14) << c->peer_shift) == c->window) {
        usize mss = c->peer_mss;
        if (c->fast_recovery) c->cwnd = min_size(TX_SIZE, c->cwnd + mss);
        else if (++c->dup_acks == 3) {
            c->ssthresh = max_size(2 * mss, c->sent / 2);
            c->cwnd = min_size(TX_SIZE, c->ssthresh + 3 * mss);
            c->recover_end = c->snd + (u32)c->sent;
            c->fast_recovery = c->fast_pending = true;
        }
    } else if (!older_ack && !c->fast_recovery) {
        c->dup_acks = 0;
    }
    if (!older_ack) remember_sack(c, &options);
    if (c->timestamps && !seq_before(c->rcv, seq)) {
        c->recent_ts = options.timestamp;
        c->recent_ts_at = now;
    }
    if (c->state == WAIT_DATA) {
        if (c->closing) {
            if (occupied) c->ack = true;
            return;
        }
        if (!n && (!loop->listen_on_handshake || (flags & FIN))) {
            if ((flags & FIN) && seq == c->rcv) {
                c->rcv++;
                c->closing = c->eof = c->ack = true;
                c->linger = time_ns() + LINGER_NS;
            }
            return;
        }
        if (!claim_payload(loop, c)) {
            /* Leave data unacknowledged so a transient payload shortage can recover by retransmission. */
            c->waiting_payload = true;
            return;
        }
        c->state = ESTABLISHED;
    }
    if (c->state != ESTABLISHED) return;
    if (!older_ack && (seq_before(c->window_seq, seq) ||
        (seq == c->window_seq && !seq_before(ack, c->window_ack)))) {
        u32 advertised = get16(tcp + 14) << c->peer_shift;
        if (advertised && !c->window && c->tx_len) {
            c->retry = 0;
            c->retries = 0;
        }
        c->window = advertised;
        if (advertised > c->max_window) c->max_window = advertised;
        c->window_seq = seq;
        c->window_ack = ack;
    }
    if (occupied) {
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        usize before = c->rx_len;
        bool reordered = c->rx_ahead != 0;
#ifdef GREENFIELD_TCP_DIRECT_RX
        usize direct_before = c->read_done ? *c->read_done : 0;
#endif
#endif
        receive_data(loop, c, seq, data, n, flags & FIN, window);
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        if (c->rx_len > before
#ifdef GREENFIELD_TCP_DIRECT_RX
            || (c->read_done && *c->read_done > direct_before)
#endif
        ) {
            c->probe_delivered = reordered ? 0 : delivered;
            c->probe_observed = observed;
            c->probe_readable = time_ns();
        }
#endif
    }
}

static void send_queued(TcpLoop *loop, Conn *c, u64 now) {
    usize mss = c->path_mss;
    if (c->sent && c->window && c->retries >= 2 && now >= c->retry) {
        u32 smaller = 1280 - tcp_ip_header(c);
        if (mss <= smaller) smaller = min_payload(c);
        if (mss > smaller && min_size(c->sent, c->window) > smaller) {
            shrink_path(c, smaller);
            mss = smaller;
        }
    }
    if (c->mtu_recovery) {
        // Resegment the old flight without advancing the highest sequence sent.
        usize limit = min_size(c->sent, min_size(c->window, c->cwnd));
        if (c->resend < limit) {
            usize start = c->resend;
            for (u32 packets = 0; c->resend < limit && packets < TX_TURN; packets++) {
                usize n = min_size(limit - c->resend, mss);
                if (!segment(loop, c, c->snd + (u32)c->resend, PSH | ACK, c->resend, n)) break;
                c->resend += n;
            }
            if (c->resend != start) {
                c->last_data_at = now;
                c->measured_at = 0;
                c->retry = now + min_size(c->rto << min_size(c->retries, 4), MAX_RETRY_NS);
                c->ack = false;
#ifdef GREENFIELD_TCP_FAIR_TX
                loop->tx_more |= c->resend < limit;
#endif
            }
            return;
        }
    }
    if (c->fast_pending && c->sent && c->window) {
        usize n = min_size(c->sent, c->window);
        usize offset = sack_hole(c, 0, &n);
        n = min_size(n, mss);
        if (!n) { c->fast_pending = false; return; }
        if (!segment(loop, c, c->snd + (u32)offset, PSH | ACK, offset, n)) return;
        c->last_data_at = now;
        c->measured_at = 0;
        c->fast_pending = false;
        c->retry = now + c->rto;
        c->ack = false;
        loop->fast_retransmits++;
        return;
    }
    if (c->sent && now >= c->retry) {
        if (c->retries == MAX_RETRIES) { closed(loop, c); return; }
        usize n = min_size(c->sent, min_size(mss, max_size(1, c->window)));
        if (!segment(loop, c, c->snd, PSH | ACK, 0, n)) return;
        c->sack_count = 0; /* A receiver may renege after a timeout. */
        c->last_data_at = now;
        c->measured_at = 0;
        c->fast_recovery = c->fast_pending = false;
        c->dup_acks = 0;
        c->resend = n;
        if (c->window) {
            loop->timeout_retransmits++;
            c->ssthresh = max_size(2 * mss, c->sent / 2);
            c->cwnd = mss;
        }
        c->retry = now + min_size(c->rto << min_size(++c->retries, 4), MAX_RETRY_NS);
        c->ack = false;
        return;
    }

    usize limit = min_size(c->tx_len, min_size(c->window, c->cwnd));
    if (!c->window && !c->sent) limit = 1;
    // Go back over unacknowledged data after loss without forgetting the high-water ACK bound.
    bool recovering = c->mtu_recovery || (c->retries && c->resend < c->sent);
    if (recovering) return;
    bool pacing = c->srtt >= NET_SECOND / 125;
    if (pacing && c->pace_at && now < c->pace_at) return;
    c->pace_at = 0;
    usize before = c->sent, burst = pacing ? min_size(TX_TURN, 4) : TX_TURN;
    for (u32 packets = 0; c->sent < limit && packets < burst; packets++) {
        usize n = min_size(limit - c->sent, mss);
        if (!segment(loop, c, c->snd + (u32)c->sent, PSH | ACK, c->sent, n)) break;
        c->last_data_at = now;
        if (!c->sent) {
            c->retry = now + c->rto;
            if (c->window) {
                c->measured_at = now;
                c->measured_end = c->snd + (u32)n;
            }
        }
        c->sent += n;
        c->ack = false;
    }
    if (pacing && c->sent > before && c->tx_len > c->sent) {
        u64 delay = (c->sent - before) * c->srtt / max_size(c->cwnd, mss);
        c->pace_at = now + min_size(delay, NET_SECOND / 25);
    }
#ifdef GREENFIELD_TCP_FAIR_TX
    loop->tx_more |= c->sent < limit && !c->pace_at;
#endif
}

static bool listen_tcp(TcpLoop *loop, unsigned short port, bool on_handshake) {
    Net net;
    if (!port || loop->listener || loop->active || !net_open(&net, false)) return false;
    if (!ensure_storage(loop) || !bind_listener(loop, port)) return false;
    memcpy(loop->mac, net.mac, 6);
    if (!loop->cpu_mask) net_ipv6_init(&loop->ipv6, loop->mac, time_ns());
    put32(loop->guest_ip, net.config.address);
    loop->lease_end = net.config.expires;
    loop->ipv4_enabled = net.config.address && time_ns() < loop->lease_end;
    loop->ipv6_enabled = !loop->cpu_mask;
    loop->listener = port;
    loop->listen_on_handshake = on_handshake;
    return true;
}

static u32 next_ephemeral(TcpLoop *loop) {
    for (usize tries = 0; tries <= CONNECTIONS; tries++) {
        u32 port = 49152u + (++loop->ephemeral & 16383u);
        bool used = false;
        for (usize i = 0; i < CONNECTIONS; i++)
            used |= connections[i].state != FREE && connections[i].outbound && connections[i].local == port;
        if (!used) return port;
    }
    return 0;
}

bool tcp_loop_listen_requests(TcpLoop *loop, unsigned short port) { return listen_tcp(loop, port, false); }

bool tcp_loop_listen_shared(TcpLoop *loop, unsigned short port, u32 cpu_mask) {
    if (!cpu_mask || loop->listener || loop->active || loop->cpu_mask) return false;
    loop->cpu_mask = cpu_mask;
    if (listen_tcp(loop, port, false)) return true;
    loop->cpu_mask = 0;
    return false;
}

bool tcp_loop_listen_connections(TcpLoop *loop, unsigned short port) { return listen_tcp(loop, port, true); }

i64 tcp_loop_connect(TcpLoop *loop, Net *net, u32 address, unsigned short port) {
    return tcp_loop_connect_until(loop, net, address, port, time_ns() + 3 * NET_SECOND);
}

static i64 connect_peer(TcpLoop *loop, const Conn *peer, u64 end) {
    Conn *c = allocate_conn(loop);
    if (!c) { loop->connection_full++; return TCP_CLOSED; }
    loop->active = true;
    loop->unavailable = false;
    *c = *peer;
    if (!claim_payload(loop, c)) {
        loop->storage->free_slots[loop->free_count++] = (u16)(c - connections);
        return TCP_CLOSED;
    }
    u64 now = time_ns();
    c->local = next_ephemeral(loop);
    if (!c->local || !net_bind(BOOT_NET_TCP, c->local, false)) {
        release_payload(loop, c);
        loop->storage->free_slots[loop->free_count++] = (u16)(c - connections);
        return TCP_CLOSED;
    }
    c->snd = initial_sequence(loop, c, now);
    c->scaled = c->timestamps = c->sack = true;
    c->rx_capacity = RX_SIZE;
    claim_conn(loop, c, CONNECTING);
    c->flight = SYN;
    c->outbound = c->accepted = true;
    while (c->state == CONNECTING && time_ns() < end) {
        tcp_loop_pump(loop);
        if (c->state == CONNECTING) tcp_loop_wait(loop, end);
    }
    if (c->state == ESTABLISHED) return (i64)(c - connections + 1);
    free_conn(loop, c);
    return TCP_CLOSED;
}

i64 tcp_loop_connect_until(TcpLoop *loop, Net *net, u32 address, unsigned short port, u64 end) {
    if (!port || loop->listener || !ensure_storage(loop) || !net_route(net, address) || time_ns() >= end)
        return TCP_CLOSED;
    Conn peer = {.remote = port};
    memcpy(loop->mac, net->mac, 6);
    memcpy(peer.mac, net->neighbor_mac, 6);
    put32(peer.ip, address);
    put32(loop->guest_ip, net->config.address);
    loop->lease_end = net->config.expires;
    loop->ipv4_enabled = true;
    return connect_peer(loop, &peer, end);
}

i64 tcp_loop_connect6(TcpLoop *loop, Net *net, const u8 address[16], unsigned short port) {
    if (!port || loop->listener || !net_ipv6_unicast(address) || !ensure_storage(loop) || !net_bind(58, 0, false))
        return TCP_CLOSED;
    if (!loop->ipv6_enabled || loop->unavailable) {
        memcpy(loop->mac, net->mac, 6);
        net_ipv6_init(&loop->ipv6, loop->mac, time_ns());
    }
    loop->active = loop->ipv6_enabled = true;
    loop->unavailable = false;
    u64 end = time_ns() + 6 * NET_SECOND;
    Conn peer = {.remote = port, .ipv6 = true};
    memcpy(peer.ip, address, 16);
    u8 hop[16];
    for (u64 now; (now = time_ns()) < end && !loop->unavailable;) {
        tcp_loop_pump(loop);
        if (net_ipv6_next_hop(&loop->ipv6, address, now, peer.local_ip, hop)) {
            if (loop->ipv6.neighbor_until > now && !memcmp(hop, loop->ipv6.hop, 16)) {
                memcpy(peer.mac, loop->ipv6.neighbor, 6);
                return connect_peer(loop, &peer, end);
            }
            net_ipv6_probe(&loop->ipv6, peer.local_ip, hop, now);
        }
        tcp_loop_wait(loop, min_size(end, now + NET_SECOND / 20));
    }
    net_unbind(58, 0);
    return TCP_CLOSED;
}

void tcp_loop_wait(TcpLoop *loop, u64 deadline) {
    u64 next = tcp_loop_deadline(loop);
    if (!loop->unavailable) {
        i64 status = net_wait_status(next && next < deadline ? next : deadline);
        if (status) tcp_loop_transport_error(loop, status);
    }
}

void tcp_loop_pump(TcpLoop *loop) {
    if (!loop->listener && !loop->active) return;
    u64 now = time_ns();
    if (loop->unavailable && !reopen_listener(loop, now)) return;
    if (loop->ipv4_enabled && loop->lease_end != (u64)-1 && now >= loop->lease_end) {
        BootNetConfig config;
        if (!boot_call(BOOT_NET_CONFIG, (usize)&config, sizeof config) &&
            config.address == get32(loop->guest_ip) && now < config.expires) {
            loop->lease_end = config.expires;
        } else {
            warn("network: IPv4 lease expired; renew or reacquire it");
            loop->ipv4_enabled = false;
            for (usize i = 0; i < CONNECTIONS; i++)
                if (!connections[i].ipv6 && connections[i].state != FREE) closed(loop, &connections[i]);
        }
    }
    if (loop->listener && !loop->ipv4_enabled && now >= loop->reopen_at) {
        BootNetConfig config;
        loop->reopen_at = now + NET_SECOND;
        if (!boot_call(BOOT_NET_CONFIG, (usize)&config, sizeof config) && config.address && now < config.expires) {
            put32(loop->guest_ip, config.address);
            loop->lease_end = config.expires;
            loop->ipv4_enabled = true;
        }
    }
    if (loop->ipv6_enabled) net_ipv6_tick(&loop->ipv6, now);
    BootNetFrame *receive = loop->receive;
    (void)flush_packets(loop);
    if (loop->unavailable) return;
    for (usize batch = 0; batch < 4; batch++) {
        i64 n = boot_call(BOOT_NET_BATCH, (usize)receive, 0x100u | BOOT_NET_BATCH_MAX);
        if (n < 0 || n > BOOT_NET_BATCH_MAX) { tcp_loop_transport_error(loop, n); return; }
        for (usize i = 0; i < (usize)n; i++)
            if (!loop->unavailable)
                incoming(loop, receive[i].bytes, receive[i].len, receive[i].delivered_ns, receive[i].device_ns);
        if (loop->unavailable) return;
        if (n < BOOT_NET_BATCH_MAX) break;
    }
    now = time_ns();
#ifdef GREENFIELD_TCP_FAIR_TX
    usize first = loop->tx_turn;
    loop->tx_turn = (loop->tx_turn + 1) % CONNECTIONS;
    loop->tx_more = false;
#else
    const usize first = 0;
#endif
    for (usize i = 0; !loop->unavailable && i < CONNECTIONS; i++) {
        Conn *c = &connections[(first + i) % CONNECTIONS];
        if (c->state == FREE || c->state == DEAD) continue;
        if (c->ipv6 && !net_ipv6_local(&loop->ipv6, c->local_ip, now)) { closed(loop, c); continue; }
        if (expire_unaccepted(loop, c, now)) continue;
        if (loop->listen_on_handshake && c->state == WAIT_DATA && !c->closing &&
            loop->buffers_used < BUFFERS && claim_payload(loop, c)) c->state = ESTABLISHED;
        if (!c->window && c->tx_len) {
            if (!c->stall_deadline) c->stall_deadline = now + STALL_NS;
            if (now >= c->stall_deadline) { closed(loop, c); continue; }
        } else c->stall_deadline = 0;
        if (!c->flight && (c->closing || c->finish) && !c->fin_sent) {
            c->flight = FIN;
            c->retries = 0;
            c->fin_sent = true;
        }
        if (c->flight == PSH) send_queued(loop, c, now);
        else if (c->flight && (!c->retries || now >= c->retry)) {
            if (c->retries == MAX_RETRIES) { closed(loop, c); continue; }
            u8 flags = c->state == CONNECTING ? SYN : c->flight | ACK;
            if (segment(loop, c, c->snd, flags, 0, 0)) {
                c->sent = 1;
                c->retry = now + min_size(RETRY_NS << min_size(c->retries, 4), MAX_RETRY_NS);
                c->retries++;
                c->ack = false;
            }
        }
        if (c->ack) {
            u32 seq = c->snd + (u32)c->sent;
            if (segment(loop, c, seq, ACK, 0, 0)) c->ack = false;
        }
        if (c->closing && ((!c->flight && c->eof && !c->ack) || now >= c->linger)) {
            if (c->fin_sent && !c->flight && c->eof) retain_time_wait(loop, c, now);
            free_conn(loop, c);
        }
    }
    if (!flush_packets(loop)) {
        // A full device queue may defer frames to the next pump, after a cancel.
        for (usize i = 0; i < loop->queued; i++) {
            BootNetFrame *p = &loop->outgoing[i];
            if (p->tail_len) memcpy(p->bytes + p->len - p->tail_len, p->tail, p->tail_len);
            p->tail_len = 0;
        }
    }
}

static Conn *lookup(TcpLoop *loop, u64 handle) {
    if (handle < 1 || handle > CONNECTIONS) die("invalid guest TCP handle");
    Conn *c = &connections[handle - 1];
    if (!c->accepted || c->closing || c->state == FREE) die("guest TCP handle is closed");
    return c;
}

i64 tcp_loop_accept(TcpLoop *loop) {
    if (!loop->storage || loop->unavailable) return TCP_AGAIN;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state != ESTABLISHED || c->accepted) continue;
        c->accepted = true;
        return (i64)(i + 1);
    }
    return TCP_AGAIN;
}

#ifdef GREENFIELD_DOCS_BENCH_TRACE
bool tcp_loop_probe_rx(TcpLoop *loop, u64 handle, u64 *delivered, u64 *readable) {
    const Conn *c = lookup(loop, handle);
    *delivered = c->probe_delivered;
    *readable = c->probe_readable;
    return c->probe_read_drained && *delivered && *readable >= *delivered;
}

void tcp_loop_probe_tx(TcpLoop *loop, u64 handle) {
    Conn *c = lookup(loop, handle);
    c->probe_tx_seq = c->snd + (u32)c->tx_len;
    c->probe_tx_at = c->probe_observed;
}
#endif

i64 tcp_loop_recv(TcpLoop *loop, u64 handle, void *buf, usize len) {
    Conn *c = lookup(loop, handle);
    if (!c->rx_len) return c->state == DEAD ? TCP_CLOSED : c->eof ? 0 : TCP_AGAIN;
    usize n = min_size(len, c->rx_len);
    usize first = min_size(n, RX_SIZE - c->rx_head);
    memcpy(buf, c->payload->rx + c->rx_head, first);
    memcpy((u8 *)buf + first, c->payload->rx, n - first);
    c->rx_head = (c->rx_head + n) % RX_SIZE;
    c->rx_len -= n;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    c->probe_read_drained = !c->rx_len;
#endif
    if (!c->rx_len && c->state == DEAD) release_payload(loop, c);
    c->ack = true;
    return (i64)n;
}

#ifdef GREENFIELD_TCP_DIRECT_RX
bool tcp_loop_post_read(TcpLoop *loop, u64 handle, void *buf, usize len, usize *received) {
    Conn *c = lookup(loop, handle);
    if (!len || c->read_done || c->rx_len || c->rx_ahead || c->eof || c->state == DEAD) return false;
    c->read_buf = buf;
    c->read_cap = len;
    c->read_done = received;
    return true;
}

void tcp_loop_end_read(TcpLoop *loop, u64 handle) {
    Conn *c = lookup(loop, handle);
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    if (*c->read_done) c->probe_read_drained = !c->rx_len;
#endif
    c->read_done = 0;
    c->read_buf = 0;
    c->read_cap = 0;
}
#endif

i64 tcp_loop_send(TcpLoop *loop, u64 handle, const void *buf, usize len) {
    Conn *c = lookup(loop, handle);
    if (c->state == DEAD || c->finish) return TCP_CLOSED;
    if (c->loan || (c->flight && c->flight != PSH)) return TCP_AGAIN;
    usize n = min_size(TX_SIZE - c->tx_len, len);
    if (!n && len) return TCP_AGAIN;
    if (n) {
        usize tail = (c->tx_head + c->tx_len) % TX_SIZE, first = min_size(n, TX_SIZE - tail);
        memcpy(c->payload->tx + tail, buf, first);
        if (first < n) memcpy(c->payload->tx, (const u8 *)buf + first, n - first);
        c->tx_len += n;
        c->flight = PSH;
    }
    return (i64)n;
}

i64 tcp_loop_send_loan(TcpLoop *loop, u64 handle, const void *buf, usize len) {
    Conn *c = lookup(loop, handle);
    if (c->state == DEAD || c->finish) return TCP_CLOSED;
    if (c->loan || (c->flight && c->flight != PSH)) return TCP_AGAIN;
    // The loan lives outside the copy ring, so it need not drain at the ring boundary.
    usize n = min_size(VM_GRANULE, len);
    if (!n) return TCP_AGAIN;
    c->loan = buf;
    c->loan_at = c->tx_len;
    c->loan_len = n;
    c->tx_len += n;
    c->flight = PSH;
    loop->tx_loan_bytes += n;
    return (i64)n;
}

i64 tcp_loop_loan_done(TcpLoop *loop, u64 handle) {
    Conn *c = lookup(loop, handle);
    if (c->state == DEAD) return TCP_CLOSED;
    return c->loan ? TCP_AGAIN : 0;
}

void tcp_loop_abort_loan(TcpLoop *loop, u64 handle) { closed(loop, lookup(loop, handle)); }

void tcp_loop_finish(TcpLoop *loop, u64 handle) {
    lookup(loop, handle)->finish = true;
}

i64 tcp_loop_finish_status(TcpLoop *loop, u64 handle) {
    Conn *c = lookup(loop, handle);
    if (c->state == DEAD) return TCP_CLOSED;
    return c->finish && c->fin_sent && !c->flight ? 0 : TCP_AGAIN;
}

u64 tcp_loop_deadline(TcpLoop *loop) {
    if (!loop->storage) return 0;
    if (loop->unavailable) return loop->listener ? loop->reopen_at : 0;
#ifdef GREENFIELD_TCP_FAIR_TX
    if (loop->tx_more && !loop->queued) return 1;
#endif
    u64 deadline = loop->ipv4_enabled ? (loop->lease_end == (u64)-1 ? 0 : loop->lease_end) : loop->listener ? loop->reopen_at : 0;
    u64 ndp = loop->ipv6_enabled ? net_ipv6_deadline(&loop->ipv6, time_ns()) : 0;
    if (ndp && (!deadline || ndp < deadline)) deadline = ndp;
    /* A deferred batch already waits for TX space via BOOT_NET_IDLE. */
    u64 blocked_at = loop->queued ? time_ns() : 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        const Conn *c = &connections[i];
        if (c->state == FREE || c->state == DEAD) continue;
        if (!loop->queued && (c->ack || (c->flight && !c->retry) ||
            (!c->flight && !c->fin_sent && (c->closing || c->finish)))) return 1;
        u64 at = c->flight ? c->retry : 0;
        if (loop->queued && at <= blocked_at) at = 0;
        if (!c->accepted && (!at || c->accept_deadline < at)) at = c->accept_deadline;
        if (c->closing && (!at || c->linger < at)) at = c->linger;
        if (c->stall_deadline && (!at || c->stall_deadline < at)) at = c->stall_deadline;
        if (c->pace_at > blocked_at && c->pace_at &&
            c->sent < min_size(c->tx_len, min_size(c->window, c->cwnd)) &&
            (!at || c->pace_at < at)) at = c->pace_at;
        if (at && (!deadline || deadline > at)) deadline = at;
    }
    return deadline;
}

void tcp_loop_close(TcpLoop *loop, u64 handle) {
    Conn *c = lookup(loop, handle);
    if (c->state == DEAD) free_conn(loop, c);
    else {
        c->closing = true;
        c->rx_len = 0;
        c->linger = time_ns() + LINGER_NS;
        if (!c->tx_len) release_payload(loop, c);
    }
}

TcpMetrics tcp_loop_metrics(TcpLoop *loop) {
    u64 waiting = 0;
    for (usize i = 0; loop->storage && i < CONNECTIONS; i++) {
        waiting += connections[i].state == WAIT_DATA && !connections[i].closing;
    }
    TcpMetrics metrics = {.pool_bytes = sizeof loop->pool, .pool_peak = loop->buffers_peak,
        .fast_retransmits = loop->fast_retransmits, .timeout_retransmits = loop->timeout_retransmits,
        .reordered_bytes = loop->reordered_bytes, .bad_checksums = loop->bad_checksums, .backlog_full = loop->backlog_full,
        .payload_full = loop->payload_full, .tx_deferrals = loop->tx_deferrals, .older_acks = loop->older_acks,
        .tx_loan_bytes = loop->tx_loan_bytes,
        .slow_ack_drained = loop->slow_ack_drained, .slow_ack_cwnd = loop->slow_ack_cwnd,
        .slow_ack_window = loop->slow_ack_window, .slow_ack_recovery = loop->slow_ack_recovery,
        .slow_ack_tx_busy = loop->slow_ack_tx_busy, .slow_ack_runnable = loop->slow_ack_runnable,
        .connection_slots = loop->connections_used, .buffers_used = loop->buffers_used, .reclaimed_closes = loop->reclaimed_closes,
        .connection_capacity = CONNECTIONS, .connection_peak = loop->connections_peak,
        .connection_full = loop->connection_full, .buffer_capacity = BUFFERS,
        .awaiting_data = waiting, .reclaimed_idle = loop->reclaimed_idle,
        .handshake_timeouts = loop->handshake_timeouts, .idle_timeouts = loop->idle_timeouts,
        .resets_sent = loop->resets_sent, .resets_received = loop->resets_received, .cookie_accepted = loop->cookie_accepted};
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    metrics.close_reserve_bytes = sizeof loop->close_pool;
    metrics.retained_closes = loop->retained_closes;
    metrics.retained_in_use = loop->retained_in_use;
#endif
#ifdef GREENFIELD_TCP_DIRECT_RX
    metrics.direct_rx_bytes = loop->direct_rx_bytes;
#endif
    return metrics;
}

/* Existing single-loop callers use the default instance. */
bool tcp_available(void) { return tcp_loop_available(&default_loop); }
void tcp_transport_error(i64 status) { tcp_loop_transport_error(&default_loop, status); }
bool tcp_listen_requests(unsigned short port) { return tcp_loop_listen_requests(&default_loop, port); }
bool tcp_listen_connections(unsigned short port) { return tcp_loop_listen_connections(&default_loop, port); }
i64 tcp_connect(Net *net, u32 address, unsigned short port) { return tcp_loop_connect(&default_loop, net, address, port); }
i64 tcp_connect_until(Net *net, u32 address, unsigned short port, u64 end) { return tcp_loop_connect_until(&default_loop, net, address, port, end); }
i64 tcp_connect6(Net *net, const u8 address[16], unsigned short port) { return tcp_loop_connect6(&default_loop, net, address, port); }
void tcp_wait(u64 deadline) { tcp_loop_wait(&default_loop, deadline); }
void tcp_pump(void) { tcp_loop_pump(&default_loop); }
i64 tcp_accept(void) { return tcp_loop_accept(&default_loop); }
#ifdef GREENFIELD_DOCS_BENCH_TRACE
bool tcp_probe_rx(u64 handle, u64 *delivered, u64 *readable) { return tcp_loop_probe_rx(&default_loop, handle, delivered, readable); }
#endif
#ifdef GREENFIELD_DOCS_BENCH_TRACE
void tcp_probe_tx(u64 handle) { tcp_loop_probe_tx(&default_loop, handle); }
#endif
i64 tcp_recv(u64 handle, void *buf, usize len) { return tcp_loop_recv(&default_loop, handle, buf, len); }
#ifdef GREENFIELD_TCP_DIRECT_RX
bool tcp_post_read(u64 handle, void *buf, usize len, usize *received) { return tcp_loop_post_read(&default_loop, handle, buf, len, received); }
#endif
#ifdef GREENFIELD_TCP_DIRECT_RX
void tcp_end_read(u64 handle) { tcp_loop_end_read(&default_loop, handle); }
#endif
i64 tcp_send(u64 handle, const void *buf, usize len) { return tcp_loop_send(&default_loop, handle, buf, len); }
i64 tcp_send_loan(u64 handle, const void *buf, usize len) { return tcp_loop_send_loan(&default_loop, handle, buf, len); }
i64 tcp_loan_done(u64 handle) { return tcp_loop_loan_done(&default_loop, handle); }
void tcp_abort_loan(u64 handle) { tcp_loop_abort_loan(&default_loop, handle); }
void tcp_finish(u64 handle) { tcp_loop_finish(&default_loop, handle); }
i64 tcp_finish_status(u64 handle) { return tcp_loop_finish_status(&default_loop, handle); }
u64 tcp_deadline(void) { return tcp_loop_deadline(&default_loop); }
void tcp_close(u64 handle) { tcp_loop_close(&default_loop, handle); }
TcpMetrics tcp_metrics(void) { return tcp_loop_metrics(&default_loop); }
