#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef size_t usize;
#include "bench_work.h"

#define CACHE_LINE 128
#define WORKERS_MAX 256u
#define MiB ((usize)1024 * 1024)
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); \
} } while (0)

static void pt_check(int error) {
    if (error) {
        fprintf(stderr, "pthread: %s\n", strerror(error));
        exit(1);
    }
}

static u64 time_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0);
    return (u64)ts.tv_sec * UINT64_C(1000000000) + (u64)ts.tv_nsec;
}

static void idle(void) {
    struct timespec left = {.tv_nsec = 2000000};
    while (nanosleep(&left, &left)) CHECK(errno == EINTR);
}

static void *allocate(usize size) {
    void *p = malloc(size);
    CHECK(p);
    return p;
}

static void *zero_aligned(usize size) {
    CHECK(size % CACHE_LINE == 0);
    void *p = aligned_alloc(CACHE_LINE, size);
    CHECK(p);
    memset(p, 0, size);
    return p;
}

typedef void Body(void *arg, usize begin, usize end, u32 worker);
typedef struct WorkerCount {
    _Alignas(CACHE_LINE) u64 items;
    u64 chunks, sum;
} WorkerCount;

typedef struct Pool {
    pthread_mutex_t mutex;
    pthread_cond_t work, done;
    pthread_t threads[WORKERS_MAX];
    u32 ids[WORKERS_MAX], width, ready, pending;
    u64 generation;
    bool stopping, static_ranges;
    Body *body;
    void *arg;
    usize count, grain;
    _Alignas(CACHE_LINE) _Atomic usize next;
} Pool;
static Pool pool;

static void help(u32 worker) {
    usize count = pool.count, grain = pool.grain;
    if (pool.static_ranges) {
        usize chunks = count / grain + (count % grain != 0);
        usize first = chunks * worker / pool.width;
        usize last = chunks * (worker + 1) / pool.width;
        for (usize k = first; k < last; k++) {
            usize begin = k * grain;
            usize end = count - begin < grain ? count : begin + grain;
            pool.body(pool.arg, begin, end, worker);
        }
    } else {
        for (;;) {
            if (atomic_load_explicit(&pool.next, memory_order_relaxed) >= count) break;
            usize begin = atomic_fetch_add(&pool.next, grain);
            if (begin >= count) break;
            usize end = count - begin < grain ? count : begin + grain;
            pool.body(pool.arg, begin, end, worker);
        }
    }
}

static void *worker_main(void *arg) {
    u32 id = *(u32 *)arg;
    u64 generation = 0;
    pt_check(pthread_mutex_lock(&pool.mutex));
    pool.ready++;
    pt_check(pthread_cond_signal(&pool.done));
    for (;;) {
        while (!pool.stopping && generation == pool.generation)
            pt_check(pthread_cond_wait(&pool.work, &pool.mutex));
        if (pool.stopping) break;
        generation = pool.generation;
        pt_check(pthread_mutex_unlock(&pool.mutex));
        help(id);
        pt_check(pthread_mutex_lock(&pool.mutex));
        CHECK(pool.pending);
        if (!--pool.pending) pt_check(pthread_cond_signal(&pool.done));
    }
    pt_check(pthread_mutex_unlock(&pool.mutex));
    return NULL;
}

static void pool_start(void) {
    pt_check(pthread_mutex_init(&pool.mutex, NULL));
    pt_check(pthread_cond_init(&pool.work, NULL));
    pt_check(pthread_cond_init(&pool.done, NULL));
    for (u32 i = 1; i < pool.width; i++) {
        pool.ids[i] = i;
        pt_check(pthread_create(&pool.threads[i], NULL, worker_main, &pool.ids[i]));
    }
    pt_check(pthread_mutex_lock(&pool.mutex));
    while (pool.ready != pool.width - 1)
        pt_check(pthread_cond_wait(&pool.done, &pool.mutex));
    pt_check(pthread_mutex_unlock(&pool.mutex));
}

static void pool_stop(void) {
    pt_check(pthread_mutex_lock(&pool.mutex));
    pool.stopping = true;
    pt_check(pthread_cond_broadcast(&pool.work));
    pt_check(pthread_mutex_unlock(&pool.mutex));
    for (u32 i = 1; i < pool.width; i++) pt_check(pthread_join(pool.threads[i], NULL));
    pt_check(pthread_cond_destroy(&pool.work));
    pt_check(pthread_cond_destroy(&pool.done));
    pt_check(pthread_mutex_destroy(&pool.mutex));
}

static void parallel(usize count, usize grain, Body *body, void *arg) {
    if (!grain) {
        grain = count / (8 * pool.width);
        if (!grain) grain = 1;
    }
    if (pool.width == 1 || count <= grain) {
        for (usize begin = 0; begin < count;) {
            usize end = count - begin < grain ? count : begin + grain;
            body(arg, begin, end, 0);
            begin = end;
        }
        return;
    }
    pt_check(pthread_mutex_lock(&pool.mutex));
    pool.body = body;
    pool.arg = arg;
    pool.count = count;
    pool.grain = grain;
    atomic_store(&pool.next, 0);
    pool.pending = pool.width - 1;
    pool.generation++;
    pt_check(pthread_cond_broadcast(&pool.work));
    pt_check(pthread_mutex_unlock(&pool.mutex));
    help(0);
    pt_check(pthread_mutex_lock(&pool.mutex));
    while (pool.pending) pt_check(pthread_cond_wait(&pool.done, &pool.mutex));
    pt_check(pthread_mutex_unlock(&pool.mutex));
}

static void row(const char *name, u32 repeat, u32 active, usize size,
                usize grain, u32 work, u64 units, u64 ns, u64 sum) {
    CHECK(units <= UINT64_MAX / UINT64_C(1000000000));
    CHECK(printf("%s,%u,%u,%u,%zu,%zu,%u,%" PRIu64 ",%" PRIu64 ",",
                 name, repeat, pool.width, active, size, grain, work, units, ns) > 0);
    if (ns) CHECK(printf("%" PRIu64, units * UINT64_C(1000000000) / ns) > 0);
    else {
        CHECK(printf("NA") > 0);
        fprintf(stderr, "benchmark sample below clock resolution; ns=0, rate=NA\n");
    }
    CHECK(printf(",%" PRIu64 ",NA,NA\n", sum) > 0);
}

static u32 active_workers(const WorkerCount *workers) {
    u32 active = 0;
    for (u32 i = 0; i < pool.width; i++) active += workers[i].items != 0;
    return active;
}

typedef struct Kernel {
    u64 *input, *output;
    WorkerCount *workers;
    u32 work;
    bool claims_only;
} Kernel;

static void kernel(void *arg, usize begin, usize end, u32 worker) {
    Kernel *k = arg;
    CHECK(worker < pool.width);
    WorkerCount *w = &k->workers[worker];
    w->items += end - begin;
    w->chunks++;
    u64 sum = 0;
    for (usize i = begin; i < end; i++) {
        if (k->claims_only) sum += i + 1;
        else k->output[i] = k->work ? compute(i, k->work) : k->input[i];
    }
    w->sum += sum;
}

static u64 verify(Kernel *k, usize n) {
    u64 count = 0, sum = 0;
    for (u32 i = 0; i < pool.width; i++) {
        count += k->workers[i].items;
        sum += k->workers[i].sum;
    }
    CHECK(count == n);
    if (k->claims_only) CHECK(sum == (u64)n * (n + 1) / 2);
    else for (usize i = 0; i < n; i++) {
        CHECK(k->output[i] == k->input[i]);
        sum += k->output[i];
    }
    return sum;
}

static void sweep(Kernel *k, usize n, u32 repeats, const char *serial, const char *par) {
    for (usize i = 0; i < n; i++) k->input[i] = compute(i, k->work);
    memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
    kernel(k, 0, n, 0);
    (void)verify(k, n);
    for (u32 r = 0; r < repeats; r++) {
        memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        u64 begin = time_ns();
        kernel(k, 0, n, 0);
        u64 elapsed = time_ns() - begin, sum = verify(k, n);
        row(serial, r, 1, n, n, k->work, n, elapsed, sum);
    }
    static const usize grains[] = {1, 64, 4096, 0};
    for (usize g = 0; g < sizeof grains / sizeof *grains; g++) {
        usize grain = grains[g];
        if (!k->work && !k->claims_only && grain == 1) continue;
        parallel(n, grain, kernel, k);
        for (u32 r = 0; r < repeats; r++) {
            memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
            u64 begin = time_ns();
            parallel(n, grain, kernel, k);
            u64 elapsed = time_ns() - begin, sum = verify(k, n);
            row(par, r, active_workers(k->workers), n, grain, k->work, n, elapsed, sum);
        }
    }
}

static void parallel_bench(bool quick, u32 repeats) {
    u64 begin = time_ns();
    pool_start();
    row("executor_start", 0, 0, pool.width, 0, 0, 1, time_ns() - begin, 0);
    usize capacity = quick ? 65536 : 4 * 1024 * 1024;
    Kernel k = {.input = zero_aligned(capacity * sizeof(u64)),
                .output = zero_aligned(capacity * sizeof(u64)),
                .workers = zero_aligned(sizeof(WorkerCount) * WORKERS_MAX)};
    sweep(&k, capacity, repeats, "copy_serial", "copy_parallel");
    k.work = 64;
    sweep(&k, quick ? 8192 : 131072, repeats, "compute_serial", "compute_parallel");
    k.work = 0;
    k.claims_only = true;
    sweep(&k, quick ? 8192 : 131072, repeats, "claims_serial", "claims_parallel");
    usize jobs = quick ? 128 : 4096;
    for (u32 r = 0; r < repeats; r++) {
        memset(k.workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        begin = time_ns();
        for (usize j = 0; j < jobs; j++) parallel(64, 1, kernel, &k);
        u64 elapsed = time_ns() - begin, count = 0, sum = 0;
        for (u32 i = 0; i < pool.width; i++) {
            count += k.workers[i].items;
            sum += k.workers[i].sum;
        }
        CHECK(count == jobs * 64 && sum == jobs * 64 * 65 / 2);
        row("dispatch_warm", r, active_workers(k.workers), 64, 1, 0, jobs, elapsed, sum);
        memset(k.workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        idle();
        begin = time_ns();
        parallel(64, 1, kernel, &k);
        elapsed = time_ns() - begin;
        sum = verify(&k, 64);
        row("dispatch_after_2ms_idle", r, active_workers(k.workers), 64, 1, 0, 1, elapsed, sum);
    }
    free(k.workers);
    free(k.output);
    free(k.input);
    pool_stop();
}

static void memory_bench(bool quick, u32 repeats) {
    usize n = quick ? 1024 : 8192;
    void **ptrs = allocate(n * sizeof *ptrs);
    static const usize sizes[] = {24, 127, 129, 257, 1000, 4097, 32767};
    for (u32 mixed = 0; mixed < 2; mixed++) {
        for (u32 r = 0; r <= repeats; r++) {
            u64 begin = time_ns();
            for (usize i = 0; i < n; i++) {
                ptrs[i] = allocate(mixed ? sizes[i % 7] : 32);
                *(u64 *)ptrs[i] = i;
                escape(ptrs[i]);
            }
            u64 elapsed = time_ns() - begin, sum = 0;
            for (usize i = 0; i < n; i++) { CHECK(*(u64 *)ptrs[i] == i); sum += i; }
            if (r) row(mixed ? "malloc_mixed_reuse_alloc" : "malloc_32_reuse_alloc",
                       r - 1, 1, mixed ? n : 32, 0, 0, n, elapsed, sum);
            begin = time_ns();
            for (usize i = 0; i < n; i++) free(ptrs[i]);
            elapsed = time_ns() - begin;
            if (r) row(mixed ? "malloc_mixed_free" : "malloc_32_free",
                       r - 1, 1, mixed ? n : 32, 0, 0, n, elapsed, sum);
        }
    }
    free(ptrs);
    usize bytes = quick ? 4 * MiB : 32 * MiB;
    u64 *src = zero_aligned(bytes), *dst = zero_aligned(bytes);
    for (usize i = 0; i < bytes / 8; i++) src[i] = mix(i);
    memcpy(dst, src, bytes);
    for (u32 r = 0; r < repeats; r++) {
        u64 begin = time_ns();
        memcpy(dst, src, bytes);
        escape(dst);
        u64 elapsed = time_ns() - begin, sum = 0;
        for (usize i = 0; i < bytes / 8; i++) { CHECK(dst[i] == src[i]); sum += dst[i]; }
        row("memcpy_warm", r, 1, bytes, 0, 0, bytes, elapsed, sum);
    }
    free(dst);
    free(src);
}

typedef struct Payload { u64 value; bool mapped; } Payload;
typedef struct Item { Payload *data; u64 *temporary; usize tag; } Item;
typedef struct Pipeline {
    Item *items;
    WorkerCount *workers;
    u32 work;
} Pipeline;

static void map_batch(void *arg, usize begin, usize end, u32 worker) {
    Pipeline *p = arg;
    for (usize i = begin; i < end; i++) {
        Item *item = &p->items[i];
        item->temporary = allocate(512);
        item->temporary[0] = compute(item->tag, p->work + (u32)(item->tag & 7));
        item->data->value = item->temporary[0];
        item->data->mapped = true;
        p->workers[worker].items++;
        escape(item->temporary);
    }
}

static u64 stream_call(usize count, u32 window, Pipeline *p) {
    p->items = calloc(window, sizeof *p->items);
    CHECK(p->items);
    usize next = 0, sunk = 0, attempts = 0, cleaned = 0;
    u64 sum = 0;
    bool eof = false;
    while (!eof) {
        usize filled = 0;
        while (filled < window) {
            attempts++;
            if (next == count) { eof = true; cleaned++; break; }
            Item *item = &p->items[filled++];
            item->data = calloc(1, sizeof(Payload));
            CHECK(item->data);
            item->tag = next++;
        }
        if (filled) parallel(filled, 1, map_batch, p);
        for (usize i = 0; i < filled; i++) {
            Item *item = &p->items[i];
            CHECK(item->tag == sunk && item->data->mapped);
            sum += item->data->value;
            sunk++;
            free(item->temporary);
            free(item->data);
            cleaned++;
        }
    }
    CHECK(sunk == count && cleaned == attempts && attempts == count + 1);
    free(p->items);
    return sum;
}

static void stream_bench(bool quick, u32 repeats) {
    pool_start();
    WorkerCount *workers = zero_aligned(sizeof(WorkerCount) * WORKERS_MAX);
    usize count = quick ? 512 : 8192;
    static const u32 windows[] = {1, 4, 16, 0}, work[] = {1, 256};
    for (usize cost = 0; cost < 2; cost++) {
        u64 expected = 0;
        for (usize i = 0; i < count; i++) expected += compute(i, work[cost] + (u32)(i & 7));
        for (usize wi = 0; wi < sizeof windows / sizeof *windows; wi++) {
            for (u32 r = 0; r <= repeats; r++) {
                memset(workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
                Pipeline p = {.workers = workers, .work = work[cost]};
                u32 window = windows[wi] ? windows[wi] : 4 * pool.width;
                u64 begin = time_ns();
                u64 sum = stream_call(count, window, &p);
                u64 elapsed = time_ns() - begin, mapped = 0;
                for (u32 i = 0; i < pool.width; i++) mapped += workers[i].items;
                CHECK(sum == expected && mapped == count);
                if (r) row("ordered_stream_call", r - 1, active_workers(workers), count,
                           windows[wi], work[cost], count, elapsed, sum);
            }
        }
    }
    free(workers);
    pool_stop();
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "--quick"))) {
        fprintf(stderr, "usage: bench_hosted memory|parallel|parallel-static|stream [--quick]\n");
        return 1;
    }
    bool memory = !strcmp(argv[1], "memory"), stream = !strcmp(argv[1], "stream");
    pool.static_ranges = !strcmp(argv[1], "parallel-static");
    CHECK(memory || stream || pool.static_ranges || !strcmp(argv[1], "parallel"));
    const char *width = getenv("WORKERS");
    CHECK(width && *width >= '0' && *width <= '9');
    char *end;
    errno = 0;
    unsigned long requested = strtoul(width, &end, 10);
    CHECK(!errno && !*end && requested >= 1 && requested <= WORKERS_MAX);
    pool.width = memory ? 1 : (u32)requested;
    bool quick = argc == 3;
    u32 repeats = quick ? 2 : 5;
    CHECK(printf("# hosted %s architecture=aarch64 profile=" RT_PROFILE
                 " requested_workers=%lu clock=CLOCK_UPTIME_RAW schedule=%s\n",
                 argv[1], requested, pool.static_ranges ? "static" : "dynamic") > 0);
    CHECK(puts("case,repeat,workers,active_workers,size,grain,work,units,ns,units_per_s,checksum,payload_committed,metadata_committed") >= 0);
    for (u32 r = 0; r < repeats; r++) {
        u64 begin = time_ns();
        for (u32 i = 0; i < 256; i++) (void)time_ns();
        row("clock_reads", r, 1, 256, 0, 0, 256, time_ns() - begin, 0);
    }
    if (memory) memory_bench(quick, repeats);
    else if (stream) stream_bench(quick, repeats);
    else parallel_bench(quick, repeats);
    CHECK(fflush(stdout) == 0);
    return 0;
}
