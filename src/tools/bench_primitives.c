#ifdef BENCH_HOSTED
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef size_t usize;
#define MiB ((usize)1024 * 1024)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "primitive benchmark: %s\n", #x); exit(1); } } while (0)
static u64 time_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0);
    return (u64)ts.tv_sec * UINT64_C(1000000000) + (u64)ts.tv_nsec;
}
static void report(const char *name, u32 repeat, usize n, usize offset,
                   usize iterations, u64 ns, u64 sum) {
    CHECK(printf("%s,%u,1,1,%zu,%zu,0,%zu,%" PRIu64 ",", name, repeat,
                 n, offset, iterations, ns) > 0);
    if (ns) CHECK(printf("%" PRIu64, (u64)iterations * 1000000000 / ns) > 0);
    else CHECK(printf("NA") > 0);
    CHECK(printf(",%" PRIu64 ",NA,NA\n", sum) > 0);
}
#else
#include "bench.h"
static void report(const char *name, u32 repeat, usize n, usize offset,
                   usize iterations, u64 ns, u64 sum) {
    bench_row(name, repeat, 1, n, offset, 0, iterations, ns, sum, USIZE_MAX, USIZE_MAX);
}
#endif

enum { COPY, MOVE_FORWARD, MOVE_BACKWARD, FILL, ZERO, EQUAL, LAST, CASES };

static int run(int argc, char **argv) {
#ifdef BENCH_HOSTED
    bool quick = argc == 2 && !strcmp(argv[1], "--quick");
#else
    bool quick = argc == 2 && text_equal(argv[1], "--quick");
#endif
    CHECK(argc == 1 || quick);
    usize capacity = 32 * MiB + 256;
#ifdef BENCH_HOSTED
    u8 *storage = aligned_alloc(128, 2 * capacity);
    CHECK(storage);
    CHECK(puts("# primitives hosted profile=" RT_PROFILE " clock=CLOCK_UPTIME_RAW") >= 0);
    CHECK(puts("case,repeat,workers,active_workers,size,grain,work,units,ns,units_per_s,checksum,payload_committed,metadata_committed") >= 0);
#else
    Arena *arena = arena_create(128 * MiB, 0);
    CHECK(arena);
    u8 *storage = arena_alloc(arena, 2 * capacity, 128);
    bench_header("primitives");
#endif
#if defined(__aarch64__)
    u64 dczid;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
#ifdef BENCH_HOSTED
    CHECK(printf("# dczid_el0=%" PRIu64 "\n", dczid) > 0);
#else
    Out info = {0};
    out_text(&info, "# dczid_el0=");
    out_u64(&info, dczid);
    out_char(&info, '\n');
    out_flush(&info, 1);
#endif
#endif
    static const usize sizes[] = {0, 1, 7, 8, 15, 16, 17, 31, 32, 33,
        63, 64, 65, 127, 128, 129, 255, 256, 257, 512, 1024, 4096,
        8192, 16384, 32768, 65535, 65536, 65537, 81920, 98303, 98304, 98305,
        114688, 131071, 131072, 131073, 163840, 196607, 196608, 196609,
        229376, 262143, 262144, 262145, MiB, 32 * MiB};
    static const char names[][17] = {"memcpy", "memmove_forward", "memmove_backward",
        "memset_fill", "memset_zero", "memcmp_equal", "memcmp_last"};
    for (u32 kind = 0; kind < CASES; kind++) {
        for (usize si = 0; si < sizeof sizes / sizeof *sizes; si++) {
            usize n = sizes[si];
            if (quick && n > 65536) continue;
            usize iterations = 4 * MiB / (n ? n : 1);
            if (iterations < 8) iterations = 8;
            if (iterations > 32768) iterations = 32768;
            if (quick) iterations = iterations / 8 + 1;
            for (usize offset = 0; offset <= 1; offset++) {
                u8 *src = storage + offset, *dst = storage + capacity + offset;
                memset(src, 0x71, n + 32);
                memset(dst, 0x71, n + 32);
                if (kind == LAST && n) dst[n - 1] = 0x72;
                for (u32 r = 0; r <= (quick ? 2u : 5u); r++) {
                    u64 observed = 0, begin = time_ns();
                    for (usize i = 0; i < iterations; i++) {
                        switch (kind) {
                        case COPY: CHECK(memcpy(dst, src, n) == dst); break;
                        case MOVE_FORWARD: CHECK(memmove(src, src + 17, n) == src); break;
                        case MOVE_BACKWARD: CHECK(memmove(src + 17, src, n) == src + 17); break;
                        case FILL: CHECK(memset(dst, 0x193, n) == dst); break;
                        case ZERO: CHECK(memset(dst, 0x100, n) == dst); break;
                        case EQUAL: observed += memcmp(src, dst, n) == 0; break;
                        case LAST: observed += n ? memcmp(src, dst, n) < 0 : memcmp(src, dst, 0) == 0; break;
                        }
                    }
                    u64 elapsed = time_ns() - begin, sum = 0;
                    u8 *result = kind == MOVE_FORWARD ? src : kind == MOVE_BACKWARD ? src + 17 : dst;
                    u8 expected = kind == FILL ? 0x93 : kind == ZERO ? 0 : 0x71;
                    if (kind >= EQUAL) {
                        CHECK(observed == iterations);
                        sum = n ? src[n - 1] : 0;
                    } else for (usize i = 0; i < n; i++) {
                        CHECK(result[i] == expected);
                        sum += result[i];
                    }
                    if (r) report(names[kind], r - 1, n, offset, iterations, elapsed, sum);
                }
            }
        }
    }
#ifdef BENCH_HOSTED
    free(storage);
    CHECK(fflush(stdout) == 0);
#else
    arena_destroy(arena);
#endif
    return 0;
}

#ifdef BENCH_HOSTED
int main(int argc, char **argv) { return run(argc, argv); }
#else
int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    return run(argc, argv);
}
#endif
