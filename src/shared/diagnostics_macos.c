#include "diagnostics.h"
#include "darwin.h"

#define COUNTER_SHARDS 64u
typedef struct WorkerLog {
    _Alignas(CACHE_LINE) u32 writers;
    u64 thread;
    DiagRecord *records;
    u32 count, buckets;
    u64 dropped;
    DiagBucket stats[DIAG_BUCKETS];
} WorkerLog;
typedef struct CounterShard {
    _Alignas(CACHE_LINE) u32 writers;
    DiagCounter values[DC_COUNT];
} CounterShard;
static WorkerLog logs[WORKERS_MAX];
static CounterShard counters[COUNTER_SHARDS];
static u32 enabled, capacity = 8192;
static i64 output;

static _Noreturn void diagnostic_fail(const char *message) {
    store(&enabled, 0);
    die(message);
}
static _Noreturn void diagnostic_os_fail(const char *operation, u32 error) {
    store(&enabled, 0);
    die_os(operation, error);
}

static bool enter(u32 *writers) {
    if (!load(&enabled)) return false;
    fetch_add(writers, 1);
    if (load(&enabled)) return true;
    fetch_sub(writers, 1);
    return false;
}

void diagnostics_worker(u32 worker) {
    if (!load(&enabled)) return;
    if (worker >= WORKERS_MAX || load(&logs[worker].thread))
        diagnostic_fail("diagnostics: invalid or duplicate worker registration");
    WorkerLog *w = &logs[worker];
    if (capacity) {
        usize bytes;
        if (!round_size((usize)capacity * sizeof(DiagRecord), VM_GRANULE, &bytes))
            diagnostic_fail("diagnostics: buffer size overflow");
        i64 p = darwin_raw_call7(D_MMAP, 0, bytes, 3, 0x1002, (u64)-1, 0, 0);
        if (p <= 0) diagnostic_os_fail("diagnostic buffer mmap", p < 0 ? (u32)-p : 0);
        w->records = (DiagRecord *)(usize)p;
    }
    i64 tid = darwin_raw_call7(D_THREAD_ID, 0, 0, 0, 0, 0, 0, 0);
    if (tid <= 0) diagnostic_fail("diagnostics: cannot identify worker");
    store(&w->thread, (u64)tid);
}

void diagnostics_init(char **env) {
    const char *path = 0, *limit = 0;
    for (; *env; env++) {
        const char *keys[] = {"RT_DIAG_FILE=", "RT_DIAG_EVENTS="};
        for (u32 k = 0; k < 2; k++) {
            const char *key = keys[k], *p = *env;
            while (*key && *key == *p) { key++; p++; }
            if (!*key) { if (k) limit = p; else path = p; }
        }
    }
    if (!path) {
        if (limit) die("diagnostics: RT_DIAG_EVENTS requires RT_DIAG_FILE");
        return;
    }
    if (!*path) die("diagnostics: RT_DIAG_FILE must name a new file");
    if (limit) {
        usize n = parse_size(limit, "diagnostics: invalid RT_DIAG_EVENTS");
        if (n > 1048576) die("diagnostics: RT_DIAG_EVENTS exceeds 1048576 per worker");
        capacity = (u32)n;
    }
    output = darwin_raw_call7(D_OPEN, (usize)path, 0xa01, 0600, 0, 0, 0, 0);
    if (output < 0) die_os("diagnostic exclusive open", (u32)-output);
    DiagHeader header = {DIAG_MAGIC, DIAG_VERSION, sizeof(DiagRecord), time_ns(),
                         capacity, DC_COUNT};
    write_all((u32)output, &header, sizeof header);
    store(&enabled, 1);
    diagnostics_worker(0);
}

static DiagSpan begin(u32 kind, u32 code, u32 worker, const u64 args[7], u64 units) {
    DiagSpan span = {.worker = WORKERS_MAX};
    if (!load(&enabled)) return span;
    if (worker >= WORKERS_MAX || !load(&logs[worker].thread))
        diagnostic_fail("diagnostics: unregistered worker");
    WorkerLog *w = &logs[worker];
    if (!enter(&w->writers)) return span;
    u32 b = 0;
    u64 tag = kind == DIAG_SCOPE ? args[1] : 0;
    while (b < w->buckets &&
           (w->stats[b].kind != kind || w->stats[b].code != code || w->stats[b].tag != tag)) b++;
    if (b == w->buckets) {
        if (b == DIAG_BUCKETS) diagnostic_fail("diagnostics: per-worker summary table exhausted");
        w->stats[b].kind = kind;
        w->stats[b].code = code;
        w->stats[b].tag = tag;
        w->buckets++;
    }
    DiagBucket *s = &w->stats[b];
    s->calls++;
    s->units += units;
    span = (DiagSpan){.start = time_ns(), .worker = worker, .bucket = b,
                      .record = DIAG_NO_RECORD};
    if (capacity) {
        if (w->count < capacity) {
            span.record = w->count++;
            DiagRecord r = {.start_ns = span.start, .kind = kind, .code = code};
            for (u32 i = 0; i < 7; i++) r.args[i] = args[i];
            w->records[span.record] = r;
        } else w->dropped++;
    }
    fetch_sub(&w->writers, 1);
    return span;
}

DiagSpan diagnostics_begin(u32 code, u32 worker, usize units, u64 tag) {
    if (code >= DS_COUNT) diagnostic_fail("diagnostics: invalid scope");
    u64 args[7] = {units, tag};
    return begin(DIAG_SCOPE, code, worker, args, units);
}

void diagnostics_end(DiagSpan span, i64 result) {
    if (span.worker == WORKERS_MAX) return;
    u64 end = time_ns();
    WorkerLog *w = &logs[span.worker];
    if (!enter(&w->writers)) return;
    u64 ns = end - span.start;
    DiagBucket *s = &w->stats[span.bucket];
    s->completed++;
    s->errors += result < 0;
    s->total_ns += ns;
    if (ns > s->max_ns) s->max_ns = ns;
    if (span.record != DIAG_NO_RECORD) {
        DiagRecord *r = &w->records[span.record];
        r->elapsed_ns = ns;
        r->result = result;
        r->complete = 1;
    }
    fetch_sub(&w->writers, 1);
}

void diagnostics_count(u32 code, const void *owner, usize units) {
    if (code >= DC_COUNT) diagnostic_fail("diagnostics: invalid counter");
    usize key = (usize)owner >> 4;
    CounterShard *shard = &counters[(key ^ (key >> 13)) & (COUNTER_SHARDS - 1)];
    if (!enter(&shard->writers)) return;
    __atomic_fetch_add(&shard->values[code].calls, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&shard->values[code].units, units, __ATOMIC_RELAXED);
    fetch_sub(&shard->writers, 1);
}

i64 diagnostics_call7(u64 number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    if (!load(&enabled)) return darwin_raw_call7(number, a, b, c, d, e, f, g);
    i64 tid = darwin_raw_call7(D_THREAD_ID, 0, 0, 0, 0, 0, 0, 0);
    u32 worker = 0;
    while (worker < WORKERS_MAX && load(&logs[worker].thread) != (u64)tid) worker++;
    u64 args[7] = {a, b, c, d, e, f, g}, units = 0;
    if (number == D_READ || number == D_WRITE) units = c;
    if (number == D_MMAP || number == D_MPROTECT || number == D_MUNMAP) units = b;
    DiagSpan span = begin(DIAG_SYSCALL, (u32)number, worker, args, units);
    i64 result = darwin_raw_call7(number, a, b, c, d, e, f, g);
    diagnostics_end(span, result);
    return result;
}

static void drain(u32 *writers, u64 deadline) {
    while (load(writers)) {
        if (time_ns() >= deadline) die("diagnostics: timed out freezing writers");
        cpu_relax();
    }
}

void diagnostics_finish(i32 status) {
    if (!load(&enabled)) return;
    store(&enabled, 0);
    u64 end = time_ns(), deadline = end + 1000000000ull;
    for (u32 i = 0; i < WORKERS_MAX; i++) drain(&logs[i].writers, deadline);
    DiagCounter sums[DC_COUNT] = {0};
    for (u32 i = 0; i < COUNTER_SHARDS; i++) {
        drain(&counters[i].writers, deadline);
        for (u32 j = 0; j < DC_COUNT; j++) {
            sums[j].calls += counters[i].values[j].calls;
            sums[j].units += counters[i].values[j].units;
        }
    }
    end = time_ns();
    write_all((u32)output, sums, sizeof sums);
    u64 workers = 0, dropped = 0;
    for (u32 i = 0; i < WORKERS_MAX; i++) {
        WorkerLog *w = &logs[i];
        u64 tid = load(&w->thread);
        if (!tid) continue;
        DiagBlock block = {DIAG_WORKER, i, tid, w->buckets, w->count, w->dropped};
        write_all((u32)output, &block, sizeof block);
        write_all((u32)output, w->stats, (usize)w->buckets * sizeof(DiagBucket));
        write_all((u32)output, w->records, (usize)w->count * sizeof(DiagRecord));
        workers++;
        dropped += w->dropped;
    }
    DiagFooter footer = {DIAG_FINISH, status, end, workers};
    write_all((u32)output, &footer, sizeof footer);
    i64 r = darwin_raw_call7(D_CLOSE, (u64)output, 0, 0, 0, 0, 0, 0);
    if (r < 0) die_os("diagnostic close", (u32)-r);
    if (dropped) warn("diagnostics: trace events dropped; summary counts remain complete");
}
