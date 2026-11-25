#include "tcp_greenfield.h"
#include "kernel_boot.h"

enum {
    CONNECTIONS = 24, HANDSHAKES = 8, BUFFERS = 8, RX_SIZE = 8192, MSS = 1460, TX_SIZE = 16 * MSS,
    ETHER = 14, IP = 20, TCP = 20,
    FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16, MAX_RETRIES = 12
};
enum { FREE, HANDSHAKE, CONNECTING, WAIT_DATA, ESTABLISHED, DEAD };
#define RETRY_NS 200000000ull
#define MAX_RETRY_NS (2 * NET_SECOND)
#define HANDSHAKE_NS (2 * NET_SECOND)
#define ACCEPT_NS (5 * NET_SECOND)
#define LINGER_NS 3000000000ull
#define SLOW_ACK_NS (NET_SECOND / 50)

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
    u8 mac[6], ip[4];
    u32 local, remote, window, snd, rcv, state, peer_mss, window_seq, window_ack;
    u32 max_window, path_mss;
    usize rx_head, rx_len, rx_ahead, tx_head, tx_len, sent, resend, cwnd, ssthresh;
#ifdef GREENFIELD_TCP_DIRECT_RX
    u8 *read_buf;
    usize read_cap, *read_done;
#endif
    const u8 *loan;
    usize loan_at, loan_len;
    u64 retry, linger, accept_deadline, measured_at, last_data_at, srtt, rttvar, rto;
    u32 measured_end, receive_fin, recover_end;
    u8 flight, retries, dup_acks;
    bool accepted, ack, eof, closing, finish, fin_sent, outbound, fin_pending;
    bool fast_recovery, fast_pending, mtu_recovery;
} Conn;

static u8 guest_ip[4];
static u8 mac[6];
static u64 lease_end;
static unsigned short listener;
static bool active, listen_on_handshake;
static Conn connections[CONNECTIONS];
static Payload pool[BUFFERS];
static u32 buffers_used, buffers_peak;
static u32 connections_used, connections_peak;
static u64 connection_full;
static u64 fast_retransmits, timeout_retransmits, reordered_bytes;
static u64 bad_checksums, backlog_full, payload_full, tx_deferrals, older_acks;
static u64 tx_loan_bytes;
#ifdef GREENFIELD_TCP_DIRECT_RX
static u64 direct_rx_bytes;
#endif
#ifdef GREENFIELD_TCP_FAIR_TX
enum { TX_TURN = 4 };
static usize tx_turn;
static bool tx_more;
#else
enum { TX_TURN = BOOT_NET_BATCH_MAX };
#endif
static u64 slow_ack_drained, slow_ack_cwnd, slow_ack_window, slow_ack_recovery;
static u64 slow_ack_tx_busy, slow_ack_runnable;
static u64 reclaimed_closes;
static u64 reclaimed_idle, handshake_timeouts, idle_timeouts;
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
static CloseBuffer close_pool[CLOSE_BUFFERS];
static u64 retained_closes, retained_in_use;
static void release_payload(Conn *c);

static bool retain_close(void) {
    if (retained_in_use == CLOSE_BUFFERS) return false;
    Conn *oldest = 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == ESTABLISHED && c->closing && !c->outbound && c->payload &&
            !c->loan && c->tx_len && c->tx_len <= MSS &&
            (!oldest || c->linger < oldest->linger)) oldest = c;
    }
    if (!oldest) return false;
    for (usize i = 0; i < CLOSE_BUFFERS; i++) {
        CloseBuffer *p = &close_pool[i];
        if (p->used) continue;
        usize first = min_size(oldest->tx_len, TX_SIZE - oldest->tx_head);
        memcpy(p->tx, oldest->payload->tx + oldest->tx_head, first);
        if (first < oldest->tx_len)
            memcpy(p->tx + first, oldest->payload->tx, oldest->tx_len - first);
        oldest->tx_head = 0;
        oldest->retained = p;
        p->used = true;
        retained_closes++;
        retained_in_use++;
        release_payload(oldest);
        return true;
    }
    die("TCP closing-buffer accounting mismatch");
}
#endif
static u32 sequence;
static u32 ephemeral;
static BootNetFrame outgoing[BOOT_NET_BATCH_MAX];
static usize queued;

static bool claim_payload(Conn *c) {
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    if (buffers_used == BUFFERS && (c->state != WAIT_DATA || !retain_close())) {
        payload_full++;
        return false;
    }
#endif
    for (usize i = 0; i < BUFFERS; i++) {
        Payload *p = &pool[i];
        if (p->used) continue;
        p->used = true;
        memset(p->ahead, 0, sizeof p->ahead);
        c->payload = p;
        buffers_peak = (u32)max_size(buffers_peak, ++buffers_used);
        return true;
    }
    payload_full++;
    return false;
}

static void release_payload(Conn *c) {
    if (!c->payload) return;
    c->payload->used = false;
    c->payload = 0;
    buffers_used--;
}

static void release_buffers(Conn *c) {
    release_payload(c);
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    if (c->retained) {
        c->retained->used = false;
        c->retained = 0;
        retained_in_use--;
    }
#endif
}

static void claim_conn(Conn *c, u32 state) {
    c->state = state;
    connections_used++;
    connections_peak = (u32)max_size(connections_peak, connections_used);
}

static void free_conn(Conn *c) {
    if (c->state == FREE) return;
    release_buffers(c);
    if (c->outbound && c->local) net_unbind(BOOT_NET_TCP, c->local);
    c->state = FREE;
    connections_used--;
}

static Conn *reclaim_closed_slot(void) {
    Conn *oldest = 0;
    // The application, response data, and local FIN are all done; only the peer FIN is missing.
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == ESTABLISHED && c->closing && !c->outbound && !c->payload &&
            !c->tx_len && c->fin_sent && !c->flight && !c->ack && !c->eof &&
            (!oldest || c->linger < oldest->linger)) oldest = c;
    }
    if (oldest) {
        free_conn(oldest);
        reclaimed_closes++;
    }
    return oldest;
}

static u32 get16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static u32 get32(const u8 *p) { return get16(p) << 16 | get16(p + 2); }
static void put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void put32(u8 *p, u32 v) { put16(p, v >> 16); put16(p + 2, v); }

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
static u64 tx_wait_at;
static u64 probe_rx_at[BOOT_NET_BATCH_MAX];
#endif

static bool flush_packets(void) {
    if (!queued) return true;
    i64 n = boot_call(BOOT_NET_BATCH, (usize)outgoing, queued);
    if (n == BOOT_NET_LINK_CHANGED) die("network: link changed; recheck IPv4 configuration");
    if (n < 0 || (usize)n > queued) die("guest Ethernet batch send failed");
    queued -= (usize)n;
    if (queued) tx_deferrals++;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    for (usize i = 0; i < (usize)n; i++)
        if (probe_rx_at[i] && outgoing[i].device_ns >= probe_rx_at[i])
            boot_net_latency_record(&tcp_probe_device_latency, outgoing[i].device_ns - probe_rx_at[i]);
    if (n && queued) memmove(probe_rx_at, probe_rx_at + (usize)n, queued * sizeof *probe_rx_at);
    if (n && tx_wait_at) {
        boot_net_latency_record(&tcp_tx_wait_latency, time_ns() - tx_wait_at);
        tx_wait_at = 0;
    }
    if (queued && !tx_wait_at) tx_wait_at = time_ns();
#endif
    if (n && queued) memmove(outgoing, outgoing + (usize)n, queued * sizeof *outgoing);
    return queued == 0;
}

static bool segment(Conn *c, u32 seq, u8 flags, usize offset, usize n) {
    if (queued == BOOT_NET_BATCH_MAX && !flush_packets()) return false;
    BootNetFrame *packet = &outgoing[queued];
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    probe_rx_at[queued] = 0;
    packet->delivered_ns = 0;
    if (n && c->probe_tx_at && (u32)(c->probe_tx_seq - seq) < n) {
        probe_rx_at[queued] = c->probe_tx_at;
        packet->delivered_ns = 1;
        c->probe_tx_at = 0;
    }
#endif
    u8 *frame = packet->bytes;
    packet->tail_len = 0;
    u8 *ip = frame + ETHER, *tcp = ip + IP;
    usize header = TCP + ((flags & SYN) ? 4u : 0u);
    memset(frame, 0, ETHER + IP + header);
    memcpy(frame, c->mac, 6);
    memcpy(frame + 6, mac, 6);
    put16(frame + 12, 0x0800);
    ip[0] = 0x45;
    put16(ip + 2, (u32)(IP + header + n));
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = 6;
    memcpy(ip + 12, guest_ip, 4);
    memcpy(ip + 16, c->ip, 4);
    put16(ip + 10, checksum(sum16(0, ip, IP)));
    put16(tcp, c->local);
    put16(tcp + 2, c->remote);
    put32(tcp + 4, seq);
    put32(tcp + 8, c->rcv);
    tcp[12] = (u8)(header / 4 << 4);
    tcp[13] = flags;
    put16(tcp + 14, c->closing ? RX_SIZE : (u32)(RX_SIZE - c->rx_len));
    if (flags & SYN) {
        tcp[TCP] = 2;
        tcp[TCP + 1] = 4;
        put16(tcp + TCP + 2, MSS);
    }
    if (n) {
        usize owned = c->loan ? (offset < c->loan_at ? min_size(n, c->loan_at - offset) : 0) : n;
        if (owned) copy_owned_tx(tcp + header, c, offset, owned);
        if (owned < n) {
            packet->tail = c->loan + (offset + owned - c->loan_at);
            packet->tail_len = (u32)(n - owned);
        }
    }
    usize buffered = header + n - packet->tail_len;
    u32 sum = sum16(sum16(6 + (u32)(header + n), ip + 12, 8), tcp, buffered);
    if (packet->tail_len) {
        const u8 *p = packet->tail;
        usize len = packet->tail_len;
        if (buffered & 1) { sum += *p++; len--; }
        sum = sum16(sum, p, len);
    }
    put16(tcp + 16, checksum(sum));
    packet->len = (u32)(ETHER + IP + header + n);
    queued++;
    return true;
}

static Conn *reclaim_idle_slot(void) {
    Conn *oldest = 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state == WAIT_DATA && !c->closing &&
            (!oldest || c->accept_deadline < oldest->accept_deadline)) oldest = c;
    }
    if (!oldest || !segment(oldest, oldest->snd, RST | ACK, 0, 0)) return 0;
    free_conn(oldest);
    reclaimed_idle++;
    return oldest;
}

static bool expire_unaccepted(Conn *c, u64 now) {
    if (c->accepted || now < c->accept_deadline) return false;
    if (c->state == HANDSHAKE) handshake_timeouts++;
    if (c->state == WAIT_DATA && !c->closing) {
        idle_timeouts++;
        (void)segment(c, c->snd, RST | ACK, 0, 0);
    }
    free_conn(c);
    return true;
}

static u32 peer_mss(const u8 *p, usize len) {
    u32 mss = 536; /* IPv4 default if no MSS option is sent. */
    for (usize i = 0; i < len;) {
        u8 kind = p[i++];
        if (!kind) break;
        if (kind == 1) continue;
        if (i == len || p[i] < 2 || (usize)p[i] - 1 > len - i) return 0;
        if (kind == 2) {
            if (p[i] != 4) return 0;
            mss = get16(p + i + 1);
        }
        i += (usize)p[i] - 1;
    }
    return mss;
}

static bool seq_before(u32 a, u32 b) { return (a - b) >= (1u << 31); }

static void init_sender(Conn *c, u32 mss) {
    c->peer_mss = (u32)min_size(mss, MSS);
    c->path_mss = c->peer_mss;
    c->cwnd = 2 * c->peer_mss;
    c->ssthresh = TX_SIZE;
    c->rto = RETRY_NS;
}

static void shrink_path(Conn *c, u32 mss) {
    c->path_mss = mss;
    c->resend = 0;
    c->mtu_recovery = true;
    c->fast_pending = c->fast_recovery = false;
    c->dup_acks = 0;
}

static void icmp(u8 *frame, usize len) {
    u8 *p = frame + ETHER + IP;
    if (len < 8) return;
    if (p[0] == 8) { net_answer_echo(frame, ETHER + IP, len, mac); return; }
    if (p[0] != 3 || p[1] != 4 || len < 8 + IP + 8 || checksum(sum16(0, p, len)))
        return;
    const u8 *quoted = p + 8;
    const u8 *tcp = quoted + IP;
    u32 mtu = get16(p + 6), original = get16(quoted + 2);
    if (quoted[0] != 0x45 || quoted[9] != 6 || get16(quoted + 6) != 0x4000 ||
        checksum(sum16(0, quoted, IP)) || memcmp(quoted + 12, guest_ip, 4) ||
        mtu >= original || original > IP + TCP + MSS) return;
    if (!mtu) mtu = original > 1280 ? 1280 : 576;
    if (mtu < 576 || mtu >= original) return;
    u32 local = get16(tcp), remote = get16(tcp + 2), seq = get32(tcp + 4);
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        u32 offset = seq - c->snd, payload_size = original - IP - TCP;
        if (c->state != ESTABLISHED || c->flight != PSH || offset >= c->sent ||
            payload_size > c->sent - offset || local != c->local || remote != c->remote ||
            memcmp(c->ip, quoted + 16, 4)) continue;
        if (mtu - IP - TCP < c->path_mss) shrink_path(c, mtu - IP - TCP);
        return;
    }
}

static void ack_data(Conn *c, u32 ack, usize progress, u64 now) {
    if (progress == c->sent && progress <= c->path_mss && c->last_data_at &&
        now - c->last_data_at >= SLOW_ACK_NS) {
        if (c->tx_len == c->sent) slow_ack_drained++;
        else if (c->mtu_recovery || c->retries || c->fast_recovery) slow_ack_recovery++;
        else if (c->window <= c->sent && c->window <= c->cwnd) slow_ack_window++;
        else if (c->cwnd <= c->sent) slow_ack_cwnd++;
        else if (queued) slow_ack_tx_busy++;
        else slow_ack_runnable++;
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

static void closed(Conn *c) {
    c->loan = 0;
    c->loan_len = 0;
    if (c->accepted && !c->closing) {
        c->state = DEAD;
        if (!c->rx_len) release_payload(c);
    } else free_conn(c);
}

static bool rx_marked(const Payload *p, usize i) { return p->ahead[i / 8] & (1u << (i % 8)); }

static void receive_data(Conn *c, u32 seq, const u8 *data, usize n, bool fin, usize window) {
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
    if (c->fin_pending) window = min_size(window, c->receive_fin - c->rcv);
    if (offset > window) return;
    usize count = min_size(n, window - offset), tail = (c->rx_head + c->rx_len) % RX_SIZE;
    Payload *p = c->payload;
    if (offset) {
        for (usize j = 0; j < count; j++) {
            usize i = (tail + offset + j) % RX_SIZE;
            if (rx_marked(p, i)) continue;
            p->rx[i] = data[j];
            p->ahead[i / 8] |= (u8)(1u << (i % 8));
            c->rx_ahead++;
            reordered_bytes++;
        }
        /* Don't coalesce all duplicate ACKs into one when a batch spans a gap. */
        c->ack = !segment(c, c->snd + (u32)c->sent, ACK, 0, 0);
        return;
    }
#ifdef GREENFIELD_TCP_DIRECT_RX
    bool direct = count && c->read_done && !*c->read_done && !c->rx_len &&
                  !c->rx_ahead && count <= c->read_cap;
    if (direct) {
        memcpy(c->read_buf, data, count);
        *c->read_done = count;
        direct_rx_bytes += count;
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
            }
        }
        for (; c->rx_ahead && count < window; count++) {
            usize i = (tail + count) % RX_SIZE;
            if (!rx_marked(p, i)) break;
            p->ahead[i / 8] &= (u8)~(1u << (i % 8));
            c->rx_ahead--;
        }
    }
#ifdef GREENFIELD_TCP_DIRECT_RX
    if (!direct)
#endif
        c->rx_len += count;
    c->rcv += (u32)count;
    if (c->fin_pending && c->rcv == c->receive_fin) {
        c->fin_pending = false;
        c->eof = true;
        c->rcv++;
    }
}

static void incoming(u8 *packet, usize len, u64 delivered, u64 observed) {
#ifndef GREENFIELD_DOCS_BENCH_TRACE
    (void)delivered;
    (void)observed;
#endif
    if (len < ETHER) return;
    u32 type = get16(packet + 12);
    if (type == 0x0806) { (void)net_answer_arp(packet, len, mac, get32(guest_ip)); return; }
    if (type != 0x0800 || len < ETHER + IP || memcmp(packet, mac, 6)) return;
    const u8 *ip = packet + ETHER, *tcp = ip + IP;
    usize total = get16(ip + 2);
    if (ip[0] != 0x45 || total < IP || total > len - ETHER ||
        (get16(ip + 6) & 0x3fffu) || memcmp(ip + 16, guest_ip, 4)) return;
    if (checksum(sum16(0, ip, IP))) { bad_checksums++; return; }
    if (ip[9] == 1) { icmp(packet, total - IP); return; }
    if (ip[9] != 6 || total < IP + TCP) return;
    if (checksum(sum16(sum16(6 + (u32)(total - IP), ip + 12, 8), tcp, total - IP))) {
        bad_checksums++;
        return;
    }
    usize header = (usize)(tcp[12] >> 4) * 4;
    if (header < TCP || header > total - IP) return;
    const u8 *data = tcp + header;
    usize n = total - IP - header;
    u8 flags = tcp[13];
    u32 port = get16(tcp), local = get16(tcp + 2), seq = get32(tcp + 4), ack = get32(tcp + 8);
    Conn *c = 0, *free_slot = 0;
    usize handshakes = 0;
    if (!port) return;
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *p = &connections[i];
        if (p->state == HANDSHAKE) handshakes++;
        if (p->state == FREE) {
            if (!free_slot) free_slot = p;
        } else if (p->state != DEAD && local == p->local && port == p->remote &&
                   !memcmp(ip + 12, p->ip, 4)) {
            c = p;
            break;
        }
    }

    if ((flags & (SYN | ACK | FIN | RST)) == SYN) {
        if (c) return; /* Retransmit SYN-ACK only on its existing timer. */
        if (!listener || local != listener) return;
        if (handshakes >= HANDSHAKES) { backlog_full++; return; }
        u32 limit = peer_mss(tcp + TCP, header - TCP);
        if (!limit) return;
        if (!free_slot) free_slot = reclaim_closed_slot();
        if (!free_slot) free_slot = reclaim_idle_slot();
        if (!free_slot) { backlog_full++; connection_full++; return; }
        c = free_slot;
        memset(c, 0, sizeof *c);
        memcpy(c->mac, packet + 6, 6);
        memcpy(c->ip, ip + 12, 4);
        c->remote = port;
        c->local = local;
        c->snd = (sequence += 65537);
        c->rcv = seq + 1;
        c->window = c->max_window = get16(tcp + 14);
        init_sender(c, limit);
        c->accept_deadline = time_ns() + HANDSHAKE_NS;
        claim_conn(c, HANDSHAKE);
        c->flight = SYN;
        return;
    }
    if (!c) return;
    if (!c->accepted && expire_unaccepted(c, time_ns())) return;
    if (c->state == CONNECTING) {
        if (!c->retries || ack != c->snd + 1) return;
        if ((flags & (RST | ACK)) == (RST | ACK)) { closed(c); return; }
        if ((flags & (SYN | ACK | FIN)) != (SYN | ACK)) return;
        u32 limit = peer_mss(tcp + TCP, header - TCP);
        if (!limit) return;
        c->snd = ack;
        c->rcv = seq + 1;
        c->window = c->max_window = get16(tcp + 14);
        c->window_seq = seq;
        c->window_ack = ack;
        init_sender(c, limit);
        c->state = ESTABLISHED;
        c->flight = 0;
        c->sent = 0;
        c->ack = true;
        return;
    }
    if (flags & SYN) {
        if (c->outbound && (flags & (SYN | ACK | RST)) == (SYN | ACK) && seq + 1 == c->rcv)
            c->ack = true;
        return;
    }
    if (flags & RST) {
        if (seq == c->rcv) closed(c);
        return;
    }
    if (!(flags & ACK)) return;

    if (c->state == HANDSHAKE) {
        if (seq != c->rcv || !c->sent || ack != c->snd + 1) return;
        c->window_seq = seq;
        c->window_ack = ack;
    }

    usize window = c->closing ? RX_SIZE : RX_SIZE - c->rx_len;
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
        older_acks++;
        progress = 0;
    } else if (progress > c->sent) { c->ack = true; return; }
    if (progress) {
        u64 now = time_ns();
        if (c->flight == PSH) ack_data(c, ack, progress, now);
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
            c->accept_deadline = now + ACCEPT_NS;
        }
        if (!c->tx_len) {
            c->flight = 0;
            if (c->closing) release_buffers(c);
        }
        c->retry = c->sent ? now + c->rto : 0;
        c->retries = 0;
    } else if (!older_ack && !c->mtu_recovery && c->flight == PSH && c->sent && !c->retries && c->window &&
               !occupied && seq == c->rcv && get16(tcp + 14) == c->window) {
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
    if (c->state == WAIT_DATA) {
        if (c->closing) {
            if (occupied) c->ack = true;
            return;
        }
        if (!n && (!listen_on_handshake || (flags & FIN))) {
            if ((flags & FIN) && seq == c->rcv) {
                c->rcv++;
                c->closing = c->eof = c->ack = true;
                c->linger = time_ns() + LINGER_NS;
            }
            return;
        }
        if (!claim_payload(c)) {
            (void)segment(c, c->snd, RST | ACK, 0, 0);
            free_conn(c);
            return;
        }
        c->state = ESTABLISHED;
    }
    if (c->state != ESTABLISHED) return;
    if (!older_ack && (seq_before(c->window_seq, seq) ||
        (seq == c->window_seq && !seq_before(ack, c->window_ack)))) {
        u32 advertised = get16(tcp + 14);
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
        receive_data(c, seq, data, n, flags & FIN, window);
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

static void send_queued(Conn *c, u64 now) {
    usize mss = c->path_mss;
    if (c->sent && c->window && c->retries >= 2 && now >= c->retry) {
        u32 smaller = mss > 1240 ? 1240 : 536;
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
                if (!segment(c, c->snd + (u32)c->resend, PSH | ACK, c->resend, n)) break;
                c->resend += n;
            }
            if (c->resend != start) {
                c->last_data_at = now;
                c->measured_at = 0;
                c->retry = now + min_size(c->rto << min_size(c->retries, 4), MAX_RETRY_NS);
                c->ack = false;
#ifdef GREENFIELD_TCP_FAIR_TX
                tx_more |= c->resend < limit;
#endif
            }
            return;
        }
    }
    if (c->fast_pending && c->sent && c->window) {
        usize n = min_size(c->sent, min_size(mss, c->window));
        if (!segment(c, c->snd, PSH | ACK, 0, n)) return;
        c->last_data_at = now;
        c->measured_at = 0;
        c->fast_pending = false;
        c->retry = now + c->rto;
        c->ack = false;
        fast_retransmits++;
        return;
    }
    if (c->sent && now >= c->retry) {
        if (c->retries == MAX_RETRIES) { closed(c); return; }
        usize n = min_size(c->sent, min_size(mss, max_size(1, c->window)));
        if (!segment(c, c->snd, PSH | ACK, 0, n)) return;
        c->last_data_at = now;
        c->measured_at = 0;
        c->fast_recovery = c->fast_pending = false;
        c->dup_acks = 0;
        c->resend = n;
        if (c->window) {
            timeout_retransmits++;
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
    for (u32 packets = 0; c->sent < limit && packets < TX_TURN; packets++) {
        usize n = min_size(limit - c->sent, mss);
        if (!segment(c, c->snd + (u32)c->sent, PSH | ACK, c->sent, n)) break;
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
#ifdef GREENFIELD_TCP_FAIR_TX
    tx_more |= c->sent < limit;
#endif
}

static bool listen_tcp(unsigned short port, bool on_handshake) {
    Net net;
    if (!port || listener || active || !net_open(&net, false) || !net.config.address ||
        time_ns() >= net.config.expires) return false;
    if (!net_bind(BOOT_NET_TCP, port, true)) return false;
    memcpy(mac, net.mac, 6);
    put32(guest_ip, net.config.address);
    lease_end = net.config.expires;
    sequence = (u32)time_ns();
    listener = port;
    listen_on_handshake = on_handshake;
    return true;
}

bool tcp_listen_requests(unsigned short port) { return listen_tcp(port, false); }

bool tcp_listen_connections(unsigned short port) { return listen_tcp(port, true); }

i64 tcp_connect(Net *net, u32 address, unsigned short port) {
    return tcp_connect_until(net, address, port, time_ns() + 3 * NET_SECOND);
}

i64 tcp_connect_until(Net *net, u32 address, unsigned short port, u64 end) {
    if (!port || listener || !net_route(net, address) || time_ns() >= end) return TCP_CLOSED;
    usize slot = 0;
    while (slot < CONNECTIONS && connections[slot].state != FREE) slot++;
    if (slot == CONNECTIONS) { connection_full++; return TCP_CLOSED; }
    active = true;
    memcpy(mac, net->mac, 6);
    put32(guest_ip, net->config.address);
    lease_end = net->config.expires;
    Conn *c = &connections[slot];
    memset(c, 0, sizeof *c);
    if (!claim_payload(c)) return TCP_CLOSED;
    memcpy(c->mac, net->neighbor_mac, 6);
    put32(c->ip, address);
    u64 now = time_ns();
    if (!ephemeral) ephemeral = (u32)(now >> 16);
    c->local = 49152u + (++ephemeral & 16383u);
    if (!net_bind(BOOT_NET_TCP, c->local, false)) {
        release_payload(c);
        return TCP_CLOSED;
    }
    c->remote = port;
    c->snd = (u32)now;
    claim_conn(c, CONNECTING);
    c->flight = SYN;
    c->outbound = c->accepted = true;
    while (c->state == CONNECTING && time_ns() < end) {
        tcp_pump();
        if (c->state == CONNECTING) tcp_wait(end);
    }
    if (c->state == ESTABLISHED) return (i64)(slot + 1);
    free_conn(c);
    return TCP_CLOSED;
}

void tcp_wait(u64 deadline) {
    u64 next = tcp_deadline();
    net_wait(next && next < deadline ? next : deadline);
}

void tcp_pump(void) {
    if (!listener && !active) return;
    if (lease_end != (u64)-1 && time_ns() >= lease_end)
        die("network: IPv4 lease expired; renew or reacquire it");
    static BootNetFrame receive[BOOT_NET_BATCH_MAX];
    (void)flush_packets();
    for (usize batch = 0; batch < 4; batch++) {
        i64 n = boot_call(BOOT_NET_BATCH, (usize)receive, 0x100u | BOOT_NET_BATCH_MAX);
        if (n == BOOT_NET_LINK_CHANGED) die("network: link changed; recheck IPv4 configuration");
        if (n < 0 || n > BOOT_NET_BATCH_MAX) die("guest Ethernet batch receive failed");
        for (usize i = 0; i < (usize)n; i++)
            incoming(receive[i].bytes, receive[i].len, receive[i].delivered_ns, receive[i].device_ns);
        if (n < BOOT_NET_BATCH_MAX) break;
    }
    u64 now = time_ns();
#ifdef GREENFIELD_TCP_FAIR_TX
    usize first = tx_turn;
    tx_turn = (tx_turn + 1) % CONNECTIONS;
    tx_more = false;
#else
    const usize first = 0;
#endif
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[(first + i) % CONNECTIONS];
        if (c->state == FREE || c->state == DEAD) continue;
        if (expire_unaccepted(c, now)) continue;
        if (!c->flight && (c->closing || c->finish) && !c->fin_sent) {
            c->flight = FIN;
            c->retries = 0;
            c->fin_sent = true;
        }
        if (c->flight == PSH) send_queued(c, now);
        else if (c->flight && (!c->retries || now >= c->retry)) {
            if (c->retries == MAX_RETRIES) { closed(c); continue; }
            u8 flags = c->state == CONNECTING ? SYN : c->flight | ACK;
            if (segment(c, c->snd, flags, 0, 0)) {
                c->sent = 1;
                c->retry = now + min_size(RETRY_NS << min_size(c->retries, 4), MAX_RETRY_NS);
                c->retries++;
                c->ack = false;
            }
        }
        if (c->ack) {
            u32 seq = c->snd + (u32)c->sent;
            if (segment(c, seq, ACK, 0, 0)) c->ack = false;
        }
        if (c->closing && ((!c->flight && c->eof && !c->ack) || now >= c->linger)) free_conn(c);
    }
    if (!flush_packets()) {
        // A full device queue may defer frames to the next pump, after a cancel.
        for (usize i = 0; i < queued; i++) {
            BootNetFrame *p = &outgoing[i];
            if (p->tail_len) memcpy(p->bytes + p->len - p->tail_len, p->tail, p->tail_len);
            p->tail_len = 0;
        }
    }
}

static Conn *lookup(u64 handle) {
    if (handle < 1 || handle > CONNECTIONS) die("invalid guest TCP handle");
    Conn *c = &connections[handle - 1];
    if (!c->accepted || c->closing || c->state == FREE) die("guest TCP handle is closed");
    return c;
}

i64 tcp_accept(void) {
    for (usize i = 0; i < CONNECTIONS; i++) {
        Conn *c = &connections[i];
        if (c->state != ESTABLISHED || c->accepted) continue;
        c->accepted = true;
        return (i64)(i + 1);
    }
    return TCP_AGAIN;
}

#ifdef GREENFIELD_DOCS_BENCH_TRACE
bool tcp_probe_rx(u64 handle, u64 *delivered, u64 *readable) {
    const Conn *c = lookup(handle);
    *delivered = c->probe_delivered;
    *readable = c->probe_readable;
    return c->probe_read_drained && *delivered && *readable >= *delivered;
}

void tcp_probe_tx(u64 handle) {
    Conn *c = lookup(handle);
    c->probe_tx_seq = c->snd + (u32)c->tx_len;
    c->probe_tx_at = c->probe_observed;
}
#endif

i64 tcp_recv(u64 handle, void *buf, usize len) {
    Conn *c = lookup(handle);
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
    if (!c->rx_len && c->state == DEAD) release_payload(c);
    c->ack = true;
    return (i64)n;
}

#ifdef GREENFIELD_TCP_DIRECT_RX
bool tcp_post_read(u64 handle, void *buf, usize len, usize *received) {
    Conn *c = lookup(handle);
    if (!len || c->read_done || c->rx_len || c->rx_ahead || c->eof || c->state == DEAD) return false;
    c->read_buf = buf;
    c->read_cap = len;
    c->read_done = received;
    return true;
}

void tcp_end_read(u64 handle) {
    Conn *c = lookup(handle);
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    if (*c->read_done) c->probe_read_drained = !c->rx_len;
#endif
    c->read_done = 0;
    c->read_buf = 0;
    c->read_cap = 0;
}
#endif

i64 tcp_send(u64 handle, const void *buf, usize len) {
    Conn *c = lookup(handle);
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

i64 tcp_send_loan(u64 handle, const void *buf, usize len) {
    Conn *c = lookup(handle);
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
    tx_loan_bytes += n;
    return (i64)n;
}

i64 tcp_loan_done(u64 handle) {
    Conn *c = lookup(handle);
    if (c->state == DEAD) return TCP_CLOSED;
    return c->loan ? TCP_AGAIN : 0;
}

void tcp_abort_loan(u64 handle) { closed(lookup(handle)); }

void tcp_finish(u64 handle) {
    lookup(handle)->finish = true;
}

i64 tcp_finish_status(u64 handle) {
    Conn *c = lookup(handle);
    if (c->state == DEAD) return TCP_CLOSED;
    return c->finish && c->fin_sent && !c->flight ? 0 : TCP_AGAIN;
}

u64 tcp_deadline(void) {
#ifdef GREENFIELD_TCP_FAIR_TX
    if (tx_more && !queued) return 1;
#endif
    u64 deadline = lease_end == (u64)-1 ? 0 : lease_end;
    /* A deferred batch already waits for TX space via BOOT_NET_IDLE. */
    u64 blocked_at = queued ? time_ns() : 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        const Conn *c = &connections[i];
        if (c->state == FREE || c->state == DEAD) continue;
        if (!queued && (c->ack || (c->flight && !c->retry) ||
            (!c->flight && !c->fin_sent && (c->closing || c->finish)))) return 1;
        u64 at = c->flight ? c->retry : 0;
        if (queued && at <= blocked_at) at = 0;
        if (!c->accepted && (!at || c->accept_deadline < at)) at = c->accept_deadline;
        if (c->closing && (!at || c->linger < at)) at = c->linger;
        if (at && (!deadline || deadline > at)) deadline = at;
    }
    return deadline;
}

void tcp_close(u64 handle) {
    Conn *c = lookup(handle);
    if (c->state == DEAD) free_conn(c);
    else {
        c->closing = true;
        c->rx_len = 0;
        c->linger = time_ns() + LINGER_NS;
        if (!c->tx_len) release_payload(c);
    }
}

TcpMetrics tcp_metrics(void) {
    u64 waiting = 0;
    for (usize i = 0; i < CONNECTIONS; i++) {
        waiting += connections[i].state == WAIT_DATA && !connections[i].closing;
    }
    TcpMetrics metrics = {.pool_bytes = sizeof pool, .pool_peak = buffers_peak,
        .fast_retransmits = fast_retransmits, .timeout_retransmits = timeout_retransmits,
        .reordered_bytes = reordered_bytes, .bad_checksums = bad_checksums, .backlog_full = backlog_full,
        .payload_full = payload_full, .tx_deferrals = tx_deferrals, .older_acks = older_acks,
        .tx_loan_bytes = tx_loan_bytes,
        .slow_ack_drained = slow_ack_drained, .slow_ack_cwnd = slow_ack_cwnd,
        .slow_ack_window = slow_ack_window, .slow_ack_recovery = slow_ack_recovery,
        .slow_ack_tx_busy = slow_ack_tx_busy, .slow_ack_runnable = slow_ack_runnable,
        .connection_slots = connections_used, .buffers_used = buffers_used, .reclaimed_closes = reclaimed_closes,
        .connection_capacity = CONNECTIONS, .connection_peak = connections_peak,
        .connection_full = connection_full, .buffer_capacity = BUFFERS,
        .awaiting_data = waiting, .reclaimed_idle = reclaimed_idle,
        .handshake_timeouts = handshake_timeouts, .idle_timeouts = idle_timeouts};
#ifdef GREENFIELD_TCP_CLOSE_RESERVE
    metrics.close_reserve_bytes = sizeof close_pool;
    metrics.retained_closes = retained_closes;
    metrics.retained_in_use = retained_in_use;
#endif
#ifdef GREENFIELD_TCP_DIRECT_RX
    metrics.direct_rx_bytes = direct_rx_bytes;
#endif
    return metrics;
}
