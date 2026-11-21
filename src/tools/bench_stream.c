#include "bench.h"

typedef struct Payload { u64 value; bool mapped; } Payload;
typedef struct Pipeline {
    usize count, next, sunk, attempts, cleaned;
    u32 work;
    u64 sum;
    WorkerCount *workers;
} Pipeline;

static i32 source(void *arg, Item *out, Arena *a) {
    Pipeline *p = arg;
    CHECK(!out->data && !out->len && !out->tag);
    p->attempts++;
    if (p->next == p->count) return 0;
    *out = (Item){new(a, Payload), sizeof(Payload), p->next++};
    return 1;
}

static i32 map(void *arg, Item *item, Arena *a, Ctx *c) {
    Pipeline *p = arg;
    CHECK(c->worker < executor_width());
    Payload *payload = item->data;
    u64 *temporary = arena_alloc(a, 512, 16);
    temporary[0] = compute(item->tag, p->work + (u32)(item->tag & 7));
    payload->value = temporary[0];
    payload->mapped = true;
    p->workers[c->worker].items++;
    escape(temporary);
    return 0;
}

static i32 sink(void *arg, Item *item) {
    Pipeline *p = arg;
    Payload *payload = item->data;
    CHECK(item->tag == p->sunk && payload->mapped);
    p->sum += payload->value;
    p->sunk++;
    return 0;
}

static void cleanup(void *arg, Item *item) {
    Pipeline *p = arg;
    if (item->data) CHECK(((Payload *)item->data)->mapped);
    p->cleaned++;
}

int tool_main(Ctx *c, int argc, char **argv) {
    bool quick = quick_mode(argc, argv);
    bench_header("stream");
    clock_samples(quick);
    executor_start();
    if (executor_requested_width() > 1 && executor_width() == 1)
        die("parallel stream benchmark unavailable: no helper thread could be started");
    Arena *a = arena_create(MiB, 0);
    CHECK(a);
    WorkerCount *workers = new_array(a, WorkerCount, WORKERS_MAX);
    usize count = quick ? 512 : 8192;
    static const u32 windows[] = {1, 4, 16, 0};
    static const u32 work[] = {1, 256};
    for (usize cost = 0; cost < 2; cost++) {
        u64 expected = 0;
        for (usize i = 0; i < count; i++) expected += compute(i, work[cost] + (u32)(i & 7));
        for (usize wi = 0; wi < sizeof windows / sizeof *windows; wi++) {
            for (u32 r = 0; r <= (quick ? 2u : 5u); r++) {
                Pipeline p = {.count = count, .work = work[cost], .workers = workers};
                Stream st = {.source = source, .map = map, .sink = sink,
                             .source_arg = &p, .map_arg = &p, .sink_arg = &p,
                             .window = windows[wi], .item_reserve = 4 * MiB, .item_limit = 64 * KiB,
                             .cleanup = cleanup, .cleanup_arg = &p};
                memset(workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
                u64 begin = time_ns();
                CHECK(par_stream(c, &st) == 0);
                u64 elapsed = time_ns() - begin;
                CHECK(p.sunk == count && p.sum == expected && p.cleaned == p.attempts);
                u64 mapped = 0;
                for (u32 i = 0; i < executor_width(); i++) mapped += workers[i].items;
                CHECK(mapped == count);
                if (r) {
                    bench_row("ordered_stream_call", r - 1, active_workers(workers), count, windows[wi],
                              work[cost], count, elapsed, p.sum, USIZE_MAX, USIZE_MAX);
                }
            }
        }
    }
    return 0;
}
