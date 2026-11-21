#include "bench.h"

typedef struct Measurement {
    const char *family, *name, *policy, *unit;
    usize records, bytes, batch, grain, window, work, working_set, operations;
    usize copied, peak, bound;
    u32 active;
    u64 ns, checksum;
} Measurement;

static void describe(const char *family) {
    static const char identity[] = "# scenarios schema=1 profile=" RT_PROFILE " compiler=" __VERSION__ "\n";
    static const char flags[] = "# build_flags=" RT_BENCH_FLAGS "\n";
    write_all(1, identity, sizeof identity - 1);
    write_all(1, flags, sizeof flags - 1);
    Out o = {0};
    out_text(&o, "# family=");
    out_text(&o, family);
    out_text(&o, " requested_workers=");
    out_u64(&o, executor_requested_width());
    out_text(&o, "\n");
    out_flush(&o, 1);
}

static void report(const Measurement *m, u32 repeat) {
    CHECK(m->operations && m->active && m->active <= executor_width());
    if (!m->ns) warn("scenario sample below clock resolution");
    Out o = {0};
    out_text(&o, m->family); out_char(&o, ','); out_text(&o, m->name);
    field(&o, repeat); field(&o, executor_width()); field(&o, m->active);
    field(&o, m->records); memory_field(&o, m->bytes); field(&o, m->batch);
    field(&o, m->grain); field(&o, m->window); field(&o, m->work);
    memory_field(&o, m->working_set); out_char(&o, ','); out_text(&o, m->policy);
    field(&o, m->operations); out_char(&o, ','); out_text(&o, m->unit);
    field(&o, m->ns); field(&o, m->copied); memory_field(&o, m->peak);
    memory_field(&o, m->bound); field(&o, m->checksum); out_char(&o, '\n');
    out_flush(&o, 1);
}

typedef struct Packet {
    const u64 *data;
    u64 *sums;
    usize first, count, owned;
} Packet;
typedef struct Pipeline {
    const u64 *input, *expected;
    WorkerCount *workers;
    usize records, bytes, batch, next, sunk, live, peak, copied, cleaned, attempts, stop;
    bool copy;
    u64 checksum;
} Pipeline;

static i32 packet_source(void *arg, Item *out, Arena *a) {
    Pipeline *p = arg;
    p->attempts++;
    if (p->next == p->records) return 0;
    Packet *v = new(a, Packet);
    out->data = v;
    v->first = p->next;
    v->count = min_size(p->batch, p->records - p->next);
    usize bytes = v->count * p->bytes;
    v->data = p->input + v->first * (p->bytes / sizeof(u64));
    if (p->copy) {
        u64 *data = arena_alloc(a, bytes, _Alignof(u64));
        memcpy(data, v->data, bytes);
        v->data = data;
        v->owned = bytes;
        p->copied += bytes;
        p->live += bytes;
        p->peak = max_size(p->peak, p->live);
    }
    v->sums = arena_alloc_array(a, v->count, sizeof(u64), _Alignof(u64));
    out->len = v->count;
    out->tag = v->first;
    p->next += v->count;
    return 1;
}

static i32 packet_map(void *arg, Item *item, Arena *a, Ctx *c) {
    (void)a;
    Pipeline *p = arg;
    Packet *v = item->data;
    usize words = p->bytes / sizeof(u64);
    for (usize i = 0; i < v->count; i++) {
        u64 sum = 0;
        for (usize j = 0; j < words; j++) sum += v->data[i * words + j];
        v->sums[i] = sum;
    }
    p->workers[c->worker].items += v->count;
    return 0;
}

static i32 packet_sink(void *arg, Item *item) {
    Pipeline *p = arg;
    Packet *v = item->data;
    CHECK(v->first == p->sunk && item->tag == v->first);
    for (usize i = 0; i < v->count; i++) {
        CHECK(v->sums[i] == p->expected[v->first + i]);
        p->checksum += v->sums[i];
    }
    p->sunk += v->count;
    return p->stop && p->sunk >= p->stop ? 1 : 0;
}

static void packet_cleanup(void *arg, Item *item) {
    Pipeline *p = arg;
    Packet *v = item->data;
    if (v) { CHECK(p->live >= v->owned); p->live -= v->owned; }
    p->cleaned++;
}

static Measurement pipeline_once(Ctx *c, Pipeline *p) {
    usize input_bytes = p->records * p->bytes;
    p->next = p->sunk = p->copied = p->cleaned = p->attempts = 0;
    p->checksum = 0;
    p->live = p->peak = input_bytes;
    memset(p->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
    Stream st = {.source = packet_source, .map = packet_map, .sink = packet_sink,
        .cleanup = packet_cleanup, .source_arg = p, .map_arg = p, .sink_arg = p,
        .cleanup_arg = p, .window = 16, .item_reserve = 4 * MiB, .item_limit = 2 * MiB};
    u64 start = time_ns();
    i32 status = par_stream(c, &st);
    u64 elapsed = time_ns() - start;
    CHECK(status == (p->stop ? 1 : 0));
    CHECK(p->sunk == (p->stop ? p->stop : p->records));
    CHECK(p->cleaned == p->attempts && p->live == input_bytes);
    CHECK(p->copied == (p->copy ? p->next * p->bytes : 0));
    u64 expected = 0;
    for (usize i = 0; i < p->sunk; i++) expected += p->expected[i];
    CHECK(p->checksum == expected);
    return (Measurement){.family = "pipeline", .name = p->copy ? "copy" : "borrow",
        .policy = "preloaded_input", .unit = "records", .records = p->records,
        .bytes = p->bytes, .batch = p->batch, .window = 16, .working_set = input_bytes,
        .operations = p->records, .copied = p->copied, .peak = p->peak,
        .bound = input_bytes + (p->copy ? min_size(p->records, 16 * p->batch) * p->bytes : 0),
        .active = active_workers(p->workers), .ns = elapsed, .checksum = p->checksum};
}

static void pipeline(Ctx *c, bool quick, WorkerCount *workers) {
    static const usize sizes[] = {64, 4096, 65536};
    for (usize si = 0; si < sizeof sizes / sizeof *sizes; si++) {
        usize bytes = sizes[si], records = quick ? 128 : 1024;
        if (bytes == 65536) records = quick ? 32 : 128;
        Arena *a = arena_create(32 * MiB, 0);
        CHECK(a);
        u64 *input = arena_alloc_array(a, records, bytes, _Alignof(u64));
        u64 *expected = new_array(a, u64, records);
        for (usize i = 0; i < records; i++)
            for (usize j = 0; j < bytes / sizeof(u64); j++) {
                u64 value = mix((u64)(i * (bytes / sizeof(u64)) + j));
                input[i * (bytes / sizeof(u64)) + j] = value;
                expected[i] += value;
            }
        for (usize batch = 1; batch <= 16; batch *= 16) {
            Pipeline p = {.input = input, .expected = expected, .workers = workers,
                .records = records, .bytes = bytes, .batch = batch};
            if (quick) {
                p.stop = records / 2;
                for (u32 v = 0; v < 2; v++) { p.copy = v != 0; (void)pipeline_once(c, &p); }
                p.stop = 0;
            }
            for (u32 r = 0; r <= (quick ? 2u : 5u); r++)
                for (u32 v = 0; v < 2; v++) {
                    p.copy = ((v + r) & 1) != 0;
                    Measurement m = pipeline_once(c, &p);
                    if (r) report(&m, r - 1);
                }
        }
        arena_destroy(a);
    }
}

enum { BALANCED, SKEWED, SOURCE_BOUND, SINK_BOUND, BURST };
typedef struct Schedule {
    WorkerCount *workers;
    usize records, next, sunk;
    u32 shape;
    u64 checksum, side;
} Schedule;
typedef struct Scheduled { usize index; u64 value; } Scheduled;

static u32 map_work(u32 shape, usize i) {
    return shape == SKEWED && i % 64 == 0 ? 2048 : 16;
}
static i32 scheduled_source(void *arg, Item *out, Arena *a) {
    Schedule *s = arg;
    if (s->next == s->records) return 0;
    if (s->shape == SOURCE_BOUND) s->side += compute(s->next, 256);
    Scheduled *v = new(a, Scheduled);
    v->index = s->next++;
    *out = (Item){v, sizeof *v, v->index};
    return 1;
}
static i32 scheduled_map(void *arg, Item *item, Arena *a, Ctx *c) {
    (void)a;
    Schedule *s = arg;
    Scheduled *v = item->data;
    v->value = compute(v->index, map_work(s->shape, v->index));
    s->workers[c->worker].items++;
    return 0;
}
static i32 scheduled_sink(void *arg, Item *item) {
    Schedule *s = arg;
    Scheduled *v = item->data;
    CHECK(v->index == s->sunk++);
    s->checksum += v->value;
    if (s->shape == SINK_BOUND) s->side += compute(v->index, 256);
    return 0;
}

static void scheduling(Ctx *c, bool quick, WorkerCount *workers) {
    static const char names[][17] = {"balanced_long", "stragglers", "source_bound",
                                  "sink_bound", "short_after_idle"};
    for (u32 shape = 0; shape <= BURST; shape++) {
        usize count = shape == BURST ? 64 : quick ? 512 : 8192;
        u64 expected = 0, side = 0;
        for (usize i = 0; i < count; i++) {
            expected += compute(i, map_work(shape, i));
            if (shape == SOURCE_BOUND || shape == SINK_BOUND) side += compute(i, 256);
        }
        for (u32 wi = 0; wi < (shape == SKEWED ? 2u : 1u); wi++) {
            u32 window = shape == SKEWED && wi == 0 ? 4 : 0;
            for (u32 r = 0; r <= (quick ? 2u : 5u); r++) {
                Schedule s = {.workers = workers, .records = count, .shape = shape};
                Stream st = {.source = scheduled_source, .map = scheduled_map,
                    .sink = scheduled_sink, .source_arg = &s, .map_arg = &s,
                    .sink_arg = &s, .window = window, .item_reserve = MiB};
                memset(workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
                if (shape == BURST) sleep_ns(2000000);
                u64 start = time_ns();
                CHECK(par_stream(c, &st) == 0);
                u64 elapsed = time_ns() - start;
                CHECK(s.sunk == count && s.checksum == expected && s.side == side);
                Measurement m = {.family = "scheduling", .name = names[shape],
                    .policy = shape == BURST ? "idle_2ms_before_call" : "warm_executor",
                    .unit = "records", .records = count, .bytes = sizeof(Scheduled),
                    .batch = 1, .window = window, .work = shape, .operations = count,
                    .working_set = USIZE_MAX,
                    .peak = USIZE_MAX, .bound = USIZE_MAX,
                    .active = active_workers(workers), .ns = elapsed, .checksum = s.checksum};
                if (r) report(&m, r - 1);
            }
        }
    }
}

typedef struct AllocationSlot { u8 *ptr; usize size; u8 marker; } AllocationSlot;
typedef struct AllocationResult {
    _Alignas(CACHE_LINE) usize operations, copied, peak;
    u64 checksum;
    u32 worker;
} AllocationResult;
typedef struct Allocations {
    AllocationResult *results;
    usize slots, cycles;
} Allocations;

static void check_slot(const AllocationSlot *s) {
    CHECK(s->ptr[0] == s->marker && s->ptr[s->size - 1] == s->marker);
}
static bool churn(void *arg, usize begin, usize end, Ctx *c) {
    Allocations *a = arg;
    static const usize sizes[] = {24, 127, 129, 1000, 4097, 32767, 262144, 262145, 524321};
    for (usize task = begin; task < end; task++) {
        AllocationSlot slots[64] = {0};
        AllocationResult r = {.worker = c->worker};
        Heap *h = heap_create(32, 64 * MiB);
        CHECK(h);
        for (usize i = 0; i < a->slots; i++) {
            AllocationSlot *s = &slots[i];
            s->size = sizes[i % (sizeof sizes / sizeof *sizes)];
            s->ptr = heap_alloc(h, s->size);
            s->marker = (u8)(i + task);
            s->ptr[0] = s->ptr[s->size - 1] = s->marker;
            r.operations++;
            r.peak = max_size(r.peak, h->used);
        }
        usize pinned = a->slots / 4, changing = a->slots - pinned;
        for (usize cycle = 0; cycle < a->cycles; cycle++)
            for (usize j = 0; j < changing; j++) {
                usize i = pinned + (j * 17 + cycle * 7) % changing;
                AllocationSlot *s = &slots[i];
                usize size = sizes[(i + cycle + 1) % (sizeof sizes / sizeof *sizes)];
                check_slot(s);
                if (j % 4 == 0) {
                    usize old = (usize)s->ptr;
                    s->ptr = heap_resize(h, s->ptr, s->size, size);
                    CHECK(s->ptr[0] == s->marker);
                    if (size >= s->size) CHECK(s->ptr[s->size - 1] == s->marker);
                    if ((usize)s->ptr != old) {
                        r.copied += min_size(s->size, size);
                        r.peak = max_size(r.peak, h->used + s->size);
                    }
                    r.operations++;
                } else {
                    heap_free(h, s->ptr, s->size);
                    s->ptr = heap_alloc(h, size);
                    r.operations += 2;
                }
                s->size = size;
                s->marker = (u8)(i + task + cycle + 1);
                s->ptr[0] = s->ptr[size - 1] = s->marker;
                r.peak = max_size(r.peak, h->used);
            }
        for (usize i = 0; i < a->slots; i++) {
            check_slot(&slots[i]);
            r.checksum += (u64)slots[i].marker + slots[i].size * 257;
            heap_free(h, slots[i].ptr, slots[i].size);
            r.operations++;
        }
        CHECK(h->used == 0);
        heap_destroy(h);
        a->results[task] = r;
    }
    return true;
}

static void allocation_lifetimes(Ctx *c, bool quick, Arena *a) {
    usize tasks = quick ? 4 : 16;
    AllocationResult *results = new_array(a, AllocationResult, tasks);
    Allocations args = {.results = results, .slots = quick ? 16 : 64,
                        .cycles = quick ? 3 : 16};
    for (u32 r = 0; r <= (quick ? 2u : 5u); r++) {
        u64 start = time_ns();
        CHECK(par_for(c, tasks, 1, churn, &args));
        u64 elapsed = time_ns() - start;
        u8 seen[WORKERS_MAX] = {0};
        Measurement m = {.family = "allocation", .name = "mixed_lifetimes",
            .policy = "private_heaps_endpoints_touched", .unit = "heap_calls",
            .records = tasks * args.slots, .bytes = USIZE_MAX, .batch = args.slots,
            .grain = 1, .work = args.cycles, .working_set = USIZE_MAX,
            .peak = USIZE_MAX, .ns = elapsed};
        for (usize i = 0; i < tasks; i++) {
            CHECK(results[i].worker < executor_width());
            seen[results[i].worker] = 1;
            m.operations += results[i].operations;
            m.copied += results[i].copied;
            m.bound += results[i].peak;
            m.checksum += results[i].checksum;
        }
        for (u32 i = 0; i < executor_width(); i++) m.active += seen[i];
        if (r) report(&m, r - 1);
    }
}

static void working_sets(bool quick, Arena *a) {
    usize chunk = 64 * KiB, pairs = quick ? 32 : 2048, copies = 2 * pairs;
    u64 *src = arena_alloc(a, pairs * chunk, 128);
    u64 *dst = arena_alloc(a, pairs * chunk, 128);
    usize words = chunk / sizeof(u64);
    u64 expected = 0;
    for (usize i = 0; i < pairs; i++)
        for (usize j = 0; j < words; j++) {
            u64 value = mix(j);
            src[i * words + j] = value;
            if (!i) expected += value;
        }
    memset(dst, 0, pairs * chunk);
    for (u32 r = 0; r <= (quick ? 2u : 5u); r++)
        for (u32 v = 0; v < 2; v++) {
            bool rotate = ((v + r) & 1) != 0;
            usize used = rotate ? pairs : 1;
            u64 start = time_ns();
            for (usize i = 0; i < copies; i++) {
                usize slot = rotate ? i & (pairs - 1) : 0;
                memcpy(dst + slot * words, src + slot * words, chunk);
                escape(dst);
            }
            u64 elapsed = time_ns() - start, observed = 0;
            for (usize i = 0; i < used; i++) {
                CHECK(memcmp(src + i * words, dst + i * words, chunk) == 0);
                for (usize j = 0; j < words; j++) observed += dst[i * words + j];
            }
            CHECK(observed == expected * used);
            Measurement m = {.family = "allocation", .name = rotate ? "copy_rotating" : "copy_reused",
                .policy = rotate ? "rotating_pairs" : "reused_pair", .unit = "bytes",
                .records = copies, .bytes = chunk, .batch = 1,
                .working_set = 2 * used * chunk, .operations = copies * chunk,
                .copied = copies * chunk, .peak = 2 * pairs * chunk,
                .bound = 2 * pairs * chunk, .active = 1,
                .ns = elapsed, .checksum = observed * (copies / used)};
            if (r) report(&m, r - 1);
        }
}

int tool_main(Ctx *c, int argc, char **argv) {
    if (argc == 2 && text_equal(argv[1], "--describe")) {
        describe("describe");
        return 0;
    }
    if (argc < 2 || argc > 3 || (argc == 3 && !text_equal(argv[2], "--quick")))
        die("usage: bench_scenarios pipeline|scheduling|allocation [--quick]");
    bool is_pipeline = text_equal(argv[1], "pipeline");
    bool is_scheduling = text_equal(argv[1], "scheduling");
    bool is_allocation = text_equal(argv[1], "allocation");
    if (!is_pipeline && !is_scheduling && !is_allocation)
        die("unknown scenario family");
    bool quick = argc == 3;
    describe(argv[1]);
    Out o = {0};
    out_text(&o, "family,case,repeat,workers,active_workers,records,bytes_per_record,batch_records,grain,window,work,working_set_bytes,buffer_policy,operations,operation_unit,ns,bytes_copied,peak_live_payload_bytes,retained_payload_bound_bytes,checksum\n");
    out_flush(&o, 1);
    executor_start();
    if (executor_width() != executor_requested_width())
        die("scenario benchmark requires the requested executor width");
    Arena *a = arena_create(512 * MiB, 0);
    CHECK(a);
    WorkerCount *workers = new_array(a, WorkerCount, WORKERS_MAX);
    if (is_pipeline) pipeline(c, quick, workers);
    if (is_scheduling) scheduling(c, quick, workers);
    if (is_allocation) {
        allocation_lifetimes(c, quick, a);
        working_sets(quick, a);
    }
    arena_destroy(a);
    return 0;
}
