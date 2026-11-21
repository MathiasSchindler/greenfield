#include "diagnostics_format.h"
#include "darwin.h"

typedef struct Reader {
    i64 fd;
    usize pos, used;
    u8 data[8192];
} Reader;
typedef struct Row { DiagBucket stats; u64 thread; u32 worker; } Row;
static Row rows[WORKERS_MAX * DIAG_BUCKETS];
static usize row_count;
static DiagCounter counters[DC_COUNT];
static DiagHeader header;
static DiagFooter footer;
static u64 dropped;
static const char *scope_names[DS_COUNT] = {
    "par_for", "par_body", "board_retire", "par_stream", "stream_source", "stream_map", "stream_sink"
};
static const char *counter_names[DC_COUNT] = {
    "arena_alloc", "arena_reset", "pool_alloc", "pool_free", "heap_alloc", "heap_free",
    "allocation_failure", "parallel_claim", "claim_overshoot", "stream_cas_miss", "board_scan"
};

static void check(bool ok) {
    if (!ok) die("rtinspect: invalid, incompatible or incomplete diagnostic file");
}
static void read_exact(Reader *r, void *data, usize size) {
    u8 *p = data;
    while (size) {
        if (r->pos == r->used) {
            i64 n = darwin_call(D_READ, (u64)r->fd, (usize)r->data, sizeof r->data, 0, 0, 0);
            if (n == -4) continue;
            if (n < 0) die_os("rtinspect read", (u32)-n);
            check(n > 0);
            r->pos = 0;
            r->used = (usize)n;
        }
        usize n = min_size(size, r->used - r->pos);
        memcpy(p, r->data + r->pos, n);
        r->pos += n;
        p += n;
        size -= n;
    }
}
static void signed_number(Out *o, i64 n) {
    if (n < 0) out_char(o, '-');
    out_u64(o, n < 0 ? 0 - (u64)n : (u64)n);
}
static void field(Out *o, u64 n) { out_char(o, ','); out_u64(o, n); }
static const char *syscall_name(u32 number) {
    switch (number) {
    case D_READ: return "read"; case D_WRITE: return "write";
    case D_OPEN: return "open"; case D_CLOSE: return "close";
    case D_UNLINK: return "unlink"; case D_MMAP: return "mmap";
    case D_MPROTECT: return "mprotect"; case D_MUNMAP: return "munmap";
    case D_THREAD_CREATE: return "bsdthread_create";
    case D_THREAD_REGISTER: return "bsdthread_register";
    case D_THREAD_ID: return "thread_selfid";
    case D_ULOCK_WAIT: return "ulock_wait"; case D_ULOCK_WAKE: return "ulock_wake";
    case D_SELECT: return "select"; case D_GETENTROPY: return "getentropy";
    case D_SYSCTL: return "sysctl"; case D_SYSCTLBYNAME: return "sysctlbyname";
    default: return "syscall";
    }
}
static bool valid_code(u32 kind, u32 code) {
    return kind == DIAG_SCOPE ? code < DS_COUNT : kind == DIAG_SYSCALL && code < 1024;
}
static void trace_row(const DiagBlock *block, const DiagRecord *r) {
    if (r->kind != DIAG_SYSCALL) return;
    Out o = {0};
    out_text(&o, syscall_name(r->code));
    field(&o, r->code); field(&o, block->worker); field(&o, block->thread);
    field(&o, r->start_ns);
    out_char(&o, ',');
    if (r->complete) out_u64(&o, r->elapsed_ns); else out_text(&o, "NA");
    out_text(&o, r->complete ? ",complete," : ",pending,");
    if (r->complete) signed_number(&o, r->result); else out_text(&o, "NA");
    for (u32 i = 0; i < 7; i++) field(&o, r->args[i]);
    out_char(&o, '\n'); out_flush(&o, 1);
}

static void parse(Reader *r, bool emit) {
    DiagHeader h;
    read_exact(r, &h, sizeof h);
    check(h.magic == DIAG_MAGIC && h.version == DIAG_VERSION &&
          h.record_size == sizeof(DiagRecord) && h.counters == DC_COUNT && h.capacity <= 1048576);
    if (!emit) header = h;
    read_exact(r, counters, sizeof counters);
    bool seen[WORKERS_MAX] = {0};
    u64 tids[WORKERS_MAX] = {0}, workers = 0, latest = h.start_ns;
    for (;;) {
        u32 magic;
        read_exact(r, &magic, sizeof magic);
        if (magic == DIAG_FINISH) {
            DiagFooter f = {.magic = magic};
            read_exact(r, (u8 *)&f + sizeof magic, sizeof f - sizeof magic);
            check(f.workers == workers && seen[0] && f.end_ns >= latest);
            if (!emit) footer = f;
            check(r->pos == r->used);
            u8 extra;
            i64 n;
            do { n = darwin_call(D_READ, (u64)r->fd, (usize)&extra, 1, 0, 0, 0); } while (n == -4);
            if (n < 0) die_os("rtinspect EOF read", (u32)-n);
            check(!n);
            return;
        }
        check(magic == DIAG_WORKER);
        DiagBlock block = {.magic = magic};
        read_exact(r, (u8 *)&block + sizeof magic, sizeof block - sizeof magic);
        check(block.worker < WORKERS_MAX && !seen[block.worker] && block.thread &&
              block.buckets <= DIAG_BUCKETS && block.records <= h.capacity);
        for (u32 i = 0; i < WORKERS_MAX; i++) check(tids[i] != block.thread);
        seen[block.worker] = true; tids[block.worker] = block.thread; workers++;
        if (!emit) check(!__builtin_add_overflow(dropped, block.dropped, &dropped));
        DiagBucket buckets[DIAG_BUCKETS];
        u64 calls = 0;
        read_exact(r, buckets, (usize)block.buckets * sizeof *buckets);
        for (u32 i = 0; i < block.buckets; i++) {
            DiagBucket s = buckets[i];
            check(valid_code(s.kind, s.code) && s.calls && s.completed <= s.calls &&
                  s.errors <= s.completed && s.max_ns <= s.total_ns &&
                  (s.completed || (!s.total_ns && !s.max_ns)) &&
                  (s.kind == DIAG_SCOPE || !s.tag) &&
                  !__builtin_add_overflow(calls, s.calls, &calls));
            for (u32 j = 0; j < i; j++)
                check(buckets[j].kind != s.kind || buckets[j].code != s.code || buckets[j].tag != s.tag);
            if (!emit) rows[row_count++] = (Row){s, block.thread, block.worker};
        }
        check(h.capacity ? calls >= block.records && calls - block.records == block.dropped :
              !block.records && !block.dropped);
        for (u32 i = 0; i < block.records; i++) {
            DiagRecord record;
            read_exact(r, &record, sizeof record);
            check(valid_code(record.kind, record.code) && record.complete <= 1 &&
                  !record.reserved && record.start_ns >= h.start_ns &&
                  (!record.complete ? !record.elapsed_ns && !record.result :
                   record.elapsed_ns <= (u64)-1 - record.start_ns));
            u32 j = 0;
            while (j < block.buckets &&
                   (buckets[j].kind != record.kind || buckets[j].code != record.code ||
                    buckets[j].tag != (record.kind == DIAG_SCOPE ? record.args[1] : 0))) j++;
            check(j < block.buckets);
            if (record.complete) check(record.elapsed_ns <= buckets[j].max_ns);
            latest = max_size(latest, record.start_ns + record.elapsed_ns);
            if (emit) trace_row(&block, &record);
        }
    }
}

static void metadata(void) {
    Out o = {0};
    out_text(&o, "# cooperative runtime diagnostics; inclusive elapsed time, not CPU samples\n");
    out_text(&o, "# start_ns="); out_u64(&o, header.start_ns);
    out_text(&o, " end_ns="); out_u64(&o, footer.end_ns);
    out_text(&o, " status="); signed_number(&o, footer.status);
    out_text(&o, " registered_workers="); out_u64(&o, footer.workers);
    out_text(&o, " dropped_events="); out_u64(&o, dropped);
    out_text(&o, " event_capacity_per_worker="); out_u64(&o, header.capacity);
    out_char(&o, '\n'); out_flush(&o, 1);
    if (dropped) warn("rtinspect: trace is truncated by capacity; summary counts remain complete");
}
static void summary(bool profile) {
    Out o = {0};
    out_text(&o, "kind,worker,thread,name,code,calls,completed,pending,units,errors,inclusive_ns,max_ns,tag\n");
    out_flush(&o, 1);
    if (!profile)
        for (u32 i = 0; i < DC_COUNT; i++) {
            out_text(&o, "counter,all,NA,"); out_text(&o, counter_names[i]);
            field(&o, i); field(&o, counters[i].calls); field(&o, counters[i].calls);
            field(&o, 0); field(&o, counters[i].units);
            field(&o, 0); field(&o, 0); field(&o, 0); field(&o, 0);
            out_char(&o, '\n'); out_flush(&o, 1);
        }
    for (usize i = 1; i < row_count; i++) {
        Row x = rows[i];
        usize j = i;
        while (j && rows[j - 1].stats.total_ns < x.stats.total_ns) {
            rows[j] = rows[j - 1]; j--;
        }
        rows[j] = x;
    }
    for (usize i = 0; i < row_count; i++) {
        Row *r = &rows[i];
        DiagBucket *s = &r->stats;
        if (profile && s->kind != DIAG_SCOPE) continue;
        out_text(&o, s->kind == DIAG_SCOPE ? "scope" : "syscall");
        field(&o, r->worker); field(&o, r->thread); out_char(&o, ',');
        out_text(&o, s->kind == DIAG_SCOPE ? scope_names[s->code] : syscall_name(s->code));
        field(&o, s->code); field(&o, s->calls); field(&o, s->completed);
        field(&o, s->calls - s->completed); field(&o, s->units); field(&o, s->errors);
        field(&o, s->total_ns); field(&o, s->max_ns);
        field(&o, s->tag);
        out_char(&o, '\n'); out_flush(&o, 1);
    }
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    if (argc != 3 || (!text_equal(argv[1], "perf") && !text_equal(argv[1], "profile") &&
                      !text_equal(argv[1], "strace")))
        die("usage: rtinspect perf|profile|strace DIAGNOSTIC_FILE");
    Reader reader = {.fd = darwin_call(D_OPEN, (usize)argv[2], 0, 0, 0, 0, 0)};
    if (reader.fd < 0) die_os("rtinspect open", (u32)-reader.fd);
    parse(&reader, false);
    bool trace = text_equal(argv[1], "strace");
    if (trace && !header.capacity) die("rtinspect: event recording was disabled (RT_DIAG_EVENTS=0)");
    metadata();
    if (trace) {
        if (darwin_call(D_LSEEK, (u64)reader.fd, 0, 0, 0, 0, 0) < 0)
            die("rtinspect: cannot rewind diagnostic file");
        reader.pos = reader.used = 0;
        static const char columns[] =
            "syscall,number,worker,thread,start_ns,duration_ns,state,result,a0,a1,a2,a3,a4,a5,a6\n";
        write_all(1, columns, sizeof columns - 1);
        parse(&reader, true);
    } else summary(text_equal(argv[1], "profile"));
    i64 result = darwin_call(D_CLOSE, (u64)reader.fd, 0, 0, 0, 0, 0);
    if (result < 0) die_os("rtinspect close", (u32)-result);
    return 0;
}
