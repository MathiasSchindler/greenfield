#ifndef GREENFIELD_BENCH_H
#define GREENFIELD_BENCH_H
#include "threading.h"
#include "bench_work.h"

#define STRINGIFY_INNER(x) #x
#define STRINGIFY(x) STRINGIFY_INNER(x)
#define CHECK(x) do { if (!(x)) die(__FILE__ ":" STRINGIFY(__LINE__) ": " #x); } while (0)

typedef struct WorkerCount {
    _Alignas(CACHE_LINE) u64 items;
    u64 chunks, sum;
} WorkerCount;

static inline u32 active_workers(const WorkerCount *counts) {
    u32 active = 0;
    for (u32 i = 0; i < executor_width(); i++) active += counts[i].items != 0;
    return active;
}

static inline bool quick_mode(int argc, char **argv) {
    if (argc == 1) return false;
    if (argc == 2 && text_equal(argv[1], "--quick")) return true;
    die("usage: benchmark [--quick]");
}

static inline void bench_header(const char *name) {
    Out o = {0};
    out_text(&o, "# ");
    out_text(&o, name);
#if defined(__x86_64__)
    out_text(&o, " architecture=x86_64");
#else
    out_text(&o, " architecture=aarch64");
#endif
    out_text(&o, " profile=" RT_PROFILE " requested_workers=");
    out_u64(&o, executor_requested_width());
#if defined(GREENFIELD_GUEST)
    out_text(&o, " clock=guest_tsc\n");
#elif defined(__APPLE__)
    out_text(&o, " clock=cntvct_el0\n");
#else
    out_text(&o, " clock=CLOCK_MONOTONIC_RAW\n");
#endif
    out_text(&o, "case,repeat,workers,active_workers,size,grain,work,units,ns,units_per_s,checksum,payload_committed,metadata_committed\n");
    out_flush(&o, 1);
}

static inline void field(Out *o, u64 n) {
    out_char(o, ',');
    out_u64(o, n);
}

static inline void memory_field(Out *o, usize n) {
    out_char(o, ',');
    if (n == USIZE_MAX) out_text(o, "NA");
    else out_u64(o, n);
}

static inline void bench_row(const char *name, u32 repeat, u32 active,
                             usize size, usize grain, u32 work, u64 units,
                             u64 ns, u64 checksum, usize payload, usize metadata) {
    if (!ns) warn("benchmark sample below clock resolution; ns=0, rate=NA");
    u64 numerator;
    CHECK(!__builtin_mul_overflow(units, 1000000000ull, &numerator));
    Out o = {0};
    out_text(&o, name);
    field(&o, repeat);
    field(&o, executor_width());
    field(&o, active);
    field(&o, size);
    field(&o, grain);
    field(&o, work);
    field(&o, units);
    field(&o, ns);
    if (ns) field(&o, numerator / ns);
    else out_text(&o, ",NA");
    field(&o, checksum);
    memory_field(&o, payload);
    memory_field(&o, metadata);
    out_char(&o, '\n');
    out_flush(&o, 1);
}

static inline void clock_samples(bool quick) {
    for (u32 r = 0; r < (quick ? 2u : 5u); r++) {
        u64 begin = time_ns();
        for (u32 i = 0; i < 256; i++) (void)time_ns();
        u64 elapsed = time_ns() - begin;
        bench_row("clock_reads", r, 1, 256, 0, 0, 256, elapsed, 0, USIZE_MAX, USIZE_MAX);
    }
}

#endif
