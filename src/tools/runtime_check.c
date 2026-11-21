#include "bench.h"
#include "platform.h"

static void passed(const char *name) {
    Out o = {0};
    out_text(&o, "PASS: ");
    out_text(&o, name);
    out_char(&o, '\n');
    out_flush(&o, 1);
}

static u8 pattern(usize i) { return (u8)(i * 73 + 19); }

static void check_primitives(void) {
    u8 src[640], dst[640];
    static const usize sizes[] = {0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 32, 33,
                                   63, 64, 65, 127, 128, 129, 255, 256, 257, 511};
    for (usize i = 0; i < sizeof src; i++) src[i] = pattern(i);
    for (usize k = 0; k < sizeof sizes / sizeof *sizes; k++) {
        usize n = sizes[k];
        for (usize offset = 0; offset < 32; offset++) {
            CHECK(memset(dst, 0x93, sizeof dst) == dst);
            for (usize i = 0; i < sizeof dst; i++) CHECK(dst[i] == 0x93);
            CHECK(memcpy(dst + offset, src + 31 - offset, n) == dst + offset);
            for (usize i = 0; i < sizeof dst; i++)
                CHECK(dst[i] == (i >= offset && i - offset < n
                                 ? pattern(31 - offset + i - offset) : 0x93));
            CHECK(memcmp(dst + offset, src + 31 - offset, n) == 0);
            if (n) {
                u8 old = dst[offset + n - 1];
                dst[offset + n - 1] = old == 255 ? 254 : (u8)(old + 1);
                int cmp = memcmp(dst + offset, src + 31 - offset, n);
                CHECK(old == 255 ? cmp < 0 : cmp > 0);
            }
        }
        for (usize direction = 0; direction < 2; direction++)
            for (usize gap = 1; gap <= 32; gap++) {
                usize from = direction ? gap : 0, to = direction ? 0 : gap;
                for (usize i = 0; i < sizeof dst; i++) dst[i] = pattern(i);
                CHECK(memmove(dst + to, dst + from, n) == dst + to);
                for (usize i = 0; i < sizeof dst; i++)
                    CHECK(dst[i] == pattern(i >= to && i - to < n ? from + i - to : i));
            }
    }
    u8 *a = vm_reserve(3 * VM_GRANULE), *b = vm_reserve(3 * VM_GRANULE);
    CHECK(a && b);
    CHECK(vm_commit(a + VM_GRANULE, VM_GRANULE));
    CHECK(vm_commit(b + VM_GRANULE, VM_GRANULE));
    for (usize n = 0; n <= 257; n++) {
        u8 *p = a + 2 * VM_GRANULE - n, *q = b + 2 * VM_GRANULE - n;
        memset(p, 0x72, n);
        memcpy(q, p, n);
        CHECK(memcmp(p, q, n) == 0);
        for (usize i = 0; i < n; i++) CHECK(q[i] == 0x72);
    }
    static const usize large[] = {129, 191, 192, 193, 255, 256, 257, 383, 384, 385,
        511, 512, 513, 1023, 1024, 1025, 2047, 2048, 2049, 4095, 4096, 4097, 16383, 16384, 16385,
        VM_GRANULE - 256, VM_GRANULE};
    u8 *p = a + VM_GRANULE, *q = b + VM_GRANULE;
    for (usize k = 0; k < sizeof large / sizeof *large; k++) {
        usize n = large[k];
        for (usize side = 0; side < 2; side++) {
            usize start = side ? VM_GRANULE - n : 0;
            for (usize i = 0; i < VM_GRANULE; i++) { p[i] = pattern(i); q[i] = 0x93; }
            CHECK(memcpy(q + start, p + start, n) == q + start);
            for (usize i = 0; i < VM_GRANULE; i++)
                CHECK(q[i] == (i >= start && i - start < n ? pattern(i) : 0x93));
            CHECK(memcmp(p + start, q + start, n) == 0);
            for (usize zero = 0; zero < 2; zero++) {
                CHECK(memset(q + start, zero ? 0x100 : 0x171, n) == q + start);
                for (usize i = 0; i < VM_GRANULE; i++)
                    CHECK(q[i] == (i >= start && i - start < n ? (zero ? 0 : 0x71) : 0x93));
            }
        }
    }
    for (usize offset = 0; offset < 128; offset++) {
        for (usize i = 0; i < 8192; i++) q[i] = 0x93;
        CHECK(memset(q + offset, 0, 4097) == q + offset);
        for (usize i = 0; i < 8192; i++)
            CHECK(q[i] == (i >= offset && i - offset < 4097 ? 0 : 0x93));
    }
    static const usize move_sizes[] = {257, 513, 16385, VM_GRANULE - 257};
    static const usize gaps[] = {1, 7, 15, 16, 17, 31, 32, 63, 64, 65, 127, 128, 129, 255};
    for (usize m = 0; m < sizeof move_sizes / sizeof *move_sizes; m++)
    for (usize k = 0; k < sizeof gaps / sizeof *gaps; k++)
        for (usize direction = 0; direction < 2; direction++)
            for (usize side = 0; side < 2; side++) {
                usize n = move_sizes[m], gap = gaps[k];
                usize start = side ? VM_GRANULE - n - gap : 0;
                usize from = start + (direction ? gap : 0);
                usize to = start + (direction ? 0 : gap);
                for (usize i = 0; i < VM_GRANULE; i++) q[i] = pattern(i);
                CHECK(memmove(q + to, q + from, n) == q + to);
                for (usize i = 0; i < VM_GRANULE; i++)
                    CHECK(q[i] == pattern(i >= to && i - to < n ? from + i - to : i));
            }
    for (usize first = 0; first < 128; first++) {
        for (usize i = 0; i < 128; i++) p[i] = q[i] = 0x80;
        q[first] = 0xff;
        if (first < 127) q[127] = 0;
        CHECK(memcmp(p, q, 128) < 0 && memcmp(q, p, 128) > 0);
    }
    vm_release(a, 3 * VM_GRANULE);
    vm_release(b, 3 * VM_GRANULE);
    a = vm_reserve(8 * VM_GRANULE);
    b = vm_reserve(8 * VM_GRANULE);
    CHECK(a && b && vm_commit(a + VM_GRANULE, 6 * VM_GRANULE) &&
          vm_commit(b + VM_GRANULE, 6 * VM_GRANULE));
    p = a + VM_GRANULE;
    q = b + VM_GRANULE;
    static const usize medium_sizes[] = {
        65535, 65536, 65537, 98303, 98304, 98305, 196607, 196608, 196609,
        262143, 262144, 262145, 6 * VM_GRANULE
    };
    for (usize k = 0; k < sizeof medium_sizes / sizeof *medium_sizes; k++)
        for (usize side = 0; side < 2; side++) {
            usize n = medium_sizes[k], start = side ? 6 * VM_GRANULE - n : 0;
            for (usize i = 0; i < 6 * VM_GRANULE; i++) p[i] = pattern(i);
            memset(q, 0x93, 6 * VM_GRANULE);
            CHECK(memcpy(q + start, p + start, n) == q + start);
            for (usize i = 0; i < 6 * VM_GRANULE; i++)
                CHECK(q[i] == (i >= start && i - start < n ? pattern(i) : 0x93));
            CHECK(memset(q + start, 0x100, n) == q + start);
            for (usize i = 0; i < 6 * VM_GRANULE; i++)
                CHECK(q[i] == (i >= start && i - start < n ? 0 : 0x93));
        }
    vm_release(a, 8 * VM_GRANULE);
    vm_release(b, 8 * VM_GRANULE);
    passed("memory primitives, overlap, alignment and guard boundaries");
}

static void check_vm_arena(void) {
    CHECK(!vm_reserve(USIZE_MAX & ~(VM_GRANULE - 1)));
    static const usize sizes[] = {VM_GRANULE, 2 * MiB - VM_GRANULE,
                                   2 * MiB, 2 * MiB + VM_GRANULE};
    for (usize i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        usize n = sizes[i];
        u8 *p = vm_reserve(n);
        usize align = VM_GRANULE;
#if defined(__linux__)
        if (n >= 2 * MiB) align = 2 * MiB;
#endif
        CHECK(p && !((usize)p & (align - 1)));
        CHECK(vm_commit(p, n));
        memset(p, 0x93, n);
        vm_decommit(p, n);
        CHECK(vm_commit(p, n));
        for (usize j = 0; j < n; j++) CHECK(p[j] == 0);
        vm_release(p, n);
    }
    u8 *held[8];
    for (usize i = 0; i < 8; i++) {
        usize n = (i + 1) * VM_GRANULE;
        held[i] = vm_reserve(n);
        CHECK(held[i] && !((usize)held[i] & (VM_GRANULE - 1)));
        CHECK(vm_commit(held[i], n));
        held[i][0] = (u8)(i + 1);
        held[i][n - 1] = (u8)(i + 17);
    }
    for (usize j = 0; j < 8; j++) {
        usize i = (j * 3) & 7, n = (i + 1) * VM_GRANULE;
        CHECK(held[i][0] == i + 1 && held[i][n - 1] == i + 17);
        vm_release(held[i], n);
    }
    Arena *a = arena_create(16 * MiB, 0);
    CHECK(a);
    for (usize align = 1; align <= VM_GRANULE; align *= 2) {
        void *p = arena_alloc(a, 3, align);
        CHECK(!((usize)p & (align - 1)));
    }
    usize before_zero = a->used;
    void *empty = arena_alloc(a, 0, VM_GRANULE);
    CHECK(!((usize)empty & (VM_GRANULE - 1)));
    CHECK(a->used >= before_zero && a->used - before_zero < VM_GRANULE);
    CHECK((usize)empty == (usize)a + a->used);
    arena_reset(a);
    u8 *p = arena_alloc(a, 100, 16);
    memset(p, 0x71, 100);
    CHECK(arena_extend(a, p, 100, 1000, 16) == p);
    arena_alloc(a, 1, 1);
    u8 *q = arena_extend(a, p, 1000, 2000, 16);
    CHECK(q != p);
    for (usize i = 0; i < 100; i++) CHECK(q[i] == 0x71);
    usize n = 4;
    u64 *zero = new_array(a, u64, n++);
    CHECK(n == 5);
    for (usize i = 0; i < 4; i++) CHECK(zero[i] == 0);
    u8 *large = arena_alloc(a, 9 * MiB, 64);
    large[0] = 1; large[9 * MiB - 1] = 2;
    CHECK(a->committed >= 9 * MiB && a->used <= a->limit);
    arena_reset(a);
    usize retained = a->committed;
    arena_reset(a);
    CHECK(a->committed == retained);
    arena_reset(a);
    CHECK(a->committed == VM_GRANULE && a->used == ARENA_HEADER);
    arena_destroy(a);
    passed("VM alignment/zeroing and arena growth, extension and retention");
}

static __attribute__((noinline)) void check_one_recovery(Ctx *c) {
    Arena *volatile a = arena_create(VM_GRANULE, 1024);
    CHECK(a);
    volatile ScratchMarks marks = scratch_marks(c);
    Recover r;
    a->recover = &r;
    if (!recover_save(&r)) {
        Scratch first = scratch_begin(c, 0);
        arena_alloc(first.arena, 137, 16);
        Scratch second = scratch_begin(c, first.arena);
        arena_alloc(second.arena, 271, 16);
        arena_alloc(a, 2048, 16);
        die("arena allocation should have recovered");
    }
    scratch_restore(c, marks);
    a->recover = 0;
    CHECK(a->used == ARENA_HEADER);
    for (u32 i = 0; i < 2; i++) CHECK(c->scratch[i]->used == marks.mark[i]);
    arena_destroy(a);
}

static void check_recovery(void) {
    for (u32 existing = 0; existing <= 2; existing++) {
        Ctx local = {0};
        for (u32 i = 0; i < existing; i++) {
            local.scratch[i] = arena_create(SCRATCH_RESERVE, 0);
            CHECK(local.scratch[i]);
            arena_alloc(local.scratch[i], 113 + 32 * i, 16);
        }
        check_one_recovery(&local);
        for (u32 i = 0; i < 2; i++) arena_destroy(local.scratch[i]);
    }
    passed("recovery restores zero, one and two pre-existing scratch arenas");
}

static __attribute__((noinline)) void check_pool_transaction(Pool *p) {
    volatile usize slots = p->slots->used, gens = p->gens->used, limit = p->gens->limit;
    volatile u32 count = p->count, free_head = p->free;
    Recover r;
    p->slots->recover = p->gens->recover = &r;
    p->gens->limit = p->gens->used;
    if (!recover_save(&r)) {
        pool_alloc(p);
        die("pool allocation should have recovered");
    }
    CHECK(p->count == count && p->free == free_head);
    CHECK(p->slots->used == slots && p->gens->used == gens);
    p->gens->limit = limit;
    p->slots->recover = p->gens->recover = 0;
}

static void check_pool(void) {
    Pool p;
    CHECK(pool_create(&p, 32, 16, 4096));
    CHECK(!pool_get(&p, (Handle){0, 0}));
    CHECK(!pool_get(&p, (Handle){0xffffffffu, 1}));
    Handle a = pool_alloc(&p);
    *(u64 *)pool_get(&p, a) = 93;
    CHECK(!pool_get(&p, (Handle){a.index, a.gen + 1}));
    pool_free(&p, a);
    CHECK(!pool_get(&p, a));
    Handle b = pool_alloc(&p);
    CHECK(b.index == a.index && b.gen != a.gen);
    check_pool_transaction(&p);
    Handle c = pool_alloc(&p);
    CHECK(c.index == 2 && pool_get(&p, c));
    u32 *gens = (u32 *)((u8 *)p.gens + ARENA_HEADER);
    gens[c.index] = 0xfffffffdu;
    pool_free(&p, (Handle){c.index, 0xfffffffdu});
    Handle d = pool_alloc(&p);
    CHECK(d.index != c.index && !pool_get(&p, c));
    pool_destroy(&p);
    CHECK(pool_create(&p, (u32)VM_GRANULE, VM_GRANULE, 4));
    CHECK(!((usize)pool_get(&p, pool_alloc(&p)) & (VM_GRANULE - 1)));
    pool_destroy(&p);
    passed("pool stale handles, generation retirement and transactional budget failure");
}

static __attribute__((noinline)) void check_heap_transaction(Heap *h) {
    volatile usize used = h->used, limit = h->limit;
    volatile u32 count = h->cls[heap_class(33)].count;
    Recover r;
    h->recover = &r;
    h->limit = h->used + 32;
    if (!recover_save(&r)) {
        heap_alloc(h, 33);
        die("heap allocation should have recovered");
    }
    CHECK(h->used == used && h->cls[heap_class(33)].count == count);
    h->limit = limit;
    h->recover = 0;
}

static void check_heap(void) {
    for (usize size = 1; size <= HEAP_SMALL_MAX; size++) {
        u32 c = heap_class(size);
        usize cs = heap_class_size(c);
        u16 code = heap_size_code(c, size);
        CHECK(cs >= size && (!c || heap_class_size(c - 1) < size));
        CHECK(code && code <= 32768 && cs - code + 1 == size);
    }
    Heap *h = heap_create(32, 64 * MiB), *other = heap_create(32, 0);
    CHECK(h && other);
    u8 *p = heap_alloc(h, 17);
    CHECK(heap_owns(h, p, 17) && !heap_owns(h, p, 18));
    CHECK(!heap_owns(h, p + 1, 17) && !heap_owns(h, 0, 17));
    CHECK(!heap_owns(h, p, 0) && !heap_owns(other, p, 17));
    CHECK(heap_resize(h, p, 17, 18) == p);
    CHECK(!heap_owns(h, p, 17) && heap_owns(h, p, 18));
    heap_free(h, p, 18);
    CHECK(!heap_owns(h, p, 18));
    check_heap_transaction(h);
    for (u32 c = 0; c < HEAP_CLASSES; c++) {
        usize size = heap_class_size(c);
        u8 *a = heap_alloc(h, size), *neighbour = heap_alloc(h, size);
        for (usize i = 0; i < size; i++) a[i] = pattern(i);
        memset(neighbour, 0x93, size);
        a = heap_resize(h, a, size, size + 1);
        for (usize i = 0; i < size; i++) CHECK(a[i] == pattern(i) && neighbour[i] == 0x93);
        a = heap_resize(h, a, size + 1, size);
        for (usize i = 0; i < size; i++) CHECK(a[i] == pattern(i));
        heap_free(h, a, size);
        heap_free(h, neighbour, size);
    }
    void *foreign = vm_reserve(8 * VM_GRANULE);
    CHECK(foreign && !heap_owns(h, foreign, HEAP_SMALL_MAX + 1));
    void *objects[128];
    for (usize i = 0; i < 128; i++) objects[i] = heap_alloc(h, HEAP_SMALL_MAX + 1 + i * 31);
    bool live[128];
    memset(live, 1, sizeof live);
    for (usize n = 0; n < 128; n++) {
        usize i = (n * 73) % 128;
        CHECK(!heap_owns(other, objects[i], HEAP_SMALL_MAX + 1 + i * 31));
        CHECK(!heap_owns(h, objects[i], HEAP_SMALL_MAX + 2 + i * 31));
        heap_free(h, objects[i], HEAP_SMALL_MAX + 1 + i * 31);
        live[i] = false;
        for (usize j = 0; j < 128; j++)
            CHECK(heap_owns(h, objects[j], HEAP_SMALL_MAX + 1 + j * 31) == live[j]);
    }
    CHECK(h->used == 0 && h->large_count == 0 && h->large_cap >= 256);
    vm_release(foreign, 8 * VM_GRANULE);
    heap_destroy(other);
    heap_destroy(h);
    passed("heap exact sizes, all class transitions, foreign pointers and registry deletion");
}

typedef struct Visit {
    u32 *seen;
    u64 *output;
    WorkerCount *workers;
    u64 *thread_ids;
} Visit;

static bool visit(void *arg, usize begin, usize end, Ctx *c) {
    Visit *v = arg;
    CHECK(c->worker < executor_width());
    u64 expected = 0, tid = platform_thread_id();
    if (!cas(&v->thread_ids[c->worker], &expected, tid)) CHECK(expected == tid);
    v->workers[c->worker].items += end - begin;
    for (usize i = begin; i < end; i++) {
        fetch_add(&v->seen[i], 1);
        v->output[i] = compute(i, 3);
    }
    return true;
}

typedef struct Nested { u64 *output; usize outer; } Nested;
static bool inner(void *arg, usize begin, usize end, Ctx *c) {
    Nested *n = arg;
    Scratch temp = scratch_begin(c, 0);
    u64 *x = new(temp.arena, u64);
    for (usize i = begin; i < end; i++) {
        *x = mix(n->outer * 4096 + i);
        n->output[n->outer * 4096 + i] = *x;
    }
    scratch_end(temp);
    return true;
}
static bool outer(void *arg, usize begin, usize end, Ctx *c) {
    for (usize i = begin; i < end; i++) {
        Nested n = {arg, i};
        CHECK(par_for(c, 4096, 97, inner, &n));
    }
    return true;
}
static bool stop(void *arg, usize begin, usize end, Ctx *c) {
    (void)arg; (void)end; (void)c;
    return begin != 0;
}

static void check_parallel(Ctx *c, usize jobs) {
    Arena *a = arena_create(32 * MiB, 0);
    CHECK(a);
    usize n = 262144;
    Visit v = {new_array(a, u32, n), new_array(a, u64, n),
               new_array(a, WorkerCount, WORKERS_MAX), new_array(a, u64, WORKERS_MAX)};
    Scratch before = scratch_begin(c, 0);
    arena_alloc(before.arena, 113, 16);
    usize mark = before.arena->used;
    CHECK(par_for(c, n, 97, visit, &v));
    CHECK(c->worker == 0 && c->scratch[0] == before.arena && before.arena->used == mark);
    for (usize i = 0; i < n; i++) CHECK(v.seen[i] == 1 && v.output[i] == compute(i, 3));
    u64 total = 0;
    for (u32 i = 0; i < executor_width(); i++) total += v.workers[i].items;
    CHECK(total == n);
    if (executor_requested_width() > 1 && executor_width() == 1)
        die("parallel validation unavailable: no helper thread could be started");
    if (executor_width() > 1 && active_workers(v.workers) < 2)
        die("parallel validation unavailable: fewer than two threads participated");
    for (u32 i = 0; i < executor_width(); i++)
        for (u32 j = 0; j < i; j++)
            CHECK(!v.thread_ids[i] || v.thread_ids[i] != v.thread_ids[j]);
    memset(v.seen, 0, n * sizeof *v.seen);
    for (usize j = 0; j < jobs; j++) CHECK(par_for(c, 64, 1, visit, &v));
    for (usize i = 0; i < 64; i++) CHECK(v.seen[i] == jobs);
    CHECK(!par_for(c, n, 1, stop, 0));
    CHECK(par_for(c, 64, 1, outer, v.output));
    for (usize i = 0; i < 64 * 4096; i++) CHECK(v.output[i] == mix(i));
    scratch_end(before);
    arena_destroy(a);
    passed("exact-once visits, worker participation, repeated jobs, nesting and early stop");
}

typedef struct Record { u64 tag, value; u32 acquired; bool produced, mapped; } Record;
typedef struct StreamCheck {
    usize total, next, attempts, cleaned, sunk, released, transferred;
    u32 mode, caller_worker;
    bool caller_only;
} StreamCheck;

static i32 check_source(void *arg, Item *out, Arena *a) {
    StreamCheck *s = arg;
    CHECK(!out->data && !out->len && !out->tag);
    s->attempts++;
    Record *r = new(a, Record);
    r->tag = s->next;
    r->acquired = 1;
    *out = (Item){r, sizeof *r, s->next};
    if (s->mode == 3 && s->next == 7) return -13;
    if (s->next == s->total) return 0;
    r->produced = true;
    s->next++;
    return 1;
}

static bool nested_map(void *arg, usize begin, usize end, Ctx *c) {
    Item *item = arg;
    u64 *output = item->data;
    Scratch temp = scratch_begin(c, 0);
    (void)new(temp.arena, u64);
    for (usize i = begin; i < end; i++) output[i] = mix(item->tag * 8 + i);
    scratch_end(temp);
    return true;
}

static i32 check_map(void *arg, Item *item, Arena *a, Ctx *c) {
    StreamCheck *s = arg;
    if (s->caller_only) CHECK(c->worker == s->caller_worker);
    Record *r = item->data;
    CHECK(r->produced && !r->mapped && r->tag == item->tag);
    if (s->mode == 9 && item->tag % 97 == 0) sleep_ns(20000);
    r->mapped = true;
    r->acquired++;
    Scratch first = scratch_begin(c, 0);
    arena_alloc(first.arena, 137, 16);
    Scratch second = scratch_begin(c, first.arena);
    arena_alloc(second.arena, 271, 16);
    if (s->mode == 6) {
        Item nested = {new_array(a, u64, 8), 8, item->tag};
        CHECK(par_for(c, 8, 1, nested_map, &nested));
        for (usize i = 0; i < 8; i++) r->value += ((u64 *)nested.data)[i];
    } else r->value = mix(item->tag);
    if ((s->mode == 2 || s->mode == 6) && item->tag == 5)
        arena_alloc(a, a->limit, 8);
    scratch_end(second);
    scratch_end(first);
    if (s->mode == 1 && item->tag == 5) return -11;
    if (s->mode == 1 && item->tag == 9) return -12;
    return 0;
}

static i32 check_sink(void *arg, Item *item) {
    StreamCheck *s = arg;
    Record *r = item->data;
    CHECK(item->tag == s->sunk && r->mapped);
    u64 expected = 0;
    if (s->mode == 6)
        for (usize i = 0; i < 8; i++) expected += mix(item->tag * 8 + i);
    else expected = mix(item->tag);
    CHECK(r->value == expected);
    s->sunk++;
    if (s->mode == 7) { s->transferred += r->acquired; r->acquired = 0; }
    if (s->mode == 4 && s->sunk == 3) return 1;
    if (s->mode == 5 && s->sunk == 3) return -14;
    return 0;
}

static void check_cleanup(void *arg, Item *item) {
    StreamCheck *s = arg;
    Record *r = item->data;
    CHECK(r && r->tag == item->tag && (!r->produced || r->mapped));
    s->released += r->acquired;
    r->acquired = 0;
    s->cleaned++;
}

static void check_streams(Ctx *c, usize count) {
    static const u32 windows[] = {1, 2, 4, 8, 0};
    for (usize wi = 0; wi < sizeof windows / sizeof *windows; wi++)
        for (u32 mode = 0; mode <= 9; mode++) {
            u32 window = windows[wi];
#ifdef RT_STRESS
            Out progress = {0};
            out_text(&progress, "Checking stream window=");
            out_u64(&progress, window);
            out_text(&progress, ", mode=");
            out_u64(&progress, mode);
            out_char(&progress, '\n');
            out_flush(&progress, 1);
#endif
            if (mode == 9) sleep_ns(2000000);
            StreamCheck s = {.total = mode == 8 ? 0 : mode == 9 ? 1027 : count + 3, .mode = mode,
                             .caller_worker = c->worker, .caller_only = window == 1};
            Stream st = {.source = check_source, .map = check_map, .sink = check_sink,
                         .source_arg = &s, .map_arg = &s, .sink_arg = &s, .window = window,
                         .item_reserve = 4 * MiB, .item_limit = 1024,
                         .cleanup = check_cleanup, .cleanup_arg = &s};
            ScratchMarks marks = scratch_marks(c);
            i32 result = par_stream(c, &st);
            usize delivered = s.total;
            i32 expected = 0;
            if (mode == 1) { expected = -11; delivered = 5; }
            if (mode == 2 || mode == 6) { expected = STREAM_NO_MEMORY; delivered = 5; }
            if (mode == 3) { expected = -13; delivered = 7; }
            if (mode == 4) { expected = 1; delivered = 3; }
            if (mode == 5) { expected = -14; delivered = 3; }
            CHECK(result == expected && s.sunk == delivered);
            CHECK(s.cleaned == s.attempts && s.released + s.transferred == s.attempts + s.next);
            ScratchMarks after = scratch_marks(c);
            for (u32 i = 0; i < 2; i++) CHECK(after.mark[i] == marks.mark[i]);
        }
    passed("ordered streams, partial prefixes, errors, recovery, nested maps and resource cleanup");
}

static _Noreturn void fatal_case(const char *name) {
    Arena *a = arena_create(VM_GRANULE, 0);
    CHECK(a);
    if (text_equal(name, "align-zero")) arena_alloc(a, 1, 0);
    else if (text_equal(name, "align-three")) arena_alloc(a, 1, 3);
    else if (text_equal(name, "align-large")) arena_alloc(a, 1, 2 * VM_GRANULE);
    else if (text_equal(name, "bad-mark")) arena_rewind(a, a->used + 1);
    else if (text_equal(name, "array-overflow")) arena_alloc_array(a, USIZE_MAX, 2, 1);
    else if (text_equal(name, "guard")) *(volatile u8 *)((u8 *)a + a->reserved) = 1;
    else if (text_equal(name, "reserved") || text_equal(name, "decommitted")) {
        u8 *p = vm_reserve(VM_GRANULE);
        CHECK(p);
        if (text_equal(name, "decommitted")) {
            CHECK(vm_commit(p, VM_GRANULE));
            vm_decommit(p, VM_GRANULE);
        }
        *(volatile u8 *)p = 1;
    } else if (text_equal(name, "pool-double")) {
        Pool p;
        CHECK(pool_create(&p, 16, 16, 16));
        Handle h = pool_alloc(&p);
        pool_free(&p, h);
        pool_free(&p, h);
    } else {
        Heap *h = heap_create(32, 0);
        CHECK(h);
        if (text_equal(name, "heap-size")) heap_free(h, heap_alloc(h, 17), 18);
        else if (text_equal(name, "heap-double")) {
            void *p = heap_alloc(h, 17);
            heap_free(h, p, 17);
            heap_free(h, p, 17);
        } else if (text_equal(name, "large-size")) heap_free(h, heap_alloc(h, 300000), 300001);
        else if (text_equal(name, "large-double")) {
            void *p = heap_alloc(h, 300000);
            heap_free(h, p, 300000);
            heap_free(h, p, 300000);
        } else if (text_equal(name, "foreign-large")) {
            void *p = vm_reserve(8 * VM_GRANULE);
            CHECK(p);
            heap_free(h, p, 300000);
        } else if (text_equal(name, "resize-same"))
            heap_resize(h, (u8 *)heap_alloc(h, 17) + 1, 17, 18);
        else if (text_equal(name, "resize-before-copy"))
            heap_resize(h, (void *)VM_GRANULE, 17, 64);
        else {
            write_all(2, "unknown fatal test\n", 19);
            process_exit(98);
        }
    }
    write_all(2, "fatal test unexpectedly returned\n", 33);
    process_exit(99);
}

int tool_main(Ctx *c, int argc, char **argv) {
    if (argc == 3 && text_equal(argv[1], "--fatal")) fatal_case(argv[2]);
    if (argc == 3 && text_equal(argv[1], "--width")) {
        CHECK(executor_requested_width() == parse_size(argv[2], "invalid width"));
        return 0;
    }
    usize jobs = 2000, items = 4096;
    if (argc == 3) {
        jobs = parse_size(argv[1], "invalid job count");
        items = parse_size(argv[2], "invalid item count");
    } else if (argc != 1) die("usage: runtime_check [jobs items] | --fatal case | --width n");
    CHECK(jobs >= 1 && jobs <= 1000000 && items >= 32 && items <= 1000000);
    check_primitives();
    check_vm_arena();
    check_recovery();
    check_pool();
    check_heap();
    check_parallel(c, jobs);
    check_streams(c, items);
    passed("all runtime checks");
    return 0;
}
