#include "service.h"
#include "io.h"
#include "threading.h"
#include "gnd_style.h"

#ifdef GREENFIELD_GUEST
#include "kernel_boot.h"
#include "io_greenfield.h"
#include "platform.h"
enum { CONNECTIONS = 6 };
#else
enum { CONNECTIONS = 64 };
#endif
enum { MAX_REQUEST = 4096, MAX_TARGET = 1024, HEAD_BYTES = 640,
       RESPONSE_MAX = 256 * 1024, KEEP_ALIVE = 256, TURN = 16,
       CACHE_SLOTS = 256, CACHE_BODY = 32 * KiB, CACHE_KEY = 256, CACHE_HISTORY = 1024 };
#define IDLE_NS 3000000000ull
#define IO_NS 5000000000ull
enum { FREE, RECV, READY, SEND, CLOSE, STOPPED };
typedef struct CacheEntry {
    u64 hash;
    u32 key_size, size, mime;
    char key[CACHE_KEY], body[CACHE_BODY];
} CacheEntry;
typedef struct Timing { u64 ready, build, search, records; } Timing;
typedef struct Client {
    IoOp op;
    Arena *request;
    Str target;
    Timing timing;
    u64 key_hash;
    u64 fd, deadline;
    u32 state, used, consumed, started, offset, total, status, request_status, mime;
    bool close, expired, measured, cacheable;
#ifdef GREENFIELD_GUEST
    Hits ap_hits;
    u32 ap_status, search_cpu;
    bool ap_done;
#endif
    char input[MAX_REQUEST], output[HEAD_BYTES + RESPONSE_MAX];
} Client;
typedef struct Server {
    Index index;
    Io *io;
    Ctx *ctx;
    u64 listener, completed, rejected, timed_out;
    Client *clients, *cancel_owner;
    CacheEntry *cache;
    u64 history[CACHE_HISTORY], cache_hits, cache_admitted;
    u64 sample_sequence, samples;
    Timing elapsed;
    IoOp accept, cancel;
    bool accepting;
#ifdef GREENFIELD_GUEST
    TcpLoop *tcp;
    u32 loop_mask, loop_cpu;
    u32 ap_workers, ap_cpu_mask;
    u64 ap_searches, ap_parallel_batches, early_flushes;
#endif
} Server;
typedef struct Batch { const Server *server; Client *items[TURN]; u32 count; } Batch;

enum { JSON, HTML, CSS };

static bool white(char c) { return c == ' ' || c == '\t'; }
static Str trim(Str s) {
    while (s.n && white(s.p[0])) s = drop(s, 1);
    while (s.n && white(s.p[s.n - 1])) s.n--;
    return s;
}
static u8 lower(u8 c) { return c >= 'A' && c <= 'Z' ? (u8)(c + 'a' - 'A') : c; }
static bool fold_equal(Str a, Str b) {
    if (a.n != b.n) return false;
    for (usize i = 0; i < a.n; i++) if (lower((u8)a.p[i]) != (u8)b.p[i]) return false;
    return true;
}
static bool header_char(u8 c) {
    return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9') || c == '-';
}
static usize until(Str text, char ch) {
    usize n = 0;
    while (n < text.n && text.p[n] != ch) n++;
    return n;
}

static bool contains_close(Str value) {
    while (value.n) {
        usize end = until(value, ',');
        if (fold_equal(trim((Str){value.p, end}), STR("close"))) return true;
        if (end == value.n) break;
        value = drop(value, end + 1);
    }
    return false;
}

static u32 parse_request(Client *c, Str *target) {
    Str input = {c->input, c->consumed};
    usize line = until(input, '\n');
    if (!line || line == input.n || input.p[line - 1] != '\r') return 400;
    Str first = {input.p, line - 1};
    usize method = until(first, ' ');
    if (method == first.n) return 400;
    if (!equal((Str){first.p, method}, STR("GET"))) return 405;
    first = drop(first, method + 1);
    usize length = until(first, ' ');
    if (!length || length > MAX_TARGET || length == first.n) return 400;
    Str version = drop(first, length + 1);
    if (!equal(version, STR("HTTP/1.1")) && !equal(version, STR("HTTP/1.0"))) return 400;
    if (equal(version, STR("HTTP/1.0"))) c->close = true;
    *target = (Str){first.p, length};
    if (target->p[0] != '/' || begins(*target, STR("//"))) return 400;
    for (usize i = 0; i < target->n; i++)
        if ((u8)target->p[i] <= 32 || target->p[i] == '\\' || target->p[i] == '#') return 400;
    input = drop(input, line + 1);
    bool host = false, content = false;
    for (;;) {
        line = until(input, '\n');
        if (!line || line == input.n || input.p[line - 1] != '\r') return 400;
        if (line == 1) break;
        Str raw = {input.p, line - 1};
        usize colon = until(raw, ':');
        if (!colon || colon == raw.n) return 400;
        Str field = {raw.p, colon}, value = trim(drop(raw, colon + 1));
        for (usize i = 0; i < field.n; i++) if (!header_char((u8)field.p[i])) return 400;
        for (usize i = 0; i < value.n; i++) if ((u8)value.p[i] < 32 && !white(value.p[i])) return 400;
        if (fold_equal(field, STR("host"))) {
            if (host || !value.n) return 400;
            host = true;
        } else if (fold_equal(field, STR("connection"))) c->close |= contains_close(value);
        else if (fold_equal(field, STR("transfer-encoding")) || fold_equal(field, STR("expect"))) return 400;
        else if (fold_equal(field, STR("content-length"))) {
            if (content || !equal(value, STR("0"))) return 400;
            content = true;
        }
        input = drop(input, line + 1);
    }
    return host || !equal(version, STR("HTTP/1.1")) ? 200 : 400;
}

static int hex(u8 c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = lower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool decode(Str from, char *out, usize cap, Str *value) {
    usize n = 0;
    for (usize i = 0; i < from.n; i++) {
        u8 ch = (u8)from.p[i];
        if (ch == '+') ch = ' ';
        else if (ch == '%') {
            if (from.n - i < 3) return false;
            int a = hex((u8)from.p[i + 1]), b = hex((u8)from.p[i + 2]);
            if (a < 0 || b < 0) return false;
            ch = (u8)(a * 16 + b);
            i += 2;
        }
        if (n == cap || !ch) return false;
        out[n++] = (char)ch;
    }
    *value = (Str){out, n};
    return true;
}

static bool decimal(Str text, u64 *out) {
    if (!text.n || text.n > 15 || (text.n > 1 && text.p[0] == '0')) return false;
    u64 n = 0;
    for (usize i = 0; i < text.n; i++) {
        if (text.p[i] < '0' || text.p[i] > '9') return false;
        n = n * 10 + (u32)(text.p[i] - '0');
    }
    *out = n;
    return true;
}

static bool word(void *ctx, Str s, u32 chars) {
    Words *out = ctx;
    if (out->count == MAX_TERMS || s.n > MAX_TERM_BYTES) return false;
    u32 i = out->count++;
    memcpy(out->text[i], s.p, s.n);
    out->length[i] = (u32)s.n;
    out->last_chars = chars;
    return true;
}

static bool parse_query(Str params, Query *q, char text[MAX_TERM_BYTES]) {
    u32 seen = 0;
    *q = (Query){.limit = 20};
    while (params.n) {
        usize end = until(params, '&');
        if (end) {
            Str param = {params.p, end};
            usize at = until(param, '=');
            char key_buffer[8], small[16];
            Str key, val;
            if (at == param.n || !decode((Str){param.p, at}, key_buffer, sizeof key_buffer, &key)) return false;
            Str rest = drop(param, at + 1);
            u32 bit;
            if (equal(key, STR("q"))) {
                bit = 1;
                if (!decode(rest, text, MAX_TERM_BYTES, &q->text)) return false;
                q->text = trim(q->text);
            } else {
                u64 n;
                if (!decode(rest, small, sizeof small, &val) || !decimal(val, &n)) return false;
                if (equal(key, STR("limit")) && n && n <= MAX_HITS) { bit = 2; q->limit = (u32)n; }
                else if (equal(key, STR("after"))) { bit = 4; q->after = n; }
                else if (equal(key, STR("prefix")) && n <= 1) { bit = 8; q->prefix = n != 0; }
                else return false;
            }
            if (seen & bit) return false;
            seen |= bit;
        }
        if (end == params.n) break;
        params = drop(params, end + 1);
    }
    return (seen & 1u) && gnd_words(q->text, word, &q->words) && q->words.count &&
        (!q->prefix || q->words.last_chars >= 3);
}

static void error_body(Writer *w, bool html, const Index *idx, Str message) {
    if (html) {
        page_begin(w, idx, (Str){0});
        Query zero = {0};
        page_form(w, &zero);
        append(w, STR("<p class=\"card\" role=\"status\">"));
        html_text(w, message);
        append(w, STR("</p>"));
        page_end(w);
    } else {
        append(w, STR("{\"error\":"));
        json_string(w, message);
        append(w, STR("}"));
    }
}

static Str failure_text(u32 status) {
    switch (status) {
    case 400: return STR("invalid request or search parameters");
    case 404: return STR("not found");
    case 405: return STR("method not allowed");
    case 422: return STR("search work limit reached; use more specific terms");
    case 503: return STR("response exceeds the available request budget");
    default: return STR("snapshot query failed");
    }
}

static u32 result_status(u32 status) {
    if (status == GND_OK) return 200;
    if (status == GND_TOO_LARGE) return 503;
    if (status == GND_IO) return 503;
    if (status == GND_BROAD) return 422;
    return 500;
}

static u32 record_at(const Index *idx, Client *c, u32 row, bool detail, Record *out, Arena *a) {
    u64 started = c->timing.ready ? time_ns() : 0;
    u32 result = index_record_at(idx, row, detail, out, a);
    if (started) c->timing.records += time_ns() - started;
    return result_status(result);
}

static u32 response(const Server *s, Client *c, Writer *out, Arena *a, u32 *mime) {
    Str target = c->target;
    u32 status;
    usize split = until(target, '?');
    bool params = split != target.n;
    Str route = {target.p, split}, args = params ? drop(target, split + 1) : (Str){0};
    const Index *idx = &s->index;
    if (equal(route, STR("/health"))) {
        append(out, STR("{\"records\":")); number(out, idx->count);
        append(out, STR(",\"partial\":")); number(out, idx->partial);
        append(out, STR(",\"indexBytes\":")); number(out, idx->index_bytes);
        append(out, STR(",\"snapshotBytes\":")); number(out, idx->detail_bytes + idx->index_bytes);
        append(out, STR(",\"snapshotVersion\":")); number(out, idx->summaries ? 2 : 1);
        append(out, STR(",\"workers\":"));
#ifdef GREENFIELD_GUEST
        number(out, 1);
        append(out, STR(",\"apWorkers\":")); number(out, s->ap_workers);
        if (s->loop_mask) {
            append(out, STR(",\"loopCpu\":")); number(out, s->loop_cpu);
            append(out, STR(",\"loopCount\":")); number(out, (u32)__builtin_popcount(s->loop_mask));
        }
        append(out, STR(",\"apCpuMask\":")); number(out, s->ap_cpu_mask);
        append(out, STR(",\"apSearches\":")); number(out, s->ap_searches);
        append(out, STR(",\"apFailures\":0,\"apFallbacks\":0"));
        append(out, STR(",\"apParallelBatches\":")); number(out, s->ap_parallel_batches);
        append(out, STR(",\"earlyFlushes\":")); number(out, s->early_flushes);
        TcpMetrics tcp = tcp_loop_metrics(s->tcp);
        append(out, STR(",\"tcpPayloadFull\":")); number(out, tcp.payload_full);
        append(out, STR(",\"tcpBacklogFull\":")); number(out, tcp.backlog_full);
        append(out, STR(",\"tcpReclaimedCloses\":")); number(out, tcp.reclaimed_closes);
        append(out, STR(",\"tcpCloseReserveBytes\":")); number(out, tcp.close_reserve_bytes);
        append(out, STR(",\"tcpRetainedCloses\":")); number(out, tcp.retained_closes);
        append(out, STR(",\"tcpRetainedInUse\":")); number(out, tcp.retained_in_use);
        append(out, STR(",\"tcpAwaitingData\":")); number(out, tcp.awaiting_data);
        append(out, STR(",\"tcpReclaimedIdle\":")); number(out, tcp.reclaimed_idle);
        append(out, STR(",\"tcpHandshakeTimeouts\":")); number(out, tcp.handshake_timeouts);
        append(out, STR(",\"tcpIdleTimeouts\":")); number(out, tcp.idle_timeouts);
        append(out, STR(",\"tcpConnectionSlots\":")); number(out, tcp.connection_slots);
        append(out, STR(",\"tcpConnectionCapacity\":")); number(out, tcp.connection_capacity);
        append(out, STR(",\"tcpConnectionPeak\":")); number(out, tcp.connection_peak);
        append(out, STR(",\"tcpConnectionFull\":")); number(out, tcp.connection_full);
        append(out, STR(",\"tcpBuffersUsed\":")); number(out, tcp.buffers_used);
        append(out, STR(",\"tcpBufferCapacity\":")); number(out, tcp.buffer_capacity);
        append(out, STR(",\"tcpBufferPeak\":")); number(out, tcp.pool_peak);
        append(out, STR(",\"blockReads\":")); number(out, index_block_reads(idx));
        append(out, STR(",\"blockCacheHits\":")); number(out, index_cache_hits(idx));
        append(out, STR(",\"residentSnapshotBytes\":"));
        number(out, idx->index_bytes + (idx->file ? idx->detail_bytes : 0));
        append(out, STR(",\"indexLoadUs\":")); number(out, idx->index_load_ns / 1000);
#else
        number(out, executor_width());
#endif
        append(out, STR(",\"queued\":0,\"completed\":")); number(out, s->completed);
        append(out, STR(",\"rejected\":")); number(out, s->rejected);
        append(out, STR(",\"timedOut\":")); number(out, s->timed_out);
        append(out, STR(",\"cacheHits\":")); number(out, s->cache_hits);
        append(out, STR(",\"cacheAdmitted\":")); number(out, s->cache_admitted);
        append(out, STR(",\"timingSamples\":")); number(out, s->samples);
        if (s->samples) {
            append(out, STR(",\"searchMeanNs\":")); number(out, s->elapsed.search / s->samples);
            append(out, STR(",\"recordMeanNs\":")); number(out, s->elapsed.records / s->samples);
            append(out, STR(",\"buildOtherMeanNs\":"));
            number(out, (s->elapsed.build - s->elapsed.search - s->elapsed.records) / s->samples);
            append(out, STR(",\"readyToSendMeanNs\":")); number(out, s->elapsed.ready / s->samples);
        }
        append(out, STR(",\"workerErrors\":0}"));
        return 200;
    }
    if (equal(route, STR("/style.css")) && !params) {
        *mime = CSS;
        append(out, (Str){(const char *)gnd_style, sizeof gnd_style});
        return 200;
    }
    bool home = equal(route, STR("/")), api = equal(route, STR("/api/search"));
    if (home || api) {
        *mime = home ? HTML : JSON;
        Query query = {0};
        char text[MAX_TERM_BYTES];
        if (home && !args.n) { page_begin(out, idx, (Str){0}); page_form(out, &query); page_end(out); return 200; }
        if (!parse_query(args, &query, text)) return 400;
        c->measured = true;
        c->cacheable = !query.after;
        Hits hits;
#ifdef GREENFIELD_GUEST
        if (c->ap_done) {
            status = c->ap_status;
            if (status != 200) return status;
            hits = c->ap_hits;
        } else
#endif
        {
            u64 started = c->timing.ready ? time_ns() : 0;
            status = result_status(index_search(idx, &query, &hits));
            if (started) c->timing.search = time_ns() - started;
        }
        if (status != 200) return status;
        if (home) {
            page_begin(out, idx, (Str){0});
            page_form(out, &query);
            append(out, hits.count ? STR("<section class=\"card results\"><h2>Search results</h2><ol>") :
                STR("<p class=\"card\">No matches.</p>"));
        } else append(out, STR("{\"results\":["));
        for (u32 i = 0; i < hits.count; i++) {
            usize mark = arena_mark(a);
            Record record;
            status = record_at(idx, c, hits.rows[i], false, &record, a);
            if (status != 200) return status;
            if (home) page_hit(out, &record);
            else {
                if (i) append(out, STR(","));
                record_json(out, &record, false);
            }
            arena_rewind(a, mark);
        }
        if (home) {
            if (hits.count) {
                append(out, STR("</ol>"));
                if (hits.next) page_next(out, &query, hits.next);
                append(out, STR("</section>"));
            }
            page_end(out);
        } else {
            append(out, STR("],\"next\":"));
            if (hits.next) number(out, hits.next); else append(out, STR("null"));
            append(out, STR("}"));
        }
        return 200;
    }
    Str root = STR("/record/"), endpoint = STR("/api/record/");
    bool rendered = begins(route, root);
    if ((rendered || begins(route, endpoint)) && !params) {
        *mime = rendered ? HTML : JSON;
        u64 id;
        if (!id_read(drop(route, rendered ? root.n : endpoint.n), &id)) return 404;
        c->measured = true;
        c->cacheable = true;
        u32 row = id_lookup(idx, id);
        if (row >= idx->count) return 404;
        Record record;
        status = record_at(idx, c, row, true, &record, a);
        if (status != 200) return status;
        if (rendered) {
            page_begin(out, idx, record.label);
            page_record(out, &record);
            page_end(out);
        } else record_json(out, &record, true);
        return 200;
    }
    return 404;
}

static __attribute__((noinline)) u32 request_body(const Server *s, Client *c, Writer *out, Ctx *ctx, u32 *mime) {
    Arena *volatile arena = c->request;
    volatile ScratchMarks marks = scratch_marks(ctx);
    Recover recover;
    arena->recover = &recover;
    u32 status;
    if (recover_save(&recover) == 0) status = response(s, c, out, arena, mime);
    else {
        scratch_restore(ctx, marks);
        status = 503;
    }
    arena->recover = 0;
    arena_reset(arena);
    return status;
}

static void finish_response(const Server *s, Client *c, Writer out, u32 mime, u32 status) {
    if (++c->started == KEEP_ALIVE || !c->consumed) c->close = true;
    if (out.full) status = 503;
    if (status != 200) {
        out.len = 0;
        out.full = false;
        error_body(&out, mime == HTML, &s->index, failure_text(status));
    }
    char raw[HEAD_BYTES];
    Writer h = {raw, 0, sizeof raw, false};
    append(&h, STR("HTTP/1.1 "));
    switch (status) {
    case 200: append(&h, STR("200 OK")); break;
    case 400: append(&h, STR("400 Bad Request")); break;
    case 404: append(&h, STR("404 Not Found")); break;
    case 405: append(&h, STR("405 Method Not Allowed")); break;
    case 422: append(&h, STR("422 Unprocessable Content")); break;
    case 503: append(&h, STR("503 Service Unavailable")); break;
    default: append(&h, STR("500 Internal Server Error"));
    }
    append(&h, STR("\r\nContent-Type: "));
    append(&h, mime == HTML ? STR("text/html; charset=utf-8") : mime == CSS ?
        STR("text/css; charset=utf-8") : STR("application/json; charset=utf-8"));
    append(&h, c->close ? STR("\r\nConnection: close") : STR("\r\nConnection: keep-alive"));
    append(&h, STR("\r\nX-Content-Type-Options: nosniff\r\nContent-Security-Policy: "
        "default-src 'none'; style-src 'self'; form-action 'self'; base-uri 'none'; frame-ancestors 'none'"
        "\r\nCache-Control: "));
    append(&h, status == 200 && (mime == CSS || (mime == JSON && begins((Str){c->input, c->consumed},
        STR("GET /api/record/")))) ? STR("public, max-age=60") : STR("no-store"));
    if (status == 405) append(&h, STR("\r\nAllow: GET"));
    if (status == 503) append(&h, STR("\r\nRetry-After: 1"));
    append(&h, STR("\r\nContent-Length: ")); number(&h, out.len); append(&h, STR("\r\n\r\n"));
    if (h.full) die("gnd: response header overflow");
    c->status = status;
    c->mime = mime;
    c->offset = HEAD_BYTES - (u32)h.len;
    c->total = HEAD_BYTES + (u32)out.len;
    memcpy(c->output + c->offset, raw, h.len);
}

static void build(const Server *s, Client *c, Ctx *ctx) {
    u64 start = c->timing.ready ? time_ns() : 0;
    Writer out = {c->output + HEAD_BYTES, 0, RESPONSE_MAX, false};
    u32 mime = JSON, status = c->request_status;
    if (status == 200) status = request_body(s, c, &out, ctx, &mime);
    finish_response(s, c, out, mime, status);
    if (start) c->timing.build = time_ns() - start;
}

static bool prepare_request(Server *s, Client *c) {
    c->cacheable = false;
    c->key_hash = 0;
    c->timing = (Timing){0};
    if ((++s->sample_sequence & 63) == 0) c->timing.ready = time_ns();
    c->request_status = c->consumed ? parse_request(c, &c->target) : 400;
    if (c->request_status != 200) { c->close = true; return false; }
    Str key = c->target;
    if (!s->cache || key.n > CACHE_KEY || (!begins(key, STR("/api/search?")) &&
        !begins(key, STR("/?")) && !begins(key, STR("/record/")) &&
        !begins(key, STR("/api/record/")))) return false;
    u64 hash = 14695981039346656037ull;
    for (usize i = 0; i < key.n; i++) hash = (hash ^ (u8)key.p[i]) * 1099511628211ull;
    hash ^= hash >> 32;
    c->key_hash = hash ? hash : 1;
    const CacheEntry *entry = &s->cache[c->key_hash % CACHE_SLOTS];
    if (entry->hash != c->key_hash || !equal(key, (Str){entry->key, entry->key_size})) return false;
    Writer out = {c->output + HEAD_BYTES, 0, RESPONSE_MAX, false};
    append(&out, (Str){entry->body, entry->size});
    c->measured = true;
    c->timing.ready = 0;
    finish_response(s, c, out, entry->mime, 200);
    s->cache_hits++;
    return true;
}

static void admit_response(Server *s, const Client *c) {
    u32 size = c->total - HEAD_BYTES;
    if (!c->key_hash || !c->cacheable || c->status != 200 || size > CACHE_BODY) return;
    u64 *seen = &s->history[(c->key_hash >> 16) % CACHE_HISTORY];
    if (*seen != c->key_hash) { *seen = c->key_hash; return; }
    CacheEntry *entry = &s->cache[c->key_hash % CACHE_SLOTS];
    entry->hash = c->key_hash;
    entry->key_size = (u32)c->target.n;
    entry->size = size;
    entry->mime = c->mime;
    memcpy(entry->key, c->target.p, c->target.n);
    memcpy(entry->body, c->output + HEAD_BYTES, size);
    s->cache_admitted++;
}

#ifndef GREENFIELD_GUEST
static bool work(void *arg, usize begin, usize end, Ctx *ctx) {
    Batch *batch = arg;
    for (usize i = begin; i < end; i++) build(batch->server, batch->items[i], ctx);
    return true;
}
#ifdef GND_CONFORMANCE
typedef struct BatchCheck {
    Batch batch;
    u32 owners[TURN], helper;
    u64 deadline;
} BatchCheck;

static bool check_work(void *arg, usize begin, usize end, Ctx *ctx) {
    BatchCheck *check = arg;
    if (ctx->worker) store(&check->helper, 1);
    else if (!begin && executor_width() > 1) {
        while (!load(&check->helper) && time_ns() < check->deadline) cpu_relax();
    }
    for (usize i = begin; i < end; i++) {
        u32 empty = 0;
        if (!cas(&check->owners[i], &empty, ctx->worker + 1)) die("gnd conformance: duplicate batch owner");
    }
    return work(&check->batch, begin, end, ctx);
}

static void check_batch(const Server *s) {
    Arena *a = arena_create(2 * MiB, 0);
    if (!a) die("gnd conformance: cannot allocate batch");
    Client *clients = new_array(a, Client, 4);
    BatchCheck check = {.batch = {.server = s, .count = 4}, .deadline = time_ns() + 2000000000ull};
    for (u32 i = 0; i < check.batch.count; i++) {
        Client *c = &clients[i];
        c->request = s->clients[i].request;
        c->target = STR("/api/search?q=Munchen&limit=1");
        c->request_status = 200;
        for (u32 j = 0; j < i; j++)
            if (clients[j].request == c->request) die("gnd conformance: shared request arena");
        check.batch.items[i] = c;
    }
    if (!par_for(s->ctx, check.batch.count, 1, check_work, &check) ||
        check.helper != (executor_requested_width() > 1))
        die("gnd conformance: expected helper did not run the request batch");
    for (u32 i = 0; i < check.batch.count; i++) {
        const Client *c = &clients[i];
        if (!check.owners[i] || c->status != 200 || c->total <= HEAD_BYTES ||
            c->total != clients[0].total || arena_mark(c->request) != ARENA_HEADER ||
            c->request->recover || memcmp(c->output + HEAD_BYTES, clients[0].output + HEAD_BYTES, c->total - HEAD_BYTES))
            die("gnd conformance: invalid response or arena at batch return");
    }
    arena_destroy(a);
}
#endif
#else
static void search(const Server *s, Client *c) {
    if (c->request_status != 200) return;
    Str target = c->target;
    usize split = until(target, '?');
    Str route = {target.p, split};
    if (split == target.n || (!equal(route, STR("/api/search")) && !equal(route, STR("/")))) return;
    Query query;
    char text[MAX_TERM_BYTES];
    if (!parse_query(drop(target, split + 1), &query, text)) return;
    u64 started = c->timing.ready ? time_ns() : 0;
    c->ap_status = result_status(index_search(&s->index, &query, &c->ap_hits));
    if (started) c->timing.search = time_ns() - started;
    c->search_cpu = (u32)boot_call(BOOT_CPU_ID, 0, 0);
    c->ap_done = true;
}

static bool search_batch(void *arg, usize begin, usize end, Ctx *ctx) {
    (void)ctx;
    Batch *batch = arg;
    for (usize i = begin; i < end; i++) search(batch->server, batch->items[i]);
    return true;
}

typedef struct SearchBenchmark {
    const Index *index;
    Query queries[8];
    _Alignas(CACHE_LINE) u64 sums[BOOT_MAX_CPUS];
    u32 cpus;
} SearchBenchmark;

static bool search_benchmark_work(void *arg, usize begin, usize end, Ctx *ctx) {
    SearchBenchmark *bench = arg;
    u64 sum = 0;
    for (usize i = begin; i < end; i++) {
        Query q = bench->queries[i % 8];
        q.after = i * 7013 % bench->index->count;
        Hits hits;
        u32 status = index_search(bench->index, &q, &hits);
        if (status != GND_OK && status != GND_BROAD) return false;
        sum += status + 1 + hits.next;
        for (u32 j = 0; j < hits.count; j++) sum += hits.rows[j];
    }
    fetch_add(&bench->sums[ctx->worker], sum);
    __atomic_fetch_or(&bench->cpus, 1u << boot_call(BOOT_CPU_ID, 0, 0), __ATOMIC_RELAXED);
    return true;
}

static void search_benchmark(Server *s) {
    static const char *const terms[] = {
        "q=universit&prefix=1&limit=50", "q=histor&prefix=1&limit=50",
        "q=biblioth&prefix=1&limit=50", "q=german&prefix=1&limit=50",
        "q=berlin+geschicht&prefix=1&limit=50", "q=deutsch+histor&prefix=1&limit=50",
        "q=kunst+universit&prefix=1&limit=50", "q=frankfurt+biblioth&prefix=1&limit=50",
    };
    SearchBenchmark bench = {.index = &s->index};
    char text[8][MAX_TERM_BYTES];
    for (u32 i = 0; i < 8; i++) {
        usize length = 0;
        while (terms[i][length]) length++;
        if (!parse_query((Str){terms[i], length}, &bench.queries[i], text[i]))
            die("gnd: invalid benchmark query");
    }
    u64 start = time_ns();
    bool ok = s->ap_workers ? par_for(s->ctx, 8192, 8, search_benchmark_work, &bench) :
                               search_benchmark_work(&bench, 0, 8192, s->ctx);
    u64 elapsed = time_ns() - start;
    if (!ok) die("gnd: search benchmark failed");
    u64 sum = 0;
    for (u32 i = 0; i < BOOT_MAX_CPUS; i++) sum += bench.sums[i];
    Out out = {0};
    out_text(&out, "gnd-search-bench: ns="); out_u64(&out, elapsed);
    out_text(&out, " checksum="); out_u64(&out, sum);
    out_text(&out, " cpu_mask="); out_u64(&out, bench.cpus);
    out_char(&out, '\n'); out_flush(&out, 1);
}

#endif

static void submit(Server *s, IoOp *op, IoOp next) {
    *op = next;
    if (!io_submit(s->io, op)) die("gnd: reserved I/O capacity exhausted");
}

static void receive(Server *s, Client *c) {
    for (u32 i = 3; i < c->used; i++) {
        if (c->input[i] == '\n' && !memcmp(c->input + i - 3, "\r\n\r\n", 4)) {
            c->consumed = i + 1;
            c->state = READY;
            return;
        }
    }
    if (c->used == MAX_REQUEST) {
        c->consumed = 0;
        c->state = READY;
        return;
    }
    c->state = RECV;
    submit(s, &c->op, (IoOp){.kind = IO_RECV, .handle = c->fd, .buf = c->input + c->used,
        .len = MAX_REQUEST - c->used, .user = c});
}

static void send_more(Server *s, Client *c) {
    c->state = SEND;
    submit(s, &c->op, (IoOp){.kind = IO_SEND, .handle = c->fd, .buf = c->output + c->offset,
        .len = c->total - c->offset, .user = c});
}

static void deliver(Server *s, Client *c) {
    if (c->status == 500) warn("gnd: invalid or inconsistent snapshot entry");
    else if (c->status == 422 || c->status == 503) s->rejected++;
    else if (c->measured) s->completed++;
    admit_response(s, c);
    u64 now = time_ns();
    if (c->timing.ready && c->measured) {
        s->samples++;
        s->elapsed.ready += now - c->timing.ready;
        s->elapsed.build += c->timing.build;
        s->elapsed.search += c->timing.search;
        s->elapsed.records += c->timing.records;
    }
    c->deadline = now + IO_NS;
    send_more(s, c);
}

#ifdef GREENFIELD_GUEST
static void flush_responses(Server *s) {
    tcp_loop_pump(s->tcp);
    s->early_flushes++;
}

static void guest_work(Server *s, Batch *batch, bool sending) {
    const u64 slice = 50000;
    if (sending) flush_responses(s);
    u64 search_start[TURN] = {0};
    for (u32 i = 0; i < batch->count; i++) batch->items[i]->ap_done = false;
    if (s->ap_workers && batch->count > 1) {
        if (!par_for(s->ctx, batch->count, 1, search_batch, batch)) die("gnd: search batch failed");
        u32 searches = 0, workers = 0;
        for (u32 i = 0; i < batch->count; i++) {
            const Client *c = batch->items[i];
            if (!c->ap_done) continue;
            search_start[i] = c->timing.search;
            searches++;
            workers |= 1u << c->search_cpu;
        }
        s->ap_searches += searches;
        s->ap_cpu_mask |= workers & ~1u;
        if (workers & (workers - 1)) s->ap_parallel_batches++;
    }
    u64 next_flush = batch->count > 1 ? time_ns() + slice : 0;
    sending = false;
    for (u32 i = 0; i < batch->count; i++) {
        Client *c = batch->items[i];
        build(s, c, s->ctx);
        c->timing.build += search_start[i];
        deliver(s, c);
        sending = true;
        if (i + 1 < batch->count && time_ns() >= next_flush) {
            flush_responses(s);
            next_flush = time_ns() + slice;
            sending = false;
        }
    }
}
#endif

static void completed(Server *s, IoOp *op) {
    if (op == &s->cancel) {
        if (op->status) die_os("gnd: cancel", (u32)op->os[1]);
        s->cancel_owner = 0;
        return;
    }
    if (op == &s->accept) {
        s->accepting = false;
        if (op->status) die_os("gnd: accept", (u32)op->os[1]);
        for (u32 i = 0; i < CONNECTIONS; i++) if (s->clients[i].state == FREE) {
            Client *c = &s->clients[i];
            c->fd = op->result;
            c->deadline = time_ns() + IO_NS;
            receive(s, c);
            return;
        }
        die("gnd: no free slot for accepted socket");
    }
    Client *c = op->user;
    if (c->state == CLOSE) {
        if (op->status) warn_os("gnd: socket close", (u32)op->os[1]);
        c->state = FREE;
        c->started = c->used = c->consumed = 0;
        c->close = c->expired = c->measured = false;
    } else if (c->expired || op->status || !op->result) {
        c->state = STOPPED;
        if (op->status && op->status != IO_ERR_CLOSED && op->status != IO_ERR_CANCELLED)
            warn_os("gnd: socket I/O", (u32)op->os[1]);
    } else if (c->state == RECV) {
        if (!c->used) c->deadline = time_ns() + IO_NS;
        c->used += (u32)op->result;
        receive(s, c);
    } else if (c->state == SEND) {
        c->offset += (u32)op->result;
        if (c->offset < c->total) send_more(s, c);
        else if (c->close) c->state = STOPPED;
        else {
            c->used -= c->consumed;
            memmove(c->input, c->input + c->consumed, c->used);
            c->measured = false;
            c->deadline = time_ns() + (c->used ? IO_NS : IDLE_NS);
            receive(s, c);
        }
    } else die("gnd: unexpected socket completion");
}

static u64 pump(Server *s) {
    bool slot = false;
    u32 scheduled = 0;
    u64 now = time_ns(), deadline = 0;
    Batch batch = {.server = s};
    for (u32 i = 0; i < CONNECTIONS; i++) {
        Client *c = &s->clients[i];
        if (c->state == FREE) { slot = true; continue; }
        if (c->state == STOPPED && c != s->cancel_owner) {
            c->state = CLOSE;
            submit(s, &c->op, (IoOp){.kind = IO_CLOSE, .handle = c->fd, .user = c});
        } else if (c->state == READY) {
            if (scheduled == TURN) { deadline = now; continue; }
            scheduled++;
            if (prepare_request(s, c)) deliver(s, c);
            else batch.items[batch.count++] = c;
        } else if ((c->state == RECV || c->state == SEND) && !c->expired) {
            if (c->deadline <= now) {
                if (s->cancel_owner) continue;
                s->cancel_owner = c;
                c->expired = true;
                s->timed_out++;
                submit(s, &s->cancel, (IoOp){.kind = IO_CANCEL, .buf = &c->op});
            } else if (!deadline || c->deadline < deadline) deadline = c->deadline;
        }
    }
    if (slot && !s->accepting) {
        s->accepting = true;
        submit(s, &s->accept, (IoOp){.kind = IO_ACCEPT, .handle = s->listener});
    }
    if (batch.count) {
#ifdef GREENFIELD_GUEST
        guest_work(s, &batch, scheduled > batch.count);
#else
        if (!par_for(s->ctx, batch.count, 1, work, &batch)) die("gnd: query batch failed");
        for (u32 i = 0; i < batch.count; i++) deliver(s, batch.items[i]);
#endif
    }
    if (scheduled && (!deadline || now + IO_NS < deadline)) deadline = now + IO_NS;
    return deadline;
}

static Server *make_server(Arena *perm, Ctx *ctx, bool cache, u32 loop_mask) {
    Server *s = new(perm, Server);
    s->ctx = ctx;
    s->clients = new_array(perm, Client, CONNECTIONS);
    if (cache) s->cache = new_array(perm, CacheEntry, CACHE_SLOTS);
#ifdef GREENFIELD_GUEST
    Arena *request = arena_create(2 * MiB, 2 * MiB);
    if (!request) die("gnd: cannot reserve guest request arena");
    for (u32 i = 0; i < CONNECTIONS; i++) s->clients[i].request = request;
    s->loop_mask = loop_mask;
    s->tcp = loop_mask ? tcp_loop_create() : tcp_default_loop();
    if (!s->tcp) die("gnd: cannot allocate a TCP loop");
    s->io = io_create_with_tcp(perm, CONNECTIONS + 1, s->tcp);
#else
    (void)loop_mask;
    for (u32 i = 0; i < CONNECTIONS; i++) {
        s->clients[i].request = arena_create(MiB, 192 * KiB);
        if (!s->clients[i].request) die("gnd: cannot reserve request arena");
    }
    s->io = io_create(perm, CONNECTIONS + 1);
#endif
    return s;
}

static void announce(u16 port) {
    Out origin = {0};
    out_text(&origin, "http://127.0.0.1:"); out_u64(&origin, port);
    out_text(&origin, "/\n"); out_flush(&origin, 1);
}

static _Noreturn void serve(Server *s) {
    for (;;) {
        u64 deadline = pump(s);
        IoOp *done[TURN];
        u32 count = io_wait_until(s->io, done, TURN, deadline);
        for (u32 i = 0; i < count; i++) completed(s, done[i]);
    }
}

#ifdef GREENFIELD_GUEST
typedef struct ListenerGroup { u32 ready; u16 port; } ListenerGroup;
typedef struct WorkerLoop { Server *server; ListenerGroup *group; } WorkerLoop;

static _Noreturn void worker_loop(void *arg) {
    WorkerLoop *worker = arg;
    Server *s = worker->server;
    i64 cpu = boot_call(BOOT_CPU_ID, 0, 0);
    if (cpu < 0 || cpu >= BOOT_MAX_CPUS) die("gnd: invalid worker CPU");
    s->loop_cpu = (u32)cpu;
    u8 mac[6];
    if (boot_call(BOOT_NET_OPEN, (usize)mac, sizeof mac)) die("gnd: cannot open worker NIC");
    if (cpu == 1 && boot_call(BOOT_NET_QUEUE, 0, 0)) die("gnd: cannot pin receive queue");
    i64 listener = io_listen_shared(s->io, worker->group->port, s->loop_mask);
    if (listener < 0) die("gnd: cannot join worker listener");
    s->listener = (u64)listener;
    fetch_add(&worker->group->ready, 1);
    wake_one(&worker->group->ready);
    serve(s);
}

static _Noreturn void serve_workers(Arena *arena, const Index *index, u16 port, u32 count, bool cache) {
    ListenerGroup *group = new(arena, ListenerGroup);
    group->port = port;
    u32 mask = (1u << count) - 1;
    for (u32 i = 0; i < count; i++) {
        u32 cpu = (i + 1) % count;
        Server *s = make_server(arena, new(arena, Ctx), cache, mask);
        index_share(&s->index, index, arena);
        WorkerLoop *w = new(arena, WorkerLoop);
        *w = (WorkerLoop){s, group};
        BootThread thread = {.entry = (usize)worker_loop, .arg = (usize)w, .cpu = cpu};
        if (boot_call(BOOT_THREAD_START, (usize)&thread, sizeof thread)) die("gnd: cannot start worker loop");
    }
    u32 ready;
    while ((ready = load(&group->ready)) != count) wait32(&group->ready, ready);
    announce(port);
    for (;;) wait32(&group->ready, count);
}
#endif

int tool_main(Ctx *ctx, int argc, char **argv) {
    bool ram = false, cache = true;
#ifdef GREENFIELD_GUEST
    bool ap = false, bench_search = false;
    usize loops = 0;
    for (int i = 3; i < argc; i++) {
        usize len = 0;
        while (argv[i][len]) len++;
        if (!ram && text_equal(argv[i], "--ram")) ram = true;
        else if (!ap && text_equal(argv[i], "--ap")) ap = true;
        else if (!bench_search && text_equal(argv[i], "--bench-search")) bench_search = true;
        else if (cache && text_equal(argv[i], "--no-cache")) cache = false;
        else if (!loops && begins((Str){argv[i], len}, STR("--loops="))) {
            loops = parse_size(argv[i] + 8, "gnd: invalid loop count");
            if (!loops || loops > platform_width()) die("gnd: loop count exceeds online CPUs");
        } else die("usage: gnd PORT [--ram] [--ap|--loops=N] [--no-cache] [--bench-search]");
    }
    if (loops && (ap || bench_search)) die("gnd: --loops cannot be combined with --ap or --bench-search");
#else
    if (argc == 4 && text_equal(argv[3], "--no-cache")) cache = false;
    if (argc < 2 || (argc > 3 && cache)) die("usage: gnd-server SNAPSHOT.gnd [PORT [--no-cache]]");
#endif
    usize configured = argc >= 3 ? parse_size(argv[2], "gnd: invalid port") : 18084;
    if (configured > 65535) die("gnd: invalid port");
    Arena *perm = arena_create(64 * GiB, 32 * MiB);
    if (!perm) die("gnd: cannot allocate server arena");
#ifdef GREENFIELD_GUEST
    if (loops) {
        Index index;
        index_open(&index, argv[1], ram);
        serve_workers(perm, &index, configured ? (u16)configured : 18443, (u32)loops, cache);
    }
#endif
    Server *s = make_server(perm, ctx, cache, 0);
    index_open(&s->index, argv[1], ram);
#ifdef GREENFIELD_GUEST
    if (ap) {
        executor_start();
        if (executor_width() < 2) die("gnd: AP mode requires an available secondary CPU");
        s->ap_workers = executor_width() - 1;
    }
    if (bench_search) { search_benchmark(s); return 0; }
#else
    (void)executor_requested_width();
#ifdef GND_CONFORMANCE
    check_batch(s);
#endif
#endif
    u16 port = (u16)configured;
    i64 listener = io_listen_loopback(&port);
    if (listener < 0) die_os("gnd: listen on loopback", (u32)-listener);
    s->listener = (u64)listener;
    announce(port);
    serve(s);
}
