#include "io.h"
#include "doc.h"
#include "websocket.h"
#include "docs_assets.h"
#include "tls/tls13_server.h"
#include "crypto/crypto_util.h"
#ifdef GREENFIELD_GUEST
#include "kernel_boot.h"
#include "tcp_greenfield.h"
#endif

enum {
    CLIENTS = 8, BUFFER = DOC_PACKET + 32, HTTP_MAX = 4096, HTTP_REQUESTS = 128,
    LOG_MAX = 16 * 1024 * 1024, LOG_HEADER = 12, LOG_MAGIC = 0x44435231,
    BATCH_OPS = 8, BATCH_BYTES = 64 * 1024, BATCH_NS = 1000000,
    RESUME = 1, SUBMIT = 2, RECORD = 3, READY = 4, ACK = 5, ERROR = 6, PRESENCE = 7,
    SYNC_V1 = 1, SYNC_PRESENCE = 2,
    STORAGE = 5
};
#define SOCKET_NS 5000000000ull
#define ACTIVE_WRITER_NS 50000000ull
typedef struct Record { u32 offset, len; u64 staged_at, durable_at; } Record;
typedef struct Secure {
    Tls13Server tls;
    u32 received, size, sent, chunk, plain_len, plain_at;
    bool open, close_sent;
    u8 rx[TLS13_WIRE_MAX], tx[TLS13_WIRE_MAX], plain[TLS13_WIRE_MAX];
} Secure;
typedef struct Client {
    u64 fd, input_deadline, frame_deadline, send_deadline, durable_at;
    u64 last_edit;
    IoOp read, write, close;
    u32 received, size, sent, next, replay_to, http_requests;
    const u8 *tail;
    u32 tail_len;
    u8 presence_sent;
    bool live, upgraded, subscribed, ready, stop, close_after, storage_message;
    bool reading, sending, closing, presence;
    Secure *secure;
    u8 rx[BUFFER], tx[BUFFER];
} Client;
typedef struct Metrics {
    u64 edits, batches, validation_ns, queue_ns, write_ns, sync_ns, sends, broadcast_ns, max_lag, timeouts;
    u64 tls_rejected;
#ifdef GREENFIELD_DOCS_TLS
    u64 tls_flights, tls_flight_ns, tls_sign_ns, tls_established;
#endif
    u64 timed_batches;
} Metrics;
typedef struct Server {
    Io *io;
    Ctx *ctx;
    Secure *secure;
    Tls13ServerCredentials *creds;
    u64 log, listener;
    Out host, origin;
    IoOp accept, file, cancel;
    IoOp *target;
    Doc doc; // Includes staged edits; only records below committed may be sent.
    Record records[DOC_OPS];
    u8 *journal;
    u32 end, committed, staged, wrote, turn;
    u64 batch_wait, batch_deadline, file_at;
    Metrics metrics;
    bool flushing, seal, adaptive;
#ifdef RT_DEBUG
    u32 test_fault;
#endif
    bool storage_failed, accepting, file_pending, cancelling, target_done;
    Client client[CLIENTS];
} Server;

static u64 handle(i64 value, const char *what) {
    if (value < 0) die_os(what, (u32)-value);
    return (u64)value;
}

static u64 startup_io(Io *io, IoOp op) {
    IoOp *done;
    if (!io_submit(io, &op) || io_wait(io, &done, 1) != 1 || done != &op)
        die("docs: unexpected startup completion");
    if (op.status) die_os("read or sync log", (u32)op.os[1]);
    return op.result;
}

static usize load_asset(Io *io, const char *path, u8 *buf, usize capacity) {
    u64 fd = handle(io_open_read(path), "open TLS credential");
    usize n = 0;
    while (n < capacity) {
        u64 count = startup_io(io, (IoOp){.kind = IO_READ, .handle = fd, .offset = n,
                               .buf = buf + n, .len = (u32)(capacity - n)});
        if (!count) break;
        n += (usize)count;
    }
    startup_io(io, (IoOp){.kind = IO_CLOSE, .handle = fd});
    return n;
}

static u32 checksum(const u8 *p, u32 size) {
    u32 h = 2166136261u;
    for (u32 i = 0; i < size; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void replay(Server *s) {
    u32 size = 0;
    while (size < LOG_MAX) {
        u64 n = startup_io(s->io, (IoOp){.kind = IO_READ, .handle = s->log, .offset = size,
                           .buf = s->journal + size, .len = LOG_MAX - size});
        if (!n) break;
        size += (u32)n;
    }
    u8 extra;
    if (size == LOG_MAX && startup_io(s->io, (IoOp){.kind = IO_READ, .handle = s->log,
                                        .offset = size, .buf = &extra, .len = 1}))
        die("docs: log exceeds capacity");
    while (size - s->end >= LOG_HEADER) {
        const u8 *p = s->journal + s->end;
        u32 len = doc_u32(p + 4);
        if (doc_u32(p) != LOG_MAGIC || len < DOC_HEADER || len > DOC_PACKET)
            die("docs: corrupt log header");
        if (size - s->end - LOG_HEADER < len) break;
        u32 offset = s->end + LOG_HEADER, index = s->doc.count;
        if (doc_u32(p + 8) != checksum(p + LOG_HEADER, len) ||
            doc_apply(&s->doc, p + LOG_HEADER, len, 1) != DOC_OK)
            die("docs: corrupt log record");
        s->records[index] = (Record){.offset = offset, .len = len};
        s->end = offset + len;
    }
    if (size != s->end) {
        handle(io_resize_file(s->log, s->end), "truncate incomplete log tail");
        warn("docs: truncated incomplete log tail");
    }
    if (size) startup_io(s->io, (IoOp){.kind = IO_SYNC, .handle = s->log});
    s->committed = s->doc.count;
}

static u32 cstrlen(const char *s) {
    u32 i = 0;
    while (s[i]) i++;
    return i;
}

static bool same(const u8 *p, u32 n, const char *s) {
    return n == cstrlen(s) && !memcmp(p, s, n);
}

static u8 lower(u8 c) { return c >= 'A' && c <= 'Z' ? (u8)(c + ('a' - 'A')) : c; }

static bool case_same(const u8 *p, u32 n, const char *s) {
    if (n != cstrlen(s)) return false;
    for (u32 i = 0; i < n; i++) if (lower(p[i]) != (u8)s[i]) return false;
    return true;
}

static bool space(u8 c) { return c == ' ' || c == '\t'; }

static bool field_name(u8 c) {
    if ((lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9')) return true;
    for (const char *p = "!#$%&'*+-.^_`|~"; *p; p++)
        if (c == (u8)*p) return true;
    return false;
}

static bool token(const u8 *p, u32 n, const char *word) {
    u32 at = 0;
    while (at < n) {
        while (at < n && space(p[at])) at++;
        u32 start = at;
        while (at < n && p[at] != ',') at++;
        u32 end = at;
        while (end > start && space(p[end - 1])) end--;
        if (case_same(p + start, end - start, word)) return true;
        if (at < n) at++;
    }
    return false;
}

static void tx_add(Client *c, const void *p, u32 n) {
    if (n > BUFFER - c->size) die("docs: response exceeds buffer");
    memcpy(c->tx + c->size, p, n);
    c->size += n;
}

static void tx_text(Client *c, const char *s) { tx_add(c, s, cstrlen(s)); }

static void tx_immutable(Client *c, const u8 *bytes, u32 n) {
    if (!n) return;
    if (c->secure && n < 4096) tx_add(c, bytes, n);
    else {
        c->tail = bytes;
        c->tail_len = n;
        c->size += n;
    }
}

typedef enum Cache { NO_STORE, VERSIONED_ASSET, HTML, HTML_NOT_MODIFIED } Cache;

static void cached_response(Client *c, const char *type, const u8 *bytes, u32 n, bool immutable, Cache cache) {
    if (cache == HTML_NOT_MODIFIED) tx_text(c, "HTTP/1.1 304 Not Modified\r\n");
    else {
        tx_text(c, type ? "HTTP/1.1 200 OK\r\nContent-Type: " :
                          "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n");
        if (type) { tx_text(c, type); tx_text(c, "\r\n"); }
    }
    tx_text(c, c->close_after ? "Connection: close\r\n" : "Connection: keep-alive\r\n");
    if (cache == HTML || cache == HTML_NOT_MODIFIED)
        tx_text(c, "Cache-Control: no-cache\r\nETag: " ASSET_HTML_ETAG "\r\n");
    else if (cache == VERSIONED_ASSET)
        tx_text(c, "Cache-Control: public, max-age=31536000, immutable\r\n");
    else tx_text(c, "Cache-Control: no-store\r\n");
    tx_text(c, "X-Content-Type-Options: nosniff\r\n");
    if (cache == HTML_NOT_MODIFIED) { tx_text(c, "\r\n"); return; }
    Out count = {0};
    out_u64(&count, n);
    tx_text(c, "Content-Length: ");
    tx_add(c, count.data, (u32)count.used);
    tx_text(c, "\r\n\r\n");
    if (immutable) tx_immutable(c, bytes, n);
    else if (n) tx_add(c, bytes, n);
}

static void response(Client *c, const char *type, const u8 *bytes, u32 n, bool immutable) {
    cached_response(c, type, bytes, n, immutable, NO_STORE);
}

static bool html_etag_matches(const u8 *p, u32 n) {
    while (n) {
        while (n && space(*p)) { p++; n--; }
        u32 width = 0;
        while (width < n && p[width] != ',') width++;
        u32 end = width;
        while (end && space(p[end - 1])) end--;
        u32 weak = end >= 2 && p[0] == 'W' && p[1] == '/' ? 2 : 0;
        if (same(p, end, "*") || same(p + weak, end - weak, ASSET_HTML_ETAG)) return true;
        if (width == n) break;
        p += width + 1;
        n -= width + 1;
    }
    return false;
}

static void health(Server *s, Client *c) {
    Out out = {0};
    Metrics *m = &s->metrics;
    out_text(&out, s->storage_failed ? "{\"writable\":false" : "{\"writable\":true");
#define METRIC(name) do { out_text(&out, ",\"" #name "\":"); out_u64(&out, m->name); } while (0)
    METRIC(edits);
    METRIC(batches);
    METRIC(validation_ns);
    METRIC(queue_ns);
    METRIC(write_ns);
    METRIC(sync_ns);
    METRIC(sends);
    METRIC(broadcast_ns);
    METRIC(max_lag);
    METRIC(timeouts);
    METRIC(tls_rejected);
#ifdef GREENFIELD_DOCS_TLS
    METRIC(tls_flights);
    METRIC(tls_flight_ns);
    METRIC(tls_sign_ns);
    METRIC(tls_established);
#endif
    METRIC(timed_batches);
#undef METRIC
#ifdef GREENFIELD_GUEST
    out_text(&out, ",\"dma_payload_bytes\":");
    out_u64(&out, (u64)boot_call(BOOT_NET_STATS, 0, 0));
    out_text(&out, ",\"net_interrupts\":");
    out_u64(&out, (u64)boot_call(BOOT_NET_STATS, 1, 0));
#endif
    out_text(&out, "}\n");
    response(c, "application/json", (const u8 *)out.data, (u32)out.used, false);
}

#ifdef GREENFIELD_GUEST
static void net_health(Client *c) {
    Out out = {0};
    TcpMetrics tcp = tcp_metrics();
    out_text(&out, "{\"pool_bytes\":");
    out_u64(&out, tcp.pool_bytes);
#define METRIC(name, value) do { out_text(&out, ",\"" #name "\":"); out_u64(&out, (value)); } while (0)
    METRIC(pool_peak, tcp.pool_peak);
    METRIC(connection_slots, tcp.connection_slots);
    METRIC(buffers_used, tcp.buffers_used);
    METRIC(fast_retransmits, tcp.fast_retransmits);
    METRIC(timeout_retransmits, tcp.timeout_retransmits);
    METRIC(reordered_bytes, tcp.reordered_bytes);
    METRIC(timer_arms, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TIMER_ARMS, 0));
    METRIC(irq_waits, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_IRQ_WAITS, 0));
    METRIC(tx_full, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_FULL, 0));
    METRIC(tx_resets, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_RESETS, 0));
    METRIC(tx_peak, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_PEAK, 0));
    METRIC(event_idx, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_EVENT_IDX, 0));
    METRIC(queue_publishes, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_QUEUE_PUBLISHES, 0));
    METRIC(queue_frames, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_QUEUE_FRAMES, 0));
    METRIC(rx_kicks, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_RX_KICKS, 0));
    METRIC(tx_kicks, (u64)boot_call(BOOT_NET_STATS, BOOT_NET_TX_KICKS, 0));
#undef METRIC
    out_text(&out, "}\n");
    response(c, "application/json", (const u8 *)out.data, (u32)out.used, false);
}

static void net_load(Client *c) {
    Out out = {0};
    TcpMetrics tcp = tcp_metrics();
    out_text(&out, "{\"bad_checksums\":");
    out_u64(&out, tcp.bad_checksums);
#define METRIC(name) do { out_text(&out, ",\"" #name "\":"); out_u64(&out, tcp.name); } while (0)
    METRIC(backlog_full);
    METRIC(payload_full);
    METRIC(tx_deferrals);
    METRIC(older_acks);
    METRIC(reclaimed_closes);
    METRIC(close_reserve_bytes);
    METRIC(retained_closes);
    METRIC(retained_in_use);
    METRIC(awaiting_data);
    METRIC(reclaimed_idle);
    METRIC(handshake_timeouts);
    METRIC(idle_timeouts);
#undef METRIC
    out_text(&out, "}\n");
    response(c, "application/json", (const u8 *)out.data, (u32)out.used, false);
}
#endif

static u32 line_end(const u8 *p, u32 start, u32 size) {
    for (u32 i = start; i + 1 < size; i++)
        if (p[i] == '\r' && p[i + 1] == '\n') return i;
    return size;
}

static void consume(Client *c, u32 n) {
    c->received -= n;
    memmove(c->rx, c->rx + n, c->received);
}

static void http(Server *s, Client *c) {
    const u8 *p = c->rx;
    u32 size = (u32)min_size(c->received, HTTP_MAX), end = 0;
    for (u32 i = 0; i + 4 <= size; i++)
        if (!memcmp(p + i, "\r\n\r\n", 4)) { end = i + 4; break; }
    if (!end) { if (size == HTTP_MAX) c->stop = true; return; }

    u32 line = line_end(p, 0, end);
    static const char suffix[] = " HTTP/1.1";
    u32 target_end = line >= sizeof suffix - 1 ? line - (sizeof suffix - 1) : 0;
    bool valid = target_end > 4 && !memcmp(p, "GET /", 5) &&
                 !memcmp(p + target_end, suffix, sizeof suffix - 1);
    for (u32 i = 4; valid && i < target_end; i++)
        if (p[i] <= 0x20 || p[i] >= 0x7f) valid = false;
    bool ws = same(p, line, "GET /sync HTTP/1.1");
    bool host = false, origin = false, version = false, up = false, conn = false, close = false;
    bool html_cached = false;
    bool content_length = false;
    const u8 *key = 0;
    u32 key_len = 0;
    for (u32 at = line + 2; valid && at < end - 2;) {
        u32 next = line_end(p, at, end), colon = at;
        while (colon < next && field_name(p[colon])) colon++;
        if (colon == at || colon == next || p[colon] != ':') { valid = false; break; }
        for (u32 i = colon + 1; i < next; i++)
            if ((p[i] < 0x20 && p[i] != '\t') || p[i] == 0x7f) { valid = false; break; }
        u32 value = colon + 1, stop = next;
        while (value < stop && space(p[value])) value++;
        while (stop > value && space(p[stop - 1])) stop--;
        u32 n = stop - value, name = colon - at;
        if (case_same(p + at, name, "host")) {
            if (host || n != s->host.used || memcmp(p + value, s->host.data, n)) valid = false;
            host = true;
        } else if (case_same(p + at, name, "origin")) {
            if (origin || n != s->origin.used || memcmp(p + value, s->origin.data, n)) valid = false;
            origin = true;
        } else if (case_same(p + at, name, "if-none-match")) {
            html_cached |= html_etag_matches(p + value, n);
        } else if (case_same(p + at, name, "upgrade")) {
            up |= token(p + value, n, "websocket");
        } else if (case_same(p + at, name, "connection")) {
            conn |= token(p + value, n, "upgrade");
            close |= token(p + value, n, "close");
        } else if (case_same(p + at, name, "content-length")) {
            if (content_length || !n) valid = false;
            content_length = true;
            for (u32 i = value; i < stop; i++) if (p[i] != '0') valid = false;
        } else if (case_same(p + at, name, "transfer-encoding") || case_same(p + at, name, "expect")) {
            valid = false;
        } else if (case_same(p + at, name, "sec-websocket-version")) {
            version |= same(p + value, n, "13");
        } else if (case_same(p + at, name, "sec-websocket-key")) {
            if (key) valid = false;
            key = p + value; key_len = n;
        }
        at = next + 2;
    }
    char accept[29];
    if (!valid || !host) {
        c->close_after = true;
        c->input_deadline = 0;
        tx_text(c, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        return;
    }
    if (ws && !close && origin && version && up && conn && key && ws_accept(key, key_len, accept)) {
        tx_text(c, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                   "Connection: Upgrade\r\nSec-WebSocket-Accept: ");
        tx_text(c, accept);
        tx_text(c, "\r\n\r\n");
        c->upgraded = true;
        c->input_deadline = time_ns() + SOCKET_NS;
        consume(c, end);
        return;
    }
    c->input_deadline = 0;
    c->close_after = close || ws || ++c->http_requests == HTTP_REQUESTS;
    if (same(p, line, "GET / HTTP/1.1")) {
        cached_response(c, "text/html; charset=utf-8", asset_html, sizeof asset_html, true,
                        html_cached ? HTML_NOT_MODIFIED : HTML);
    } else if (same(p, line, "GET /health HTTP/1.1")) {
        health(s, c);
#ifdef GREENFIELD_GUEST
    } else if (same(p, line, "GET /net-health HTTP/1.1")) {
        net_health(c);
    } else if (same(p, line, "GET /net-load HTTP/1.1")) {
        net_load(c);
#endif
    } else {
        static const struct { const char *name, *type; const u8 *bytes; u32 len; } assets[] = {
            {"app.js", "text/javascript; charset=utf-8", asset_js, sizeof asset_js},
            {"markdown.mjs", "text/javascript; charset=utf-8", asset_markdown, sizeof asset_markdown},
            {"visual.mjs", "text/javascript; charset=utf-8", asset_visual, sizeof asset_visual},
            {"edit.wasm", "application/wasm", asset_wasm, sizeof asset_wasm},
        };
        u32 start = 0;
        bool versioned = false;
        if (line > 5 && !memcmp(p, "GET /", 5)) {
            start = 5;
            u32 prefix = sizeof ASSET_PREFIX - 2;
            versioned = line - start > prefix && !memcmp(p + start, &ASSET_PREFIX[1], prefix);
            if (versioned) start += prefix;
        }
        u32 i = 0;
        for (; start && i < sizeof assets / sizeof assets[0]; i++) {
            u32 n = cstrlen(assets[i].name);
            if (line - start != n + 9 || memcmp(p + start, assets[i].name, n) ||
                !same(p + start + n, 9, " HTTP/1.1")) continue;
            cached_response(c, assets[i].type, assets[i].bytes, assets[i].len, true,
                            versioned ? VERSIONED_ASSET : NO_STORE);
            break;
        }
        if (!start || i == sizeof assets / sizeof assets[0]) response(c, 0, 0, 0, false);
    }
    consume(c, end);
}

static void message(Client *c, u8 type, const u8 *p, u32 n) {
    c->size = ws_header(c->tx, 2, n + 1);
    tx_add(c, &type, 1);
    if (n) tx_add(c, p, n);
}

static void refuse(Client *c, u8 status) { message(c, ERROR, &status, 1); }

static u64 batch_wait(const Server *s, const Client *writer, u64 now) {
    if (!s->adaptive) return s->batch_wait;
    for (u32 i = 0; i < CLIENTS; i++) {
        const Client *c = &s->client[i];
        if (c != writer && c->live && !c->stop && c->last_edit && now - c->last_edit < ACTIVE_WRITER_NS)
            return s->batch_wait;
    }
    return 0;
}

static void receive(Server *s, Client *c, u8 *p, u32 n) {
    if (!c->subscribed && n == 6 && p[0] == RESUME && (p[1] == SYNC_V1 || p[1] == SYNC_PRESENCE)) {
        u32 cursor = doc_u32(p + 2);
        if (cursor > s->committed) { c->stop = true; return; }
        c->subscribed = true;
        c->presence = p[1] == SYNC_PRESENCE;
        c->next = cursor + 1;
        c->replay_to = s->committed;
        c->input_deadline = 0;
        return;
    }
    if (!c->ready || n < 1 + DOC_HEADER || p[0] != SUBMIT) { c->stop = true; return; }
    p++; n--;
    u32 existing = doc_seen(&s->doc, p);
    if (existing) {
        if (existing > s->committed && s->storage_failed) { refuse(c, STORAGE); return; }
        Record r = s->records[existing - 1];
        if (r.len != n || memcmp(p, s->journal + r.offset, n)) refuse(c, DOC_BAD);
        else if (existing <= s->committed) message(c, ACK, p, DOC_KEY);
        // An identical staged edit gets the normal record only after sync.
        return;
    }
    if (s->storage_failed) { refuse(c, STORAGE); return; }
    u32 len = LOG_HEADER + n;
    if (len > LOG_MAX - s->end - s->staged) { refuse(c, DOC_LIMIT); return; }
    u64 at = time_ns();
    u32 index = s->doc.count, status = doc_apply(&s->doc, p, n, 1);
    u64 validated = time_ns();
    if (status != DOC_OK) { refuse(c, (u8)status); return; }
    s->metrics.validation_ns += validated - at;
    u32 offset = s->end + s->staged;
    u8 *dst = s->journal + offset;
    doc_put32(dst, LOG_MAGIC);
    doc_put32(dst + 4, n);
    doc_put32(dst + 8, checksum(p, n));
    memcpy(dst + LOG_HEADER, p, n);
    s->records[index] = (Record){.offset = offset + LOG_HEADER, .len = n, .staged_at = validated};
    c->last_edit = validated;
    if (!s->staged) {
        u64 wait = batch_wait(s, c, validated);
        s->batch_deadline = validated + wait;
        if (wait) s->metrics.timed_batches++;
    }
    s->staged += len;
    s->seal = !s->batch_wait || validated >= s->batch_deadline ||
              s->staged >= BATCH_BYTES || s->doc.count - s->committed == BATCH_OPS;
}

static void frames(Server *s, Client *c, u64 now) {
    while (!c->stop && !c->size && c->received) {
        if (c->received < 2) break;
        u8 *p = c->rx;
        u32 kind = p[0] & 15, n = p[1] & 127, hdr = 2;
        if ((p[0] & 0xf0) != 0x80 || !(p[1] & 128) ||
            !(kind == 2 || kind == 8 || kind == 9 || kind == 10) ||
            (kind >= 8 && n > 125)) { c->stop = true; return; }
        if (n == 126) {
            if (c->received < 4) break;
            n = doc_u16(p + 2);
            hdr = 4;
            if (n < 126) { c->stop = true; return; }
        } else if (n == 127) {
            if (c->received < 10) break;
            n = doc_u32(p + 6);
            hdr = 10;
            if (doc_u32(p + 2) || n <= 65535) { c->stop = true; return; }
        }
        if (n > DOC_PACKET + 1) { c->stop = true; return; }
        if (c->received < hdr + 4 + n) break;
        c->frame_deadline = 0;
        u8 *body = p + hdr + 4;
        if (kind == 2 && n && (body[0] ^ p[hdr]) == SUBMIT &&
            (s->flushing || s->seal ||
             (s->staged && (n - 1 + LOG_HEADER > BATCH_BYTES - s->staged ||
                            time_ns() >= s->batch_deadline)))) {
            s->seal = true;
            return;
        }
        for (u32 i = 0; i < n; i++) body[i] ^= p[hdr + (i & 3)];
        if (kind == 2) receive(s, c, body, n);
        else if (kind == 8 || kind == 9) {
            if (kind == 8 && n == 1) { c->stop = true; return; }
            c->size = ws_header(c->tx, kind == 8 ? 8u : 10u, n);
            tx_add(c, body, n);
            c->close_after = kind == 8;
        }
        consume(c, hdr + 4 + n);
    }
    if (!c->stop && !c->size && c->received && !c->frame_deadline)
        c->frame_deadline = now + SOCKET_NS;
}

static void send_history(Server *s, Client *c) {
    if (!c->subscribed) return;
    if (!c->ready && c->next > c->replay_to) {
        message(c, READY, 0, 0);
        c->ready = true;
    } else if (c->next <= s->committed) {
        u64 lag = s->committed - c->next + 1;
        if (lag > s->metrics.max_lag) s->metrics.max_lag = lag;
        Record r = s->records[c->next - 1];
        c->durable_at = r.durable_at;
        c->size = ws_header(c->tx, 2, r.len + 5);
        u8 head[5] = {RECORD};
        doc_put32(head + 1, c->next++);
        tx_add(c, head, sizeof head);
        tx_immutable(c, s->journal + r.offset, r.len);
    } else if (s->storage_failed && !c->storage_message) {
        refuse(c, STORAGE);
        c->storage_message = true;
    } else if (c->presence) {
        u8 count = 0;
        for (u32 i = 0; i < CLIENTS; i++) {
            const Client *peer = &s->client[i];
            if (peer->live && peer->subscribed && !peer->stop && !peer->close_after) count++;
        }
        if (count != c->presence_sent) {
            message(c, PRESENCE, &count, 1);
            c->presence_sent = count;
        }
    }
}

static void start(Server *s, IoOp *op, IoOp form) {
    *op = form;
    if (!io_submit(s->io, op)) die("docs: unexpected I/O saturation");
}

static void stop_client(Server *s, Client *c) {
    if (c->closing || s->target == &c->read || s->target == &c->write) return;
    IoOp *pending = c->reading ? &c->read : c->sending ? &c->write : 0;
    if (!pending) {
        start(s, &c->close, (IoOp){.kind = IO_CLOSE, .handle = c->fd});
        c->closing = true;
    } else if (!s->target) {
        s->target = pending;
        s->target_done = false;
        start(s, &s->cancel, (IoOp){.kind = IO_CANCEL, .buf = pending});
        s->cancelling = true;
    }
}

static u64 earlier(u64 a, u64 b) { return !a || (b && b < a) ? b : a; }

static void tls_receive(Server *s, Client *c) {
    Secure *q = c->secure;
    if (q->plain_len) {
        u32 n = (u32)min_size(BUFFER - c->received, q->plain_len - q->plain_at);
        memcpy(c->rx + c->received, q->plain + q->plain_at, n);
        crypto_secure_bzero(q->plain + q->plain_at, n);
        q->plain_at += n;
        c->received += n;
        if (q->plain_at == q->plain_len) q->plain_at = q->plain_len = 0;
        return;
    }
    if (q->received < 5 || q->size) return;
    u32 len = 5 + doc_u16(q->rx + 3);
    if (q->rx[1] != 3 || len > sizeof q->rx) {
        c->stop = true;
        s->metrics.tls_rejected++;
        return;
    }
    if (q->received < len) return;
    usize n = 0;
#ifdef GREENFIELD_DOCS_TLS
    u64 started = q->open ? 0 : time_ns();
#endif
    int status = tls13_server_record(s->ctx, &q->tls, s->creds, q->rx, len, q->plain, q->tx, &n);
#ifdef GREENFIELD_DOCS_TLS
    if (status == TLS13_FLIGHT) {
        s->metrics.tls_flights++;
        s->metrics.tls_flight_ns += time_ns() - started;
        s->metrics.tls_sign_ns += q->tls.flight_sign_ns;
    } else if (status == TLS13_OPEN) s->metrics.tls_established++;
#endif
    q->received -= len;
    memmove(q->rx, q->rx + len, q->received);
    switch (status) {
    case TLS13_FLIGHT: q->size = (u32)n; break;
    case TLS13_OPEN: q->open = true; break;
    case TLS13_DATA:
        q->plain_len = (u32)n;
        break;
    case TLS13_CLOSED: c->close_after = true; break;
    case TLS13_ERROR: c->stop = true; s->metrics.tls_rejected++; break;
    }
}

static void tls_send(Client *c) {
    Secure *q = c->secure;
    if (q->size || !q->open) return;
    usize n = 0;
    if (c->size) {
        u32 prefix = c->size - c->tail_len;
        const u8 *bytes;
        u32 available;
        if (c->sent < prefix) {
            bytes = c->tx + c->sent;
            available = prefix - c->sent;
        } else {
            bytes = c->tail + c->sent - prefix;
            available = c->size - c->sent;
        }
        u32 count = (u32)min_size(available, TLS13_PLAIN_MAX);
        if (!tls13_server_send(&q->tls, bytes, count, q->tx, &n)) {
            c->stop = true;
            return;
        }
        q->chunk = count;
    } else if (c->close_after) {
        if (q->close_sent || !tls13_server_close(&q->tls, q->tx, &n)) {
            c->stop = true;
            return;
        }
        q->close_sent = true;
    }
    q->size = (u32)n;
}

static void storage_failure(Server *s) {
    s->storage_failed = true;
    s->staged = s->wrote = 0;
    s->flushing = s->seal = false;
}

static void flush(Server *s) {
    u64 now = time_ns();
    if (!s->staged || s->file_pending) return;
    if (!s->flushing) {
        if (!s->seal && now < s->batch_deadline) return;
        for (u32 i = s->committed; i < s->doc.count; i++)
            s->metrics.queue_ns += now - s->records[i].staged_at;
        s->flushing = true;
    }
#ifdef RT_DEBUG
    if (s->test_fault == 1 || (s->test_fault == 2 && s->wrote == s->staged)) {
        warn(s->test_fault == 1 ? "docs: simulated disk full" : "docs: simulated sync failure");
        storage_failure(s);
        return;
    }
    if (s->test_fault == 3 && s->wrote) process_exit(86);
#endif
    IoOp op = {.kind = IO_SYNC, .handle = s->log};
    if (s->wrote < s->staged) {
        u32 offset = s->end + s->wrote;
        u32 len = s->staged - s->wrote;
#ifdef RT_DEBUG
        if (s->test_fault == 3 && len > LOG_HEADER + 1) len = LOG_HEADER + 1;
#endif
        op = (IoOp){.kind = IO_WRITE, .handle = s->log, .buf = s->journal + offset,
                    .offset = offset, .len = len};
    }
    s->file_at = time_ns();
    start(s, &s->file, op);
    s->file_pending = true;
}

static u64 pump(Server *s) {
    bool slot = false;
    u64 now = time_ns(), deadline = 0;
    for (u32 i = 0; i < CLIENTS; i++) {
        Client *c = &s->client[(i + s->turn) % CLIENTS];
        if (!c->live) { slot = true; continue; }
        u64 due = earlier(earlier(c->input_deadline, c->frame_deadline), c->send_deadline);
        if (!c->stop && due && now >= due) {
            if (c->http_requests && !c->upgraded && !c->size && !c->send_deadline) {
                c->close_after = true;
                c->input_deadline = 0;
            } else c->stop = true;
            s->metrics.timeouts++;
        }
        Secure *q = c->secure;
        if (!c->size && !c->stop) {
            if (c->close_after && !q) c->stop = true;
            else if (!c->close_after && (!c->reading || q)) {
                if (c->upgraded) frames(s, c, now);
                else http(s, c);
            }
            if (!c->size && !c->stop && !c->close_after) send_history(s, c);
        }
        if (q && !c->stop) {
            while (!c->reading && !c->stop && !c->close_after) {
                u32 wire = q->received, plain = c->received;
                tls_receive(s, c);
                if (wire == q->received && plain == c->received) break;
                if (!c->size && !c->stop && !c->close_after) {
                    if (c->upgraded) frames(s, c, now);
                    else http(s, c);
                }
            }
            if (!c->size && !c->stop && !c->close_after) send_history(s, c);
            if (!c->stop && !c->sending) tls_send(c);
        }
        if (c->stop) { stop_client(s, c); continue; }
        u32 send_size = q ? q->size : c->size;
        if (send_size && !c->sending) {
            u32 sent = q ? q->sent : c->sent;
            c->send_deadline = now + SOCKET_NS;
            IoOp op = {.kind = IO_SEND, .handle = c->fd, .len = send_size - sent};
            u32 prefix = send_size - (q ? 0 : c->tail_len);
            if (sent < prefix) {
                op.buf = (q ? q->tx : c->tx) + sent;
                op.send_tail = c->tail;
                op.send_tail_len = q ? 0 : c->tail_len;
            } else {
                op.buf = (void *)(c->tail + sent - prefix);
                op.send_loan = true;
            }
            start(s, &c->write, op);
            c->sending = true;
        }
        u32 received = q ? q->received : c->received;
        u32 capacity = q ? (u32)sizeof q->rx : BUFFER;
        if (!c->close_after && !c->size && received < capacity && !c->reading &&
            (!q || (!q->size && !q->plain_len))) {
            start(s, &c->read, (IoOp){.kind = IO_RECV, .handle = c->fd,
                      .buf = (q ? q->rx : c->rx) + received, .len = capacity - received});
            c->reading = true;
        }
        deadline = earlier(deadline, earlier(earlier(c->input_deadline, c->frame_deadline), c->send_deadline));
    }
    if (slot && !s->accepting) {
        start(s, &s->accept, (IoOp){.kind = IO_ACCEPT, .handle = s->listener});
        s->accepting = true;
    }
    s->turn = (s->turn + 1) % CLIENTS;
    bool was_failed = s->storage_failed;
    flush(s);
    if (!was_failed && s->storage_failed) return now;
    return earlier(deadline, s->staged && !s->flushing ? s->batch_deadline : 0);
}

static void file_done(Server *s) {
    IoOp *op = &s->file;
    u64 now = time_ns();
    if (op->kind == IO_WRITE) s->metrics.write_ns += now - s->file_at;
    else s->metrics.sync_ns += now - s->file_at;
    if (op->status || (op->kind == IO_WRITE && !op->result)) {
        if (op->os[1]) warn_os("docs: write or sync log; edits blocked", (u32)op->os[1]);
        else warn("docs: log write made no progress; edits blocked");
        storage_failure(s);
    } else if (op->kind == IO_WRITE) {
        s->wrote += (u32)op->result;
    } else {
        for (u32 i = s->committed; i < s->doc.count; i++) s->records[i].durable_at = now;
        s->metrics.edits += s->doc.count - s->committed;
        s->metrics.batches++;
        s->committed = s->doc.count;
        s->end += s->staged;
        s->staged = s->wrote = 0;
        s->flushing = s->seal = false;
    }
}

static void dispatch(Server *s, IoOp *op) {
    if (op == &s->file) {
        s->file_pending = false;
        file_done(s);
        return;
    }
    if (op == &s->cancel) {
        s->cancelling = false;
        if (op->status) die_os("docs: cancel socket operation", (u32)op->os[1]);
        return;
    }
    if (op == &s->accept) {
        s->accepting = false;
        if (op->status) die_os("docs: accept", (u32)op->os[1]);
        for (u32 i = 0; i < CLIENTS; i++) {
            Client *c = &s->client[i];
            if (!c->live) {
                c->fd = op->result;
                if (s->secure) c->secure = &s->secure[i];
                c->input_deadline = time_ns() + SOCKET_NS;
                c->live = true;
                return;
            }
        }
        die("docs: no slot for accepted client");
    }
    for (u32 i = 0; i < CLIENTS; i++) {
        Client *c = &s->client[i];
        if (op == &c->close) {
            if (op->status) warn_os("docs: close socket", (u32)op->os[1]);
            if (c->secure) {
                crypto_secure_bzero(c->secure, sizeof *c->secure);
                crypto_secure_bzero(c, sizeof *c);
            } else memset(c, 0, sizeof *c);
            return;
        }
        if (op == &c->read || op == &c->write) {
            if (op == &c->read) c->reading = false;
            else c->sending = false;
            if (op->status || !op->result) c->stop = true;
            else if (op == &c->read) {
                if (c->secure) c->secure->received += (u32)op->result;
                else c->received += (u32)op->result;
            }
            else {
                if (c->secure) {
                    Secure *q = c->secure;
                    q->sent += (u32)op->result;
                    if (q->sent != q->size) {
                        c->send_deadline = time_ns() + SOCKET_NS;
                        return;
                    }
                    q->sent = q->size = 0;
                    c->sent += q->chunk;
                    q->chunk = 0;
                    if (!c->size) { c->send_deadline = 0; return; }
                } else c->sent += (u32)op->result;
                if (c->sent == c->size) {
                    if (c->durable_at) {
                        s->metrics.sends++;
                        s->metrics.broadcast_ns += time_ns() - c->durable_at;
                    }
                    c->sent = c->size = 0;
                    c->tail = 0;
                    c->tail_len = 0;
                    c->send_deadline = c->durable_at = 0;
                    if (!c->upgraded && !c->close_after) c->input_deadline = time_ns() + SOCKET_NS;
                } else c->send_deadline = time_ns() + SOCKET_NS;
            }
            return;
        }
    }
    die("docs: unexpected completion");
}

int tool_main(Ctx *c, int argc, char **argv) {
#ifdef GREENFIELD_DOCS_TLS
    static const char usage[] = "usage: docs [PORT] [--batch|--adaptive] [--tls]";
#else
    static const char usage[] = "usage: docs_server EXISTING_LOG [PORT] [--batch|--adaptive] [--tls CHAIN.der KEY.der]";
#endif
    if (argc < 2) die(usage);
    Arena *a = arena_create(32 * MiB, 32 * MiB);
    if (!a) die("docs: cannot reserve arena");
    Server *s = new(a, Server);
    s->ctx = c;
    usize port_arg = 0;
    bool port_set = false;
    const char *chain_path = 0, *key_path = 0;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (text_equal(arg, "--batch") || text_equal(arg, "--adaptive")) {
            if (s->batch_wait) die(usage);
            s->batch_wait = BATCH_NS;
            s->adaptive = text_equal(arg, "--adaptive");
        }
        else if (text_equal(arg, "--tls") && !chain_path) {
#ifdef GREENFIELD_DOCS_TLS
            chain_path = "docs.chain.der";
            key_path = "docs.key.der";
#else
#ifdef GREENFIELD_GUEST
            die("docs: rebuild with KERNEL_DOCS_TLS=1 to enable guest TLS");
#endif
            if (i + 2 >= argc) die(usage);
            chain_path = argv[++i];
            key_path = argv[++i];
#endif
        }
#ifdef RT_DEBUG
        else if (text_equal(arg, "--test-disk-full")) s->test_fault = 1;
        else if (text_equal(arg, "--test-sync-failure")) s->test_fault = 2;
        else if (text_equal(arg, "--test-crash-write")) s->test_fault = 3;
#endif
        else if (!port_set && arg[0] >= '0' && arg[0] <= '9') {
            port_arg = parse_size(arg, "docs: invalid port");
            if (port_arg > 65535) die("docs: invalid port");
            port_set = true;
        } else die(usage);
    }
    s->journal = new_array(a, u8, LOG_MAX);
    s->io = io_create(a, CLIENTS * 2 + 2);
    if (chain_path) {
#ifdef GREENFIELD_DOCS_TLS
        u8 random[32];
        if (crypto_random_bytes(random, sizeof random)) die("docs: TLS requires a working RDRAND source");
        crypto_secure_bzero(random, sizeof random);
        c->scratch[0] = arena_create(MiB, 0);
        if (!c->scratch[0]) die("docs: cannot reserve TLS scratch memory");
#endif
        s->creds = new(a, Tls13ServerCredentials);
        s->secure = new_array(a, Secure, CLIENTS);
        u8 *chain = new_array(a, u8, TLS13_CERT_MAX + 1);
        usize len = load_asset(s->io, chain_path, chain, TLS13_CERT_MAX + 1);
        Scratch scratch = scratch_begin(c, a);
        u8 *key = new_array(scratch.arena, u8, 4097);
        usize key_len = load_asset(s->io, key_path, key, 4097);
        bool ok = key_len < 4097 && tls13_credentials(s->creds, chain, len, key, key_len);
        crypto_secure_bzero(key, 4097);
        scratch_end(scratch);
        if (!ok) die("docs: invalid DER chain or RSA-2048 PKCS#1 private key");
    }
    s->log = handle(io_open_log(argv[1]), "open existing log");
#ifdef GREENFIELD_GUEST
    warn("Docs RAM journal: edits are lost when this server exits");
#endif
    replay(s);
    u16 port = (u16)port_arg;
    s->listener = handle(io_listen_loopback(&port), "listen on loopback");
    out_text(&s->host, "127.0.0.1:");
    out_u64(&s->host, port);
    out_text(&s->origin, s->creds ? "https://" : "http://");
    out_text(&s->origin, s->host.data);
    Out out = {0};
    out_text(&out, s->origin.data);
    out_char(&out, '\n');
    out_flush(&out, 1);

    for (;;) {
        u64 deadline = pump(s);
        IoOp *op;
        if (!io_wait_until(s->io, &op, 1, deadline)) continue;
        dispatch(s, op);
        if (op == s->target) s->target_done = true;
        if (s->target_done && !s->cancelling) s->target = 0;
    }
}
