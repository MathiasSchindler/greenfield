#include "memory.h"
#include "diagnostics.h"

static bool arena_grow(Arena *a, usize end) {
    if (end > a->limit) return false;
    if (end <= a->committed) return true;
    usize want, step = a->committed < MiB ? VM_GRANULE : 2 * MiB;
    if (!round_size(end, step, &want)) return false;
    want = min_size(want, a->reserved);
    usize old = a->committed;
    if (!vm_commit((u8 *)a + old, want - old)) return false;
    a->committed = want;
    if (want >= 8 * MiB) vm_advise_huge((u8 *)a + old, want - old);
    return true;
}

_Noreturn void arena_fail(Arena *a) {
    DIAG_COUNT(DC_ALLOC_FAIL, a, 0);
    if (a->recover) recover_jump(a->recover);
    die("arena exhausted (budget, address space or commit; check RLIMIT_AS)");
}

static void arena_prepare(Arena *a, usize end) {
    if (!arena_grow(a, end)) arena_fail(a);
}

Arena *arena_create(usize reserve, usize limit) {
    if (reserve < VM_GRANULE || reserve >= ((usize)1 << 47) ||
        (reserve & (VM_GRANULE - 1)) ||
        (limit && (limit < ARENA_HEADER || limit > reserve)))
        die("arena_create: invalid reservation or limit");
    Arena *a = vm_reserve(reserve + VM_GRANULE);
    if (!a) return 0;
    if (!vm_commit(a, VM_GRANULE)) {
        vm_release(a, reserve + VM_GRANULE);
        return 0;
    }
    a->used = ARENA_HEADER;
    a->committed = VM_GRANULE;
    a->reserved = reserve;
    a->limit = limit ? limit : reserve;
    return a;
}

void *arena_alloc(Arena *a, usize size, usize align) {
    if (!power_of_two(align) || align > VM_GRANULE) die("arena_alloc: bad alignment");
    usize start, end;
    if (!round_size(a->used, align, &start) ||
        __builtin_add_overflow(start, size, &end)) arena_fail(a);
    arena_prepare(a, end);
    a->used = end;
    DIAG_COUNT(DC_ARENA_ALLOC, a, size);
    return (u8 *)a + start;
}

void *arena_alloc_array(Arena *a, usize count, usize size, usize align) {
    usize bytes;
    if (__builtin_mul_overflow(count, size, &bytes)) arena_fail(a);
    return arena_alloc(a, bytes, align);
}

void *arena_alloc_array_zero(Arena *a, usize count, usize size, usize align) {
    usize bytes;
    if (__builtin_mul_overflow(count, size, &bytes)) arena_fail(a);
    void *p = arena_alloc(a, bytes, align);
    memset(p, 0, bytes);
    return p;
}

void *arena_extend(Arena *a, void *p, usize old_size, usize new_size, usize align) {
    usize offset = (usize)p - (usize)a;
    if (!power_of_two(align) || align > VM_GRANULE ||
        ((usize)p & (align - 1)) || offset < ARENA_HEADER ||
        offset > a->used || old_size > a->used - offset || new_size < old_size)
        die("arena_extend: invalid block, alignment or size");
    if (offset + old_size == a->used) {
        usize end;
        if (__builtin_add_overflow(offset, new_size, &end)) arena_fail(a);
        arena_prepare(a, end);
        a->used = end;
        return p;
    }
    void *q = arena_alloc(a, new_size, align);
    memcpy(q, p, old_size);
    return q;
}

usize arena_mark(Arena *a) { return a->used; }

void arena_rewind(Arena *a, usize mark) {
    if (mark < ARENA_HEADER || mark > a->used) die("arena_rewind: bad mark");
    a->peak = max_size(a->peak, a->used);
#ifdef RT_DEBUG
    memset((u8 *)a + mark, 0xdd, a->used - mark);
#endif
    a->used = mark;
}

void arena_reset(Arena *a) {
    DIAG_COUNT(DC_ARENA_RESET, a, a->used - ARENA_HEADER);
    a->peak = max_size(a->peak, a->used);
    usize keep;
    if (!round_size(max_size(a->peak, a->keep), VM_GRANULE, &keep))
        die("arena_reset: corrupt peak");
    if (a->committed > keep) {
        vm_decommit((u8 *)a + keep, a->committed - keep);
        a->committed = keep;
    }
#ifdef RT_DEBUG
    memset((u8 *)a + ARENA_HEADER, 0xdd, keep - ARENA_HEADER);
#endif
    a->keep = a->peak;
    a->peak = 0;
    a->used = ARENA_HEADER;
}

void arena_destroy(Arena *a) { vm_release(a, a->reserved + VM_GRANULE); }

Scratch scratch_begin(Ctx *c, Arena *dest) {
    u32 i = c->scratch[0] && c->scratch[0] == dest;
    if (!c->scratch[i]) {
        c->scratch[i] = arena_create(SCRATCH_RESERVE, 0);
        if (!c->scratch[i]) die("scratch reservation failed (check RLIMIT_AS)");
    }
    return (Scratch){c->scratch[i], arena_mark(c->scratch[i])};
}

void scratch_end(Scratch s) { arena_rewind(s.arena, s.mark); }

ScratchMarks scratch_marks(Ctx *c) {
    ScratchMarks s;
    for (u32 i = 0; i < 2; i++)
        s.mark[i] = c->scratch[i] ? arena_mark(c->scratch[i]) : ARENA_HEADER;
    return s;
}

void scratch_restore(Ctx *c, ScratchMarks s) {
    for (u32 i = 0; i < 2; i++)
        if (c->scratch[i]) arena_rewind(c->scratch[i], s.mark[i]);
}

static u32 *pool_generations(Pool *p) { return (u32 *)((u8 *)p->gens + ARENA_HEADER); }
static void *pool_slot(Pool *p, u32 i) {
    return (u8 *)p->slots + p->first + (usize)i * p->slot_size;
}

bool pool_create(Pool *p, u32 slot_size, usize align, u32 capacity) {
    if (!power_of_two(align) || align > VM_GRANULE || slot_size < 4 ||
        slot_size % max_size(align, 4) || capacity < 2)
        die("pool_create: invalid slot size, alignment or capacity");
    usize first;
    if (!round_size(ARENA_HEADER, max_size(align, 4), &first))
        die("pool_create: invalid slot alignment");
    usize slot_bytes = first + (usize)slot_size * capacity;
    usize gen_bytes = ARENA_HEADER + (usize)sizeof(u32) * capacity;
    usize slots_reserve, gens_reserve;
    if (!round_size(slot_bytes, VM_GRANULE, &slots_reserve) ||
        !round_size(gen_bytes, VM_GRANULE, &gens_reserve) ||
        slots_reserve >= ((usize)1 << 47))
        die("pool_create: reservation too large");
    *p = (Pool){0};
    p->slots = arena_create(slots_reserve, slot_bytes);
    if (!p->slots) return false;
    p->gens = arena_create(gens_reserve, gen_bytes);
    if (!p->gens || !arena_grow(p->slots, first + slot_size)) {
        if (p->gens) arena_destroy(p->gens);
        arena_destroy(p->slots);
        *p = (Pool){0};
        return false;
    }
    p->slot_size = slot_size;
    p->count = 1;
    p->first = first;
    p->slots->used = first + slot_size;
    p->gens->used += sizeof(u32);
    return true;
}

void *pool_get(Pool *p, Handle h) {
    if (!h.index || h.index >= p->count || !(h.gen & 1) ||
        pool_generations(p)[h.index] != h.gen) return 0;
    return pool_slot(p, h.index);
}

Handle pool_alloc(Pool *p) {
    if (p->slots->recover != p->gens->recover) die("pool: mismatched recover points");
    u32 i, *gens = pool_generations(p);
    if (p->free) {
        i = p->free - 1;
        if (!i || i >= p->count || (gens[i] & 1) || gens[i] == 0xfffffffeu)
            die("pool: corrupt free list");
        p->free = *(u32 *)pool_slot(p, i);
    } else {
        usize slot_end, gen_end;
        if (p->count == 0xffffffffu ||
            __builtin_add_overflow(p->slots->used, (usize)p->slot_size, &slot_end) ||
            __builtin_add_overflow(p->gens->used, sizeof(u32), &gen_end) ||
            slot_end > p->slots->limit || gen_end > p->gens->limit)
            arena_fail(p->slots);
        arena_prepare(p->slots, slot_end);
        arena_prepare(p->gens, gen_end);
        i = p->count;
        gens[i] = 0;
        p->slots->used = slot_end;
        p->gens->used = gen_end;
        p->count = i + 1;
    }
    DIAG_COUNT(DC_POOL_ALLOC, p->slots, p->slot_size);
    return (Handle){i, ++gens[i]};
}

void pool_free(Pool *p, Handle h) {
    void *slot = pool_get(p, h);
    if (!slot) die("pool_free: invalid handle");
    DIAG_COUNT(DC_POOL_FREE, p->slots, p->slot_size);
    u32 *gens = pool_generations(p);
    if (++gens[h.index] == 0xfffffffeu) return;
    *(u32 *)slot = p->free;
    p->free = h.index + 1;
}

void pool_destroy(Pool *p) {
    arena_destroy(p->slots);
    arena_destroy(p->gens);
    *p = (Pool){0};
}

u32 heap_class(usize size) {
    if (!size || size > HEAP_SMALL_MAX) die("heap_class: invalid size");
    if (size <= 128) return (u32)((size + 15) >> 4) - 1;
    u32 e = 63 - (u32)__builtin_clzll((u64)size - 1);
    u32 j = (u32)((size - 1) >> (e - 2)) & 3;
    return 8 + (e - 7) * 4 + j;
}

usize heap_class_size(u32 c) {
    if (c >= HEAP_CLASSES) die("heap_class_size: invalid class");
    if (c < 8) return (usize)(c + 1) << 4;
    u32 e = 7 + (c - 8) / 4, j = (c - 8) % 4;
    return (usize)(5 + j) << (e - 2);
}

u16 heap_size_code(u32 c, usize size) {
    if (heap_class(size) != c) die("heap_size_code: wrong class");
    return (u16)(heap_class_size(c) - size + 1);
}

static usize class_capacity(Heap *h, u32 c) {
    return min_size(((usize)1 << h->span_log2) / heap_class_size(c), 0xffffffffu);
}

static u8 *region(Heap *h, u32 c) {
    return (u8 *)h + VM_GRANULE + ((usize)c << h->span_log2);
}

Heap *heap_create(u32 span_log2, usize limit) {
    if (span_log2 < 32 || span_log2 > 36) die("heap_create: invalid span");
    usize size = VM_GRANULE + ((usize)HEAP_CLASSES << span_log2);
    usize meta_size[HEAP_CLASSES];
    for (u32 c = 0; c < HEAP_CLASSES; c++) {
        usize cap = min_size(((usize)1 << span_log2) / heap_class_size(c), 0xffffffffu);
        if (!round_size(cap * sizeof(u16), VM_GRANULE, &meta_size[c]) ||
            __builtin_add_overflow(size, meta_size[c], &size)) return 0;
    }
    size += VM_GRANULE;
    Heap *h = vm_reserve(size);
    if (!h) return 0;
    if (!vm_commit(h, VM_GRANULE)) { vm_release(h, size); return 0; }
    h->limit = limit ? limit : USIZE_MAX;
    h->reserved = size;
    h->span_log2 = span_log2;
    u8 *meta = region(h, HEAP_CLASSES);
    for (u32 c = 0; c < HEAP_CLASSES; c++) {
        h->cls[c].size_code = (u16 *)meta;
        meta += meta_size[c];
    }
    return h;
}

_Static_assert(sizeof(Heap) <= VM_GRANULE, "heap header fits one granule");

static _Noreturn void heap_fail(Heap *h) {
    DIAG_COUNT(DC_ALLOC_FAIL, h, 0);
    if (h->recover) recover_jump(h->recover);
    die("heap exhausted (budget, address space or commit; check RLIMIT_AS)");
}

static usize large_hash(const void *p, usize cap) {
    u64 x = (usize)p >> 16;
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    return (usize)(x ^ (x >> 31)) & (cap - 1);
}

static void large_insert(HeapLarge *table, usize cap, HeapLarge record) {
    usize i = large_hash(record.base, cap);
    while (table[i].base) i = (i + 1) & (cap - 1);
    table[i] = record;
}

static HeapLarge *large_find(Heap *h, const void *p) {
    if (!h->large_cap) return 0;
    usize i = large_hash(p, h->large_cap);
    while (h->large[i].base) {
        if (h->large[i].base == p) return &h->large[i];
        i = (i + 1) & (h->large_cap - 1);
    }
    return 0;
}

static void large_prepare(Heap *h) {
    if (h->large_count < h->large_cap / 2) return;
    usize cap = 16, bytes, reserve;
    if ((h->large_cap && __builtin_mul_overflow(h->large_cap, (usize)2, &cap)) ||
        __builtin_mul_overflow(cap, sizeof(HeapLarge), &bytes) ||
        !round_size(bytes, VM_GRANULE, &reserve)) heap_fail(h);
    HeapLarge *table = vm_reserve(reserve);
    if (!table) heap_fail(h);
    if (!vm_commit(table, reserve)) { vm_release(table, reserve); heap_fail(h); }
    for (usize i = 0; i < h->large_cap; i++)
        if (h->large[i].base) large_insert(table, cap, h->large[i]);
    HeapLarge *old = h->large;
    usize old_size = h->large_reserved;
    h->large = table;
    h->large_cap = cap;
    h->large_reserved = reserve;
    if (old) vm_release(old, old_size);
}

static void large_remove(Heap *h, HeapLarge *record) {
    usize hole = (usize)(record - h->large), mask = h->large_cap - 1;
    for (usize i = (hole + 1) & mask; h->large[i].base; i = (i + 1) & mask) {
        usize home = large_hash(h->large[i].base, h->large_cap);
        if (((i - home) & mask) >= ((i - hole) & mask)) {
            h->large[hole] = h->large[i];
            hole = i;
        }
    }
    h->large[hole] = (HeapLarge){0};
    h->large_count--;
}

bool heap_owns(Heap *h, const void *p, usize size) {
    if (!p || !size) return false;
    if (size > HEAP_SMALL_MAX) {
        HeapLarge *r = large_find(h, p);
        return r && r->requested == size;
    }
    usize lo = (usize)region(h, 0), addr = (usize)p;
    if (addr < lo) return false;
    usize off = addr - lo;
    u32 c = heap_class(size);
    usize cs = heap_class_size(c);
    if ((off >> h->span_log2) != c) return false;
    off &= ((usize)1 << h->span_log2) - 1;
    if (off % cs || off / cs >= h->cls[c].count) return false;
    return h->cls[c].size_code[off / cs] == heap_size_code(c, size);
}

static void class_prepare(Heap *h, u32 c, usize data_end, usize meta_end) {
    HeapClass *cl = &h->cls[c];
    if (data_end > cl->committed) {
        usize want, step = cl->committed < MiB ? VM_GRANULE : 2 * MiB;
        if (!round_size(data_end, step, &want)) heap_fail(h);
        want = min_size(want, (usize)1 << h->span_log2);
        if (!vm_commit(region(h, c) + cl->committed, want - cl->committed))
            heap_fail(h);
        cl->committed = want;
    }
    if (meta_end > cl->meta_committed) {
        usize want;
        if (!round_size(meta_end, VM_GRANULE, &want)) heap_fail(h);
        if (!vm_commit((u8 *)cl->size_code + cl->meta_committed, want - cl->meta_committed))
            heap_fail(h);
        cl->meta_committed = want;
    }
}

void *heap_alloc(Heap *h, usize size) {
    if (!size) die("heap_alloc: zero size");
    if (size > h->limit - h->used) heap_fail(h);
    if (size > HEAP_SMALL_MAX) {
        usize reserve;
        if (!round_size(size, VM_GRANULE, &reserve)) heap_fail(h);
        large_prepare(h);
        void *p = vm_reserve(reserve);
        if (!p) heap_fail(h);
        if (!vm_commit(p, reserve)) { vm_release(p, reserve); heap_fail(h); }
        large_insert(h->large, h->large_cap, (HeapLarge){p, size, reserve});
        h->large_count++;
        h->used += size;
        DIAG_COUNT(DC_HEAP_ALLOC, h, size);
        return p;
    }
    u32 c = heap_class(size), i;
    HeapClass *cl = &h->cls[c];
    usize cs = heap_class_size(c);
    if (cl->free) {
        i = cl->free - 1;
        if (i >= cl->count || cl->size_code[i]) die("heap: corrupt free list");
        cl->free = *(u32 *)(region(h, c) + (usize)i * cs);
    } else {
        if (cl->count >= class_capacity(h, c)) heap_fail(h);
        i = cl->count;
        class_prepare(h, c, ((usize)i + 1) * cs, ((usize)i + 1) * sizeof(u16));
        cl->count = i + 1;
    }
    cl->size_code[i] = heap_size_code(c, size);
    h->used += size;
    DIAG_COUNT(DC_HEAP_ALLOC, h, size);
    return region(h, c) + (usize)i * cs;
}

void heap_free(Heap *h, void *p, usize size) {
    if (!heap_owns(h, p, size)) die("heap_free: invalid allocation or size");
    if (size > HEAP_SMALL_MAX) {
        HeapLarge *record = large_find(h, p);
        vm_release(record->base, record->reserved);
        large_remove(h, record);
    } else {
        u32 c = heap_class(size);
        HeapClass *cl = &h->cls[c];
        u32 i = (u32)(((usize)p - (usize)region(h, c)) / heap_class_size(c));
#ifdef RT_DEBUG
        memset(p, 0xdd, heap_class_size(c));
#endif
        cl->size_code[i] = 0;
        *(u32 *)p = cl->free;
        cl->free = i + 1;
    }
    h->used -= size;
    DIAG_COUNT(DC_HEAP_FREE, h, size);
}

void *heap_resize(Heap *h, void *p, usize old_size, usize new_size) {
    if (!new_size || !heap_owns(h, p, old_size))
        die("heap_resize: invalid allocation or size");
    if (old_size <= HEAP_SMALL_MAX && new_size <= HEAP_SMALL_MAX &&
        heap_class(old_size) == heap_class(new_size)) {
        if (new_size > old_size && new_size - old_size > h->limit - h->used)
            heap_fail(h);
        u32 c = heap_class(old_size);
        usize i = ((usize)p - (usize)region(h, c)) / heap_class_size(c);
        h->cls[c].size_code[i] = heap_size_code(c, new_size);
        h->used = h->used - old_size + new_size;
        return p;
    }
    void *q = heap_alloc(h, new_size);
    memcpy(q, p, min_size(old_size, new_size));
    heap_free(h, p, old_size);
    return q;
}

void heap_destroy(Heap *h) {
    for (usize i = 0; i < h->large_cap; i++)
        if (h->large[i].base) vm_release(h->large[i].base, h->large[i].reserved);
    if (h->large) vm_release(h->large, h->large_reserved);
    vm_release(h, h->reserved);
}

usize heap_metadata_committed(const Heap *h) {
    usize n = VM_GRANULE + h->large_reserved;
    for (u32 i = 0; i < HEAP_CLASSES; i++) n += h->cls[i].meta_committed;
    return n;
}

usize heap_data_committed(const Heap *h) {
    usize n = 0;
    for (u32 i = 0; i < HEAP_CLASSES; i++) n += h->cls[i].committed;
    for (usize i = 0; i < h->large_cap; i++)
        if (h->large[i].base) n += h->large[i].reserved;
    return n;
}
