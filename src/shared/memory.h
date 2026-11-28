#ifndef GREENFIELD_MEMORY_H
#define GREENFIELD_MEMORY_H
#include "base.h"

void *vm_reserve(usize size);
bool vm_commit(void *p, usize size);
void vm_decommit(void *p, usize size);
void vm_release(void *p, usize size);
void vm_advise_huge(void *p, usize size);

typedef struct Recover { u64 reg[32]; } Recover;
__attribute__((returns_twice)) int recover_save(Recover *r);
_Noreturn void recover_jump(Recover *r);

struct Arena {
    usize used, committed, reserved, limit, peak, keep;
    Recover *recover;
    usize _pad;
};
#define ARENA_HEADER ((usize)64)
#ifdef GREENFIELD_GUEST
#define SCRATCH_RESERVE (64 * MiB)
#else
#define SCRATCH_RESERVE (16 * GiB)
#endif
_Static_assert(sizeof(Arena) == ARENA_HEADER, "arena header");

Arena *arena_create(usize reserve, usize limit);
void *arena_alloc(Arena *a, usize size, usize align);
void *arena_alloc_array(Arena *a, usize count, usize size, usize align);
void *arena_alloc_array_zero(Arena *a, usize count, usize size, usize align);
void *arena_extend(Arena *a, void *p, usize old_size, usize new_size, usize align);
usize arena_mark(Arena *a);
void arena_rewind(Arena *a, usize mark);
void arena_reset(Arena *a);
void arena_destroy(Arena *a);
_Noreturn void arena_fail(Arena *a);

#define new(a, T) ((T *)arena_alloc_array_zero((a), 1, sizeof(T), _Alignof(T)))
#define new_array(a, T, n) ((T *)arena_alloc_array_zero((a), (n), sizeof(T), _Alignof(T)))

typedef struct Scratch { Arena *arena; usize mark; } Scratch;
typedef struct ScratchMarks { usize mark[2]; } ScratchMarks;
Scratch scratch_begin(Ctx *c, Arena *dest);
void scratch_end(Scratch s);
ScratchMarks scratch_marks(Ctx *c);
void scratch_restore(Ctx *c, ScratchMarks marks);

typedef struct Pool {
    Arena *slots, *gens;
    u32 slot_size, count, free;
    usize first;
} Pool;
typedef struct Handle { u32 index, gen; } Handle;
bool pool_create(Pool *p, u32 slot_size, usize align, u32 capacity);
Handle pool_alloc(Pool *p);
void *pool_get(Pool *p, Handle h);
void pool_free(Pool *p, Handle h);
void pool_destroy(Pool *p);

#define HEAP_CLASSES 52u
#define HEAP_SMALL_MAX (256 * KiB)
typedef struct HeapClass {
    u32 count, free;
    usize committed;
    u16 *size_code;
    usize meta_committed;
} HeapClass;
typedef struct HeapLarge { void *base; usize requested, reserved; } HeapLarge;
typedef struct Heap {
    usize used, limit, reserved;
    Recover *recover;
    u32 span_log2;
    HeapClass cls[HEAP_CLASSES];
    HeapLarge *large;
    usize large_count, large_cap, large_reserved;
} Heap;

u32 heap_class(usize size);
usize heap_class_size(u32 c);
u16 heap_size_code(u32 c, usize size);
Heap *heap_create(u32 span_log2, usize limit);
void *heap_alloc(Heap *h, usize size);
bool heap_owns(Heap *h, const void *p, usize size);
void heap_free(Heap *h, void *p, usize size);
void *heap_resize(Heap *h, void *p, usize old_size, usize new_size);
void heap_destroy(Heap *h);
usize heap_metadata_committed(const Heap *h);
usize heap_data_committed(const Heap *h);

#endif
