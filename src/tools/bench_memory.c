#include "bench.h"

static void arenas(bool quick) {
    usize bytes = quick ? 4 * MiB : 32 * MiB;
    usize count = quick ? 32768 : 262144;
    u32 repeats = quick ? 2 : 5;
    for (u32 r = 0; r < repeats; r++) {
        u64 start = time_ns();
        Arena *a = arena_create(128 * MiB, 0);
        u64 elapsed = time_ns() - start;
        CHECK(a);
        bench_row("arena_reserve", r, 1, bytes, 0, 0, 1, elapsed, a->used, a->committed - ARENA_HEADER, ARENA_HEADER);
        start = time_ns();
        volatile u8 *p = arena_alloc(a, bytes, 64);
        for (usize i = 0; i < bytes; i += 4096) p[i] = 0x71;
        elapsed = time_ns() - start;
        u64 sum = 0;
        for (usize i = 0; i < bytes; i += 4096) { CHECK(p[i] == 0x71); sum += p[i]; }
        bench_row("arena_grow_page_touch", r, 1, bytes, 4096, 0, bytes, elapsed, sum, a->committed - ARENA_HEADER, ARENA_HEADER);
        arena_reset(a);
        start = time_ns();
        for (usize i = 0; i < count; i++) {
            u64 *item = arena_alloc(a, 32, 16);
            *item = i;
            escape(item);
        }
        elapsed = time_ns() - start;
        sum = 0;
        for (usize i = 0; i < count; i++) {
            u64 value = *(u64 *)((u8 *)a + ARENA_HEADER + i * 32);
            CHECK(value == i);
            sum += value;
        }
        bench_row("arena_warm_bump", r, 1, 32, 0, 0, count, elapsed, sum, a->committed - ARENA_HEADER, ARENA_HEADER);
        start = time_ns();
        arena_reset(a);
        elapsed = time_ns() - start;
        bench_row("arena_reset_retained", r, 1, bytes, 0, 0, 1, elapsed, a->used, a->committed - ARENA_HEADER, ARENA_HEADER);
        arena_reset(a);
        usize trim_bytes = a->committed - VM_GRANULE;
        start = time_ns();
        arena_reset(a);
        elapsed = time_ns() - start;
        CHECK(a->committed == VM_GRANULE);
        bench_row("arena_reset_trim", r, 1, trim_bytes, 0, 0, 1, elapsed, a->used, a->committed - ARENA_HEADER, ARENA_HEADER);
        arena_destroy(a);
    }
}

static void pool_heap(bool quick) {
    usize n = quick ? 1024 : 8192;
    u32 repeats = quick ? 2 : 5;
    Arena *meta = arena_create(4 * MiB, 0);
    CHECK(meta);
    Handle *handles = new_array(meta, Handle, n);
    void **ptrs = new_array(meta, void *, n);
    Pool pool;
    CHECK(pool_create(&pool, 32, 16, (u32)n + 1));
    Heap *heap = heap_create(32, 64 * MiB);
    CHECK(heap);
    static const usize sizes[] = {24, 127, 129, 257, 1000, 4097, 32767};
    for (u32 r = 0; r <= repeats; r++) {
        u64 begin = time_ns();
        for (usize i = 0; i < n; i++) {
            handles[i] = pool_alloc(&pool);
            *(u64 *)pool_get(&pool, handles[i]) = i;
        }
        u64 elapsed = time_ns() - begin, sum = 0;
        for (usize i = 0; i < n; i++) {
            CHECK(*(u64 *)pool_get(&pool, handles[i]) == i);
            sum += i;
        }
        if (r) bench_row("pool_reuse_alloc", r - 1, 1, 32, 0, 0, n, elapsed, sum,
                         pool.slots->committed - ARENA_HEADER, pool.gens->committed + ARENA_HEADER);
        begin = time_ns();
        for (usize i = 0; i < n; i++) pool_free(&pool, handles[i]);
        elapsed = time_ns() - begin;
        CHECK(!pool_get(&pool, handles[0]));
        if (r) bench_row("pool_free", r - 1, 1, 32, 0, 0, n, elapsed, sum,
                         pool.slots->committed - ARENA_HEADER, pool.gens->committed + ARENA_HEADER);
        begin = time_ns();
        for (usize i = 0; i < n; i++) {
            ptrs[i] = heap_alloc(heap, sizes[i % 7]);
            *(u64 *)ptrs[i] = i;
            escape(ptrs[i]);
        }
        elapsed = time_ns() - begin;
        for (usize i = 0; i < n; i++)
            CHECK(*(u64 *)ptrs[i] == i && heap_owns(heap, ptrs[i], sizes[i % 7]));
        if (r) bench_row("heap_mixed_reuse_alloc", r - 1, 1, n, 0, 0, n, elapsed, sum,
                         heap_data_committed(heap), heap_metadata_committed(heap));
        begin = time_ns();
        for (usize i = 0; i < n; i++) heap_free(heap, ptrs[i], sizes[i % 7]);
        elapsed = time_ns() - begin;
        CHECK(heap->used == 0);
        if (r) bench_row("heap_mixed_free", r - 1, 1, n, 0, 0, n, elapsed, sum,
                         heap_data_committed(heap), heap_metadata_committed(heap));
    }
    heap_destroy(heap);
    pool_destroy(&pool);
    arena_destroy(meta);
}

static void copies(bool quick) {
    usize bytes = quick ? 4 * MiB : 32 * MiB;
    Arena *a = arena_create(128 * MiB, 0);
    CHECK(a);
    u64 *src = arena_alloc(a, bytes, 64), *dst = arena_alloc(a, bytes, 64);
    for (usize i = 0; i < bytes / 8; i++) src[i] = mix(i);
    memcpy(dst, src, bytes);
    for (u32 r = 0; r < (quick ? 2u : 5u); r++) {
        u64 begin = time_ns();
        memcpy(dst, src, bytes);
        escape(dst);
        u64 elapsed = time_ns() - begin, sum = 0;
        for (usize i = 0; i < bytes / 8; i++) { CHECK(dst[i] == src[i]); sum += dst[i]; }
        bench_row("memcpy_warm", r, 1, bytes, 0, 0, bytes, elapsed, sum, a->committed - ARENA_HEADER, ARENA_HEADER);
    }
    arena_destroy(a);
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    bool quick = quick_mode(argc, argv);
    bench_header("memory");
    clock_samples(quick);
    arenas(quick);
    pool_heap(quick);
    copies(quick);
    return 0;
}
