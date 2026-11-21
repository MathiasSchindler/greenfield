# 2. Memory by lifetime

[Previous](01-first-program.md) | [Tutorial home](README.md) |
[Next: Recovery](03-recovery.md)

Read [memory.h](../../src/shared/memory.h) alongside the complete
[memory example](examples/memory.c).

## Choose the owner before the allocator

| Lifetime | Starting point | Reclamation |
| --- | --- | --- |
| Small local value or job descriptor | Stack | Return, after any parallel call finishes |
| Whole request, document or processing phase | `Arena` | Rewind, reset or destroy the owner |
| Temporary work inside a function | `Scratch` from that thread's `Ctx` | `scratch_end` |
| Fixed-size objects with independent lifetimes | `Pool` and `Handle` | `pool_free` |
| Variable-size objects with unrelated lifetimes | `Heap` | Exact-size `heap_free` |

Prefer the first suitable row, not a heap for every object. None of these
allocators is implicitly synchronized for concurrent mutation.

## Reserve address space, commit pages as needed

In the example:

```c
Arena *dest = arena_create(2 * MiB, MiB);
if (!dest) die("tutorial memory: destination reservation failed");
```

The reservation is address space, not 2 MiB of immediately resident payload.
The arena commits on demand, in `VM_GRANULE` units of 64 KiB, and includes
an inaccessible trailing guard. The nonzero limit bounds its used extent,
including the 64-byte header and alignment padding. A limit is therefore
not a promise of that many payload bytes.

Reservations must satisfy the API's size/granularity requirements.
`arena_create` returns zero if valid construction cannot reserve/commit;
invalid arguments are fatal. A zero limit selects the reservation size.

Allocate with types:

```c
Record *records = new_array(dest, Record, count);
```

`new` and `new_array` are project C macros, not C++ operators. They perform
checked size arithmetic, select `_Alignof(T)` and zero the allocation.
Raw `arena_alloc` does not promise zeroed reused memory. Do not first
multiply an untrusted count yourself and lose the overflow check.

Individual arena objects are not freed. A mark records the cursor;
rewinding invalidates everything allocated after it. Reset invalidates all
payload objects and may trim retained committed memory. Destroy releases the
whole reservation. None of these operations runs application destructors.

## Return into the caller's destination; keep temporary work in scratch

The example's helper has this signature:

```c
static Record *make_records(Ctx *c, Arena *dest,
                            const u64 *input, usize count);
```

Its steps are:

1. Call `scratch_begin(c, dest)`.
2. Allocate temporary staging from `temp.arena`.
3. Allocate the returned records from `dest`.
4. Call `scratch_end(temp)`, then return the destination pointer.

The records remain valid until the caller rewinds/resets/destroys `dest`.
The staging pointer does **not** remain valid after `scratch_end`.
The staging pass deliberately makes the two lifetimes visible; a real
straight-line doubling operation can write directly into the destination.

Passing the real destination to `scratch_begin` matters. Each thread has two
lazy scratch arenas; the helper chooses one different from its destination.
This also works when a caller uses its own scratch arena as a nested callee's
destination. Passing `0` carelessly can select the very arena holding the
result and rewind it before return.

Always pair scratch scopes, including early-return paths. `scratch_end`
rewinds; it does not destroy the context-owned arena. Scratch is local to
the executing thread, not a global temporary allocator.

## Pools: keep handles, resolve pointers for current use

The example constructs four slots:

```c
Pool nodes = {0};
if (!pool_create(&nodes, sizeof(Node), _Alignof(Node), 4))
    die("tutorial memory: pool reservation failed");
Handle old = pool_alloc(&nodes);
Node *node = pool_get(&nodes, old);
if (!node) die("tutorial memory: missing live node");
```

Slot zero is reserved, so this capacity permits three live objects.
Slot size must be at least four bytes and a multiple of the required
alignment (at least four). Initialize an object's fields yourself.

After `pool_free`, the raw pointer is invalid for application use.
Reusing a slot changes its generation; `pool_get` rejects a stale handle.
The runnable example checks this after a new allocation.
A handle is meaningful only with its original pool: it is not a globally
unique or authenticated object identity. Destroy the pool when its owner ends.

## Sized heaps: retain the exact requested size

For variable-size objects:

```c
u8 *bytes = heap_alloc(heap, 24);
bytes[0] = 42;
bytes = heap_resize(heap, bytes, 24, 80);
heap_free(heap, bytes, 80);
```

The matching constructor is `heap_create(32, MiB)` in the example.
The first parameter selects a 2^32-byte region per size class, **not**
a 32-byte allocation. Even this minimum span reserves more than 200 GiB
of sparse virtual space plus metadata; it does not commit that much RAM.
This is another reason to use arenas for phase-shaped data instead.

The heap limit counts live requested payload bytes, not all committed
metadata or address space. A moving resize allocates before freeing the
old block, so its temporary budget can exceed its final live size.
Heap allocations and newly grown bytes are not promised zeroed.
Resizing can move a block; update aliases appropriately.

Free with the exact current requested size, not the class size, old size
or an inferred usable size. Interior/foreign pointers and double frees are
errors. These calls are not libc-compatible: zero-sized allocation/resize
or `heap_free(heap, 0, 0)` is not a substitute for their documented contracts.

Constructors return zero/false for resource failure. Allocation operations
do not return null on exhaustion: they recover through the allocator's
installed boundary or terminate. The next lesson makes this distinction
practical.

## Across threads

Allocate shared output before publishing a job. Workers can write disjoint
objects without mutating their allocator. Do not let several callbacks call
`new_array` on one shared arena just because their returned pointers would
have been different.

For ownership transfer, quiesce the old owner, clear any recovery pointer and
give the new owner exclusive access. A pool has two backing arenas whose
recovery policies must agree. Never carry a stack recovery frame to another
thread. Prefer simple phase ownership over introducing allocator locks.
