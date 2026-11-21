#include "bench.h"

typedef struct Kernel {
    u64 *input, *output;
    WorkerCount *workers;
    u32 work;
    bool claims_only;
} Kernel;

static bool kernel(void *arg, usize begin, usize end, Ctx *c) {
    Kernel *k = arg;
    CHECK(c->worker < executor_width());
    WorkerCount *w = &k->workers[c->worker];
    w->items += end - begin;
    w->chunks++;
    u64 sum = 0;
    for (usize i = begin; i < end; i++) {
        if (k->claims_only) sum += i + 1;
        else k->output[i] = k->work ? compute(i, k->work) : k->input[i];
    }
    w->sum += sum;
    return true;
}

static u64 verify(Kernel *k, usize n) {
    u64 count = 0, sum = 0;
    for (u32 i = 0; i < executor_width(); i++) {
        count += k->workers[i].items;
        sum += k->workers[i].sum;
    }
    CHECK(count == n);
    if (k->claims_only) CHECK(sum == (u64)n * (n + 1) / 2);
    else for (usize i = 0; i < n; i++) { CHECK(k->output[i] == k->input[i]); sum += k->output[i]; }
    return sum;
}

static void sweep(Ctx *c, Kernel *k, usize n, bool quick, const char *serial, const char *parallel) {
    for (usize i = 0; i < n; i++) k->input[i] = compute(i, k->work);
    memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
    CHECK(kernel(k, 0, n, c));
    (void)verify(k, n);
    for (u32 r = 0; r < (quick ? 2u : 5u); r++) {
        memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        u64 begin = time_ns();
        CHECK(kernel(k, 0, n, c));
        u64 elapsed = time_ns() - begin, sum = verify(k, n);
        bench_row(serial, r, 1, n, n, k->work, n, elapsed, sum, USIZE_MAX, USIZE_MAX);
    }
    static const usize grains[] = {1, 64, 4096, 0};
    for (usize g = 0; g < sizeof grains / sizeof *grains; g++) {
        usize grain = grains[g];
        if (!k->work && !k->claims_only && grain == 1) continue;
        CHECK(par_for(c, n, grain, kernel, k));
        for (u32 r = 0; r < (quick ? 2u : 5u); r++) {
            memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
            u64 begin = time_ns();
            CHECK(par_for(c, n, grain, kernel, k));
            u64 elapsed = time_ns() - begin, sum = verify(k, n);
            bench_row(parallel, r, active_workers(k->workers), n, grain, k->work,
                      n, elapsed, sum, USIZE_MAX, USIZE_MAX);
        }
    }
}

static void dispatch(Ctx *c, Kernel *k, bool quick) {
    usize jobs = quick ? 128 : 4096;
    k->work = 0;
    k->claims_only = true;
    for (u32 r = 0; r < (quick ? 2u : 5u); r++) {
        memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        u64 begin = time_ns();
        for (usize j = 0; j < jobs; j++) CHECK(par_for(c, 64, 1, kernel, k));
        u64 elapsed = time_ns() - begin, count = 0, sum = 0;
        for (u32 i = 0; i < executor_width(); i++) {
            count += k->workers[i].items;
            sum += k->workers[i].sum;
        }
        CHECK(count == jobs * 64 && sum == jobs * 64 * 65 / 2);
        bench_row("dispatch_warm", r, active_workers(k->workers), 64, 1, 0, jobs, elapsed, sum, USIZE_MAX, USIZE_MAX);
        memset(k->workers, 0, sizeof(WorkerCount) * WORKERS_MAX);
        sleep_ns(2000000);
        begin = time_ns();
        CHECK(par_for(c, 64, 1, kernel, k));
        elapsed = time_ns() - begin;
        sum = verify(k, 64);
        bench_row("dispatch_after_2ms_idle", r, active_workers(k->workers), 64, 1, 0, 1, elapsed, sum, USIZE_MAX, USIZE_MAX);
    }
}

int tool_main(Ctx *c, int argc, char **argv) {
    bool quick = quick_mode(argc, argv);
    bench_header("parallel");
    clock_samples(quick);
    u64 begin = time_ns();
    executor_start();
    u64 elapsed = time_ns() - begin;
    bench_row("executor_start", 0, 0, executor_width(), 0, 0, 1, elapsed, 0, USIZE_MAX, USIZE_MAX);
    if (executor_requested_width() > 1 && executor_width() == 1)
        die("parallel benchmark unavailable: no helper thread could be started");
    Arena *a = arena_create(256 * MiB, 0);
    CHECK(a);
    usize capacity = quick ? 65536 : 4 * 1024 * 1024;
    Kernel k = {.input = new_array(a, u64, capacity), .output = new_array(a, u64, capacity),
                .workers = new_array(a, WorkerCount, WORKERS_MAX)};
    sweep(c, &k, capacity, quick, "copy_serial", "copy_parallel");
    k.work = 64;
    sweep(c, &k, quick ? 8192 : 131072, quick, "compute_serial", "compute_parallel");
    k.work = 0;
    k.claims_only = true;
    sweep(c, &k, quick ? 8192 : 131072, quick, "claims_serial", "claims_parallel");
    dispatch(c, &k, quick);
    return 0;
}
