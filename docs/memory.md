# MEMORY

## NAME

memory - virtual memory, arenas, pools, the sized heap, and allocation failure

## SCOPE

This document specifies memory management for freestanding C11 programs whose
application and runtime code are statically linked and that talk to the kernel
directly. Project code imports no C library or thread-library functions.
Compiler builtins, attributes and assembly define the platform boundary.
The interface requires these extensions to ISO C11.

Linux executables have no dynamic loader. Windows uses the system PE loader
and imports only the OS boundary listed below, not a C runtime; "statically
linked" does not mean that `ntdll.dll` is incorporated into the executable.
macOS uses `/usr/lib/dyld`, `LC_MAIN` and an ad-hoc code signature. Executables
have no explicit dylib imports or dyld binds. This restriction does not
exclude libSystem or OS-managed thread initialization loaded implicitly by
dyld.

Targets:

| OS | Architectures | Kernel boundary | Platform requirement |
| --- | --- | --- | --- |
| Linux | x86-64, AArch64 | system calls | kernel 6.1; AArch64 kernels with 48-bit virtual addresses |
| macOS | AArch64 | direct system calls; dyld loader boundary above | validated, version-gated kernel ABI |
| Windows | x86-64, AArch64 | `ntdll.dll` exports | Windows 11, Windows Server 2022 |

Hardware baseline: x86-64-v2 (`-march=x86-64-v2`) and ARMv8.1-A
(`-march=armv8.1-a`). Both are chosen so that the compiler emits population
count, bit scan and atomic operations inline and never calls a support library.
Each executable uses one hardware baseline without run-time instruction
dispatch. A higher baseline requires a separate build.

The companion document is [threading](threading.md). It defines `Ctx`, the
per-thread context that carries the scratch arenas used below.

## RULES

- M1. There is no global allocator. No function allocates without being handed
  the allocator object to use.
- M2. There is no `free(pointer)`. Every release operation is either a group
  release (arena), goes through a checked handle (pool), or carries the size
  (heap).
- M3. No allocation has an in-band header. Validation records, where needed,
  live separately and are reached through the owning object and the address.
- M4. Every memory object (arena, pool, heap) has exactly one owning thread at
  a time. The userspace allocator layer contains no locks and no atomic
  operations. The kernel may synchronize mappings and physical page reuse.
- M5. Allocation functions do not return null. Exhaustion is handled once per
  lifetime by the owner of the arena, not at each call site.
- M6. Address space is reserved generously and never moved. Physical memory is
  committed on demand and returned explicitly.
- M7. A process performs no teardown at exit: nothing is reset, destroyed or
  released because the process is about to end. Objects whose lifetime ends
  earlier (a request arena, a stream's item arenas, a large heap object) are
  released when that lifetime ends.
- M8. Alignment is an explicit argument. There is no default alignment.
- M9. Every release operation validates its argument in every build. A release
  that does not match the allocator's own records is a fatal error, never a
  silent corruption.

## KERNEL INTERFACE

| | Linux x86-64 | Linux AArch64 | macOS AArch64 | Windows |
| --- | --- | --- | --- | --- |
| Invocation | `syscall`, number in `rax` | `svc #0`, number in `x8` | `svc #0x80`, number in `x16` | call the `ntdll.dll` export |
| Arguments | `rdi rsi rdx r10 r8 r9` | `x0`–`x5` | `x0`–`x6` (up to seven) | platform C ABI |
| Result | `rax`; −4095…−1 is −errno | `x0`; same | `x0`; carry set means error, `x0` = errno | `NTSTATUS`; negative is failure |
| Clobbered | `rcx`, `r11` | none | `x16`, `x17` | caller-saved registers |

### Stability of the boundary

**Linux.** System call numbers and semantics are a stable public interface.

**macOS loader boundary.** Release-kernel AArch64 executables use
`LC_LOAD_DYLINKER`, `LC_MAIN` and an ad-hoc code signature. Apple's
[Mach-O loader](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/kern/mach_loader.c)
disallows standalone static executables for this architecture outside
development/debug kernels. Absence of explicit dylib imports does not
prevent dyld from implicitly loading libSystem.

**macOS ABI compatibility.** Direct system calls are not a supported
application interface and carry no kernel-boundary compatibility guarantee.
The following requirements apply:

- All system call numbers and private structure layouts live in one table per
  architecture. Nothing else in the code base contains a number.
- The memory layer uses only `mmap`, `mprotect` and `munmap`.
- Thread creation is guarded by a version gate
  and falls back to serial execution, which is always a valid schedule; see
  [threading](threading.md).
- A macOS release, including a beta, is added to the backend's ABI version
  allowlist only after it passes the verification suites of both documents.

The version gate covers the private thread ABI only. Serial fallback does not
establish compatibility for executable startup or the other system calls.

**Windows.** System call numbers change between builds, so the lowest stable
layer is the export table of `ntdll.dll`, which the kernel maps into every
process. The executable imports `ntdll.dll` and nothing else. Some of the
functions used are documented only informally. Each has a documented
`kernel32.dll` equivalent; replacing a call means changing one import and one
wrapper.

### Calls used by this document

| Operation | Linux x86-64 | Linux AArch64 | macOS | Windows |
| --- | --- | --- | --- | --- |
| map | `mmap` 9 | `mmap` 222 | `mmap` 197 | `NtAllocateVirtualMemory` |
| protect | `mprotect` 10 | `mprotect` 226 | `mprotect` 74 | (same call, `MEM_COMMIT`) |
| unmap | `munmap` 11 | `munmap` 215 | `munmap` 73 | `NtFreeVirtualMemory` |
| advise | `madvise` 28 | `madvise` 233 | not used | not used |

Flag values. Linux: `PROT_READ` 1, `PROT_WRITE` 2, `MAP_PRIVATE` 0x02,
`MAP_FIXED` 0x10, `MAP_ANONYMOUS` 0x20, `MAP_NORESERVE` 0x4000,
`MADV_HUGEPAGE` 14, `MADV_POPULATE_WRITE` 23. macOS: `MAP_PRIVATE` 0x02,
`MAP_FIXED` 0x10, `MAP_ANON` 0x1000. Windows: `MEM_COMMIT` 0x1000,
`MEM_RESERVE` 0x2000, `MEM_DECOMMIT` 0x4000, `MEM_RELEASE` 0x8000,
`PAGE_NOACCESS` 0x01, `PAGE_READWRITE` 0x04; the process handle is
`(HANDLE)-1`.

## UNITS

```c
typedef unsigned char u8;   typedef unsigned short u16;
typedef unsigned int u32;   typedef int i32;
typedef unsigned long long u64;  typedef long long i64;
typedef __SIZE_TYPE__ usize;

#define KiB ((usize)1024)
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)
#define VM_GRANULE (64 * KiB)
```

`VM_GRANULE` is the only page-size constant in the system. It is a multiple of
every page size in use (4 KiB, 16 KiB, 64 KiB) and equals the Windows
allocation granularity. Every size passed to the virtual memory layer is a
multiple of `VM_GRANULE`. No code queries the page size at run time.

## LAYER 0: VIRTUAL MEMORY

Four operations. They are the only code that calls the kernel for memory.

```c
void *vm_reserve(usize size);            // VM_GRANULE-aligned; address space only; any access faults
bool  vm_commit(void *p, usize size);    // readable, writable, reads as zero
void  vm_decommit(void *p, usize size);  // physical pages dropped; access faults again
void  vm_release(void *p, usize size);   // exactly one range returned by vm_reserve
```

| | Linux | macOS | Windows |
| --- | --- | --- | --- |
| reserve | `mmap(0, n, PROT_NONE, MAP_PRIVATE\|MAP_ANONYMOUS\|MAP_NORESERVE, -1, 0)` | `mmap(0, n, 0, MAP_PRIVATE\|MAP_ANON, -1, 0)` | `NtAllocateVirtualMemory(-1, &p, 0, &n, MEM_RESERVE, PAGE_NOACCESS)` |
| commit | `mprotect(p, n, PROT_READ\|PROT_WRITE)` | same | `NtAllocateVirtualMemory(-1, &p, 0, &n, MEM_COMMIT, PAGE_READWRITE)` |
| decommit | `mmap(p, n, PROT_NONE, MAP_FIXED\|MAP_PRIVATE\|MAP_ANONYMOUS\|MAP_NORESERVE, -1, 0)` | same with `MAP_ANON` | `NtFreeVirtualMemory(-1, &p, &n, MEM_DECOMMIT)` |
| release | `munmap(p, n)` | `munmap(p, n)` | `NtFreeVirtualMemory(-1, &p, &zero, MEM_RELEASE)` |

Decommit on Linux and macOS replaces the range with a fresh inaccessible
mapping. One call drops the pages, restores faulting and removes the range
from commit accounting.

Constraints:

- `vm_release` covers a whole reservation. Windows cannot release part of one;
  the rule is applied on all systems.
- Every returned reservation is aligned to at least `VM_GRANULE`. On Linux,
  a requested size of 2 MiB or more instead selects 2 MiB alignment.
  Windows reservations already satisfy `VM_GRANULE` alignment.
- On macOS, first check `size + VM_GRANULE` for overflow, then request an
  exact-size inaccessible mapping. If its base is `VM_GRANULE`-aligned,
  return it directly. Otherwise unmap that whole temporary mapping and use
  the padded procedure below. A failed initial mapping returns failure;
  an unsuccessful temporary unmap is fatal.
- On Linux, and on the macOS alignment fallback, let `alignment` be the
  alignment selected above. Check
  `size + alignment` for overflow, map that much, round the base up to
  `alignment`, and unmap the padding before and after the requested range.
  The caller receives exactly `size` bytes at the aligned base. These padding
  unmaps are internal kernel calls, not calls to `vm_release`; their sizes
  may be smaller than `VM_GRANULE`, but their boundaries are page-aligned on
  every supported page size. No page-size query is needed. A padding-unmap
  failure is fatal, like any other failed release.
- Commit and decommit ranges lie inside one reservation.
- Before decommitting, releasing, or reusing storage for a wait word,
  ensure that no thread can still be waiting on or waking that word. This
  is a caller lifetime rule, not a requirement for allocator locks; see
  [Wait and wake](threading.md#wait-and-wake).
- No mapping is ever both writable and executable. This layer never requests
  execute permission.

Failure:

`vm_reserve` returns null on reservation failure. `vm_commit` returns false
on commit failure and restores the attempted range to the decommitted state
before returning; it must not leave a partially accessible range behind.
Commit is used only on previously uncommitted ranges, so this cleanup cannot
discard live data.

`vm_decommit` and `vm_release` return only on success. A failed kernel call,
including failure to restore an attempted commit, calls `die` with the
operation and OS error code. It never takes a recover jump: the allocator
cannot safely continue after losing track of a mapping's protection or
lifetime. On remap, success also requires the returned address to equal the
requested address. Bookkeeping changes only after the wrapper succeeds.
These checks apply in every build.

| | reserve fails when | commit fails when | physical exhaustion appears as |
| --- | --- | --- | --- |
| Linux | address space, `RLIMIT_AS` or `vm.max_map_count` is exhausted | strict overcommit (`vm.overcommit_memory=2`) refuses, or the map count is exhausted | the OOM killer terminating the process on first touch |
| macOS | address space is exhausted | practically never | memory pressure, compression and swap |
| Windows | address space is exhausted | the system commit limit is reached | a failed commit |

Only Windows turns commit into a dependable promise. On Linux and macOS a
process cannot observe physical exhaustion and recover from it. Budgets (see
FAILURE) are therefore the portable mechanism for bounding memory.

Each commit boundary costs a mapping entry on Linux. One arena uses at most
two. The default `vm.max_map_count` is 65530; see ADDRESS SPACE BUDGET.

## ARENA

The arena is the default allocator. It is one reservation, committed from the
bottom up, with a bump offset. The header lives at the start of the
reservation, so an `Arena *` is also the base address.

```c
typedef struct Arena {
    usize    used;       // bump offset from the base, includes the header
    usize    committed;  // bytes committed from the base
    usize    reserved;   // usable size of the reservation
    usize    limit;      // budget; limit <= reserved
    usize    peak;       // highest `used` in the current cycle
    usize    keep;       // peak of the previous cycle
    Recover *recover;    // where to go on exhaustion; null means fatal
    usize    _pad;
} Arena;
#define ARENA_HEADER 64
_Static_assert(sizeof(Arena) == ARENA_HEADER, "arena header");

Arena *arena_create(usize reserve, usize limit);   // limit 0 means reserve; null if the reservation fails
void  *arena_alloc(Arena *a, usize size, usize align);
void  *arena_alloc_array(Arena *a, usize count, usize item_size, usize align);
void  *arena_alloc_array_zero(Arena *a, usize count, usize item_size, usize align);
void  *arena_extend(Arena *a, void *p, usize old_size, usize new_size, usize align);
usize  arena_mark(Arena *a);
void   arena_rewind(Arena *a, usize mark);
void   arena_reset(Arena *a);
void   arena_destroy(Arena *a);

#define new(a, T)           ((T *)arena_alloc_array_zero((a), 1, sizeof(T), _Alignof(T)))
#define new_array(a, T, n)  ((T *)arena_alloc_array_zero((a), (n), sizeof(T), _Alignof(T)))
```

Both macros evaluate each argument once.

Layout: `arena_create` reserves `reserve + VM_GRANULE` and commits the first
granule. The last granule is never committed. A linear overrun past the end of
any arena therefore faults. The reservation's `VM_GRANULE`-aligned base makes
alignment of bump offsets sufficient for every supported allocation alignment;
ordinary kernel page alignment alone would not.

Allocation:

```c
static void arena_prepare(Arena *a, usize end) {
    if (end > a->limit) arena_fail(a);
    if (end > a->committed) {
        usize step = a->committed < MiB ? VM_GRANULE : 2 * MiB;
        usize want = round_up(end, step);
        if (want > a->reserved) want = a->reserved;
        if (!vm_commit((u8 *)a + a->committed, want - a->committed)) arena_fail(a);
        a->committed = want;
    }
}

void *arena_alloc(Arena *a, usize size, usize align) {
    if (align == 0 || (align & (align - 1)) != 0 || align > VM_GRANULE)
        die("arena_alloc: bad alignment");
    usize start = (a->used + align - 1) & ~(align - 1);
    usize end   = start + size;
    if (end < start) arena_fail(a);
    arena_prepare(a, end);
    a->used = end;
    return (u8 *)a + start;
}
```

`arena_prepare` is internal. It makes capacity accessible without advancing
`used`, for allocators that must prepare more than one backing range before
publishing an allocation.

Contracts:

- **Alignment** is a power of two between 1 and `VM_GRANULE`. Anything else is
  a fatal error in every build.
- **Arithmetic.** `used <= reserved < 2^47` and `align <= 2^16`, so
  `used + align - 1` cannot overflow. `start + size` can, and is checked.
  `round_up(end, step)` cannot overflow because `end <= limit <= reserved`.
  State is modified only after every check has passed.
- **Arrays.** `arena_alloc_array` and `arena_alloc_array_zero` multiply with
  `__builtin_mul_overflow` and take the failure path on overflow.
- **Zero size.** A zero-size request returns the aligned top; only alignment
  padding may advance `used`. The pointer is valid to compare and must not
  be dereferenced.
- **Contents.** `arena_alloc` and `arena_alloc_array` return uninitialized
  memory. `arena_alloc_array_zero`, `new` and `new_array` return zeroed memory.
- **`arena_extend`** only grows: `new_size < old_size` is a fatal error. It
  extends in place when `p + old_size` is the current top. Otherwise it
  allocates `new_size`, copies `old_size` bytes and abandons the old block.
  `p` must be a block of `old_size` bytes from this arena.
- **Marks.** `arena_rewind` requires `ARENA_HEADER <= mark <= used`, with the
  mark taken from the same arena. Violation is a fatal error. `arena_rewind`
  updates `peak` before lowering `used`.

Reset and trimming:

```c
void arena_reset(Arena *a) {
    if (a->used > a->peak) a->peak = a->used;
    usize keep = round_up(a->peak > a->keep ? a->peak : a->keep, VM_GRANULE);
    if (a->committed > keep) {
        vm_decommit((u8 *)a + keep, a->committed - keep);
        a->committed = keep;
    }
    a->keep = a->peak;
    a->peak = 0;
    a->used = ARENA_HEADER;
}
```

A reset keeps the larger of the last two cycle peaks committed and returns the
rest to the kernel. A workload with a steady size performs no system calls
after warm-up. After a spike, the memory survives the reset that ends the
spike cycle and the reset after it; the second reset that follows a smaller
cycle returns it.

Standard arenas:

| Arena | Owner | Lifetime | Reserve |
| --- | --- | --- | --- |
| `perm` | main thread | process | 64 GiB |
| `scratch[0]`, `scratch[1]` | each thread, in its `Ctx` | reset by mark and rewind | 16 GiB each, created on first use |
| request or phase arena | whoever runs the request | one request or phase | set by the caller |
| stream item arena | the stream | one item | set by the caller |

Reservation sizes are upper bounds on what the data can reach.

A growable array that may become large is an arena that holds only that array.
Appending is `arena_alloc`, elements never move, and no copy ever happens. A
small growable array inside a shared arena uses `arena_extend` with doubling;
the abandoned copies sum to less than the final size.

## DESTINATION AND SCRATCH

Calling convention for all code:

- A function that returns allocated data takes the destination arena as a
  parameter. The caller decides the lifetime.
- A function that needs temporary memory takes the `Ctx *` of its thread, calls
  `scratch_begin`, and rewinds before returning.
- Temporary memory never escapes the function that marked it.

```c
typedef struct Scratch { Arena *arena; usize mark; } Scratch;

Scratch scratch_begin(Ctx *c, Arena *dest) {      // dest may be null
    u32 i = c->scratch[0] != 0 && c->scratch[0] == dest;
    if (!c->scratch[i] && !(c->scratch[i] = arena_create(SCRATCH_RESERVE, 0)))
        die("address space exhausted");
    return (Scratch){ c->scratch[i], arena_mark(c->scratch[i]) };
}
void scratch_end(Scratch s) { arena_rewind(s.arena, s.mark); }
```

Two scratch arenas exist per thread so that a callee can always pick one that
is not the caller's destination. Without the second one, a caller that passes
its own scratch arena as `dest` would have its result rewound by the callee.

Each scratch arena is created by its own thread at first use. A thread that
never needs temporary memory reserves nothing, most threads never create the
second one, and the kernel places the pages on the memory node of the thread
that uses them.

Recoverable boundaries save scratch positions without forcing lazy creation:

```c
typedef struct ScratchMarks { usize mark[2]; } ScratchMarks;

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
```

An arena created after the checkpoint is retained but rewound to
`ARENA_HEADER`. A checkpointed arena is not destroyed, replaced or rewound
below its saved mark before restoration.

## FAILURE

`arena_alloc` fails in three cases: arithmetic overflow, `limit` exceeded, or
`vm_commit` refused. All three call `arena_fail`.

```c
_Noreturn void arena_fail(Arena *a) {
    if (a->recover) recover_jump(a->recover);
    die("out of memory");        // one write of one line, then process exit
}
```

A tool leaves `recover` null. Exhaustion ends the process with a diagnostic and
a nonzero status. A service gives each request an arena with a `limit` and a
recover point; exhaustion abandons that request and nothing else.

### The recover point

```c
typedef struct Recover { u64 reg[32]; } Recover;

__attribute__((returns_twice)) int recover_save(Recover *r);   // 0 when called; 1 when resumed
_Noreturn void recover_jump(Recover *r);
```

`recover_save` stores the callee-saved state. `recover_jump` restores it and
makes the original `recover_save` call return 1. Both are written in assembly.
The `returns_twice` attribute is part of the contract: it tells the compiler
that the call site can be re-entered, exactly as for `setjmp`.

| ABI | Saved state |
| --- | --- |
| x86-64 System V (Linux) | `rbx rbp r12 r13 r14 r15`, `rsp` after return, return address, shadow stack pointer |
| x86-64 Windows | `rbx rbp rdi rsi r12 r13 r14 r15`, `rsp` after return, return address, `xmm6`–`xmm15`, shadow stack pointer |
| AArch64 (all systems) | `x19`–`x28`, `x29`, `x30`, `sp`, `d8`–`d15`, guarded control stack pointer |

- `x18` is never read or written on AArch64.
- Floating-point control state (`MXCSR` control bits, the x87 control word,
  `FPCR`) is callee-saved by every ABI and is not stored, because no code in
  this system changes it. A program that changes the rounding mode restores it
  before any call that can allocate.
- With hardware control stacks inactive, `recover_jump` restores the saved
  stack and resumes using a return instruction.

Hardware-control-stack recovery requires a specified and validated
non-local-transfer sequence for each ABI before it is enabled. Saving the
pointer and popping back to the original `recover_save` entry is not
sufficient: after that function returns, later calls can overwrite its shadow
entry. A resuming `ret` is therefore not guaranteed to match it.

Typical use:

```c
static __attribute__((noinline)) int serve_one(Ctx *c, Conn *conn) {
    Recover r;
    volatile ScratchMarks scratch = scratch_marks(c);
    Arena *volatile req = arena_create(4 * GiB, 256 * MiB);
    int result;
    if (!req) return ERR_BUSY;
    req->recover = &r;
    if (recover_save(&r) == 0) result = handle_request(req, conn);
    else                       result = ERR_TOO_LARGE;
    scratch_restore(c, scratch);
    close_request_resources(conn);
    arena_destroy(req);
    return result;
}
```

Rules for the saving function and the code under it:

- R1. The frame that called `recover_save` is still active when
  `recover_jump` runs.
- R2. A `Recover *` never crosses a thread boundary. An allocator that is handed
  to another thread has `recover == 0` (on both backing arenas for a pool).
  Code on the receiving thread that
  wants recovery installs its own recover point on its own stack and clears it
  before the arena leaves that thread again.
- R3. The saving function is small and marked `noinline`. Every local that it
  reads on the resume path is declared `volatile`; parameters that it never
  modifies are exempt. GCC builds use `-Wclobbered`.
- R4. The saving function checkpoints its `Ctx` with `scratch_marks` before
  `recover_save` and calls `scratch_restore` on the resume path. This includes
  arenas created for the first time under the recover point. Code there may
  have been interrupted between `scratch_begin` and `scratch_end`.
- R5. Every resource other than memory from that arena (descriptors, handles,
  other arenas) is recorded in a structure the saving function owns before it
  is used, so that the resume path can release it.
- R6. No lock is held across a call that can allocate from the arena.
- R7. A recover jump does not cross a parallel call. `par_for` and
  `par_stream` are never entered under a recover point whose allocator their
  bodies allocate from, even when the call happens to run serially. Bodies
  install their own recover points on exclusively owned allocators. An outer
  body may preallocate disjoint output blocks before a nested call; nested
  bodies write those blocks but do not use the outer allocator.

## POOL

A pool holds objects of one size with independent lifetimes. It is an arena
plus a free list of slot indices.

```c
typedef struct Pool {
    Arena *slots;      // slot i is at slot_base + i * slot_size
    Arena *gens;       // u32 generation per slot
    u32    slot_size;  // >= 4, multiple of the alignment
    u32    count;      // slots ever created, including slot 0
    u32    free;       // index + 1 of the first free slot; 0 means none
    usize  first;      // aligned offset of slot 0 from slots
} Pool;

typedef struct Handle { u32 index; u32 gen; } Handle;   // index 0 is the null handle

bool   pool_create(Pool *p, u32 slot_size, usize align, u32 capacity);
Handle pool_alloc(Pool *p);
void   pool_free(Pool *p, Handle h);
void  *pool_get(Pool *p, Handle h);    // null unless h names a live object
```

The generation of a slot is odd while the slot is live and even while it is
free. It starts at 0.

```c
static u32 *pool_generations(Pool *p) {
    return (u32 *)((u8 *)p->gens + ARENA_HEADER);
}

static void pool_prepare_append(Pool *p) {
    usize slots_end, gens_end;
    if (p->count == 0xFFFFFFFFu ||
        __builtin_add_overflow(p->slots->used, (usize)p->slot_size, &slots_end) ||
        __builtin_add_overflow(p->gens->used, sizeof(u32), &gens_end))
        arena_fail(p->slots);
    if (slots_end > p->slots->limit || gens_end > p->gens->limit)
        arena_fail(p->slots);
    arena_prepare(p->slots, slots_end);
    arena_prepare(p->gens, gens_end);
}

void *pool_get(Pool *p, Handle h) {
    if (h.index == 0 || h.index >= p->count) return 0;
    u32 *gens = pool_generations(p);
    if ((h.gen & 1) == 0 || gens[h.index] != h.gen) return 0;
    return slot(p, h.index);
}

Handle pool_alloc(Pool *p) {
    u32 *gens = pool_generations(p);
    u32 i;
    if (p->free) { i = p->free - 1; p->free = *(u32 *)slot(p, i); }
    else {
        i = p->count;
        pool_prepare_append(p);
        gens[i] = 0;
        p->slots->used += p->slot_size;
        p->gens->used += sizeof(u32);
        p->count = i + 1;
    }
    return (Handle){ i, ++gens[i] };
}

void pool_free(Pool *p, Handle h) {
    if (!pool_get(p, h)) die("pool_free: invalid handle");
    u32 *gens = pool_generations(p);
    if (++gens[h.index] == 0xFFFFFFFE) return;      // retired: never reused
    *(u32 *)slot(p, h.index) = p->free;
    p->free = h.index + 1;
}
```

- The bounds check comes before any access to the generation array. A forged
  or corrupted handle yields null from `pool_get` and a fatal error from
  `pool_free`; it never reads or writes outside the pool.
- A handle to a freed slot fails, including a second `pool_free` of the same
  handle, because the generation has moved on.
- A slot is retired after 2³¹ lifetimes instead of letting its generation
  wrap. A stale handle can therefore never become valid again.
- Slot 0 is created at initialization and never handed out.
- `pool_create` takes a power-of-two alignment through `VM_GRANULE`.
  `slot_size` is at least 4 and a multiple of both 4 and that alignment;
  capacity is at least 2 and includes slot 0. `first` is the header rounded
  up to at least that alignment. Both the reservation base and every stride
  therefore preserve alignment, including over-aligned objects.
- `pool_prepare_append` first checks the index limit, checked arithmetic and
  the budgets of both backing arenas, then calls `arena_prepare` for both
  appended ranges without advancing either `used`. The generation array
  starts at a fixed base, as does the slot array. Both backing arenas use the
  same recover point or both use null. No operation after preparation can
  allocate or take a recover jump.
- If either preparation fails, `count`, the free list, generations and both
  bump offsets are unchanged. Successfully committed capacity may be retained.
  In particular, failure of the generation preparation after slot preparation
  does not append half an object or shift the slot-to-generation association.
- `count` never exceeds `0xFFFFFFFF`; appending at that value is an allocation
  failure, not a wrapping increment.
- `count * slot_size` is bounded by the reservation of the slot arena, so the
  index-to-address multiplication cannot overflow.
- Slots never move. A pool returns no memory until it is destroyed.

Long-lived references between objects are stored as `Handle`, not as pointers.
A stale reference is then detected instead of silently reading reused memory.

## HEAP

The heap serves objects of varying size with independent lifetimes that
cannot be represented by an arena or a pool.

```c
Heap *heap_create(u32 span_log2, usize limit);               // null if the reservation fails
void *heap_alloc(Heap *h, usize size);                       // size >= 1; 16-byte aligned
void  heap_free(Heap *h, void *p, usize size);               // the size passed to heap_alloc
void *heap_resize(Heap *h, void *p, usize old_size, usize new_size);
```

A size of zero is a fatal error in all three functions. There is no implicit
free through `heap_resize`.

Size classes: 16, 32, …, 128 in steps of 16, then four classes per doubling
(160, 192, 224, 256, 320, …) up to 256 KiB. That is 52 classes. The unused part
of a slot is less than 16 bytes up to 128 bytes and less than 20 % of the slot
above that.

```c
static u32 heap_class(usize size) {                 // 1 … 256 KiB
    if (size <= 128) return (u32)((size + 15) >> 4) - 1;
    u32 e = 63 - (u32)__builtin_clzll(size - 1);
    u32 j = (u32)((size - 1) >> (e - 2)) & 3;
    return 8 + (e - 7) * 4 + j;
}
static usize heap_class_size(u32 c) {
    if (c < 8) return (usize)(c + 1) << 4;
    u32 e = 7 + (c - 8) / 4, j = (c - 8) % 4;
    return (usize)(5 + j) << (e - 2);
}
static u16 heap_size_code(u32 c, usize size) {
    return (u16)(heap_class_size(c) - size + 1);
}
```

`heap_size_code` is internal and takes a nonzero request belonging to class
`c`. For these 52 classes its result is in 1 ... 32768. Zero is reserved for
free slots. Given a live code, the exact request is
`heap_class_size(c) - code + 1`; no size information is lost.

Layout: one reservation containing a header granule, 52 data regions,
out-of-line size records, and a final inaccessible granule. The first granule
holds the `Heap` structure. Class `c` owns the data region of `2^span_log2`
bytes at `base + VM_GRANULE + ((usize)c << span_log2)`. `span_log2` is in
32 ... 36: 32 gives 4 GiB per class and 208 GiB of data address space;
36 gives 64 GiB per class and 3.25 TiB. Invalid values are fatal at creation.

For each class, capacity is the smaller of
`2^span_log2 / heap_class_size(c)` and `0xFFFFFFFF`. After the data regions
are 52 metadata ranges, each reserving
`round_up(capacity * sizeof(u16), VM_GRANULE)` bytes. Each range is committed
from the bottom up as slots are created. Record `size_code[i]` holds
`heap_size_code(c, requested_size)` for live slot `i`; zero means free.
Two bytes per created slot replace a separate live bitmap and detect wrong
sizes within the same class. Free-list indices remain `u32`; only the size
records are compressed. There is no header adjacent to user data and no
metadata in live slots.

```c
typedef struct HeapClass {
    u32    count, free;
    usize  committed;
    u16   *size_code;
    usize  meta_committed;
} HeapClass;
typedef struct HeapLarge { void *base; usize requested, reserved; } HeapLarge;
typedef struct Heap {
    usize     used, limit;     // sum of live requested sizes, budget
    Recover  *recover;
    u32       span_log2;
    HeapClass cls[52];
    HeapLarge *large;
    usize      large_count, large_cap, large_reserved;
} Heap;                         // at the base of the reservation
```

Large allocations have a separate, heap-owned open-addressed table keyed by
their exact base address. Empty entries have a null base. Capacity is a power
of two, starts at 16 on first use and grows by doubling before exceeding half
full. Linear probing and backward-shift deletion avoid accumulating
tombstones. `heap_large_find` searches this table without allocating or
dereferencing the candidate pointer. Address alignment or being outside the
class regions is never evidence of ownership.
Table doubling, byte-size multiplication and granule rounding use checked
arithmetic; overflow takes `heap_fail` before any mutation.

The table has its own granule-rounded VM reservation. Growth reserves and
commits a new table, rehashes existing records, publishes it and releases the
old reservation. Any failure releases the unpublished reservation before
`heap_fail`; the old table stays valid. The table retains its capacity after
deletion and is released by `heap_destroy`.

Validation, in every build:

```c
static bool heap_owns(Heap *h, void *p, usize size) {
    if (!p || size == 0) return false;
    if (size > 256 * KiB) {
        HeapLarge *r = heap_large_find(h, p);
        return r && r->requested == size;
    }
    usize lo = (usize)region(h, 0), addr = (usize)p;
    if (addr < lo) return false;
    usize off = addr - lo;
    u32   c   = heap_class(size);
    usize cs  = heap_class_size(c);
    if ((off >> h->span_log2) != c) return false;
    off &= ((usize)1 << h->span_log2) - 1;
    if (off % cs != 0 || off / cs >= h->cls[c].count) return false;
    return h->cls[c].size_code[off / cs] == heap_size_code(c, size);
}
```

Operations:

- `heap_alloc` checks `size <= limit - used` before mutation. For a small
  allocation it pops the class free list (index + 1 in the first 4 bytes of a
  free slot), or prepares data and metadata capacity for slot `count`.
  Data commits use steps of `VM_GRANULE` (2 MiB once the class has 1 MiB
  committed); metadata commits use `VM_GRANULE`. A full class or exhausted
  index range is an allocation failure. Only after all preparation succeeds
  does it write `heap_size_code(c, size)` and advance `count` or the free-list
  head, and `used`. These final operations cannot fail.
- A failed preparation leaves live records, `count`, the free list and `used`
  unchanged. Each successful capacity commit updates its own committed count
  immediately; that capacity may survive a later preparation failure. A retry
  therefore uses the same slot and record, not a new index.
- `heap_free` calls `heap_owns` first and treats false as a fatal error. A
  wrong exact size, an interior pointer, a foreign pointer or an already free
  slot is caught before any mutation or kernel call. It clears the size
  record, pushes the slot and subtracts the requested size from `used`;
  this path cannot allocate or recover.
- `heap_resize`:

```c
void *heap_resize(Heap *h, void *p, usize old_size, usize new_size) {
    if (new_size == 0 || !heap_owns(h, p, old_size))
        die("heap_resize: invalid allocation or size");
    if (old_size <= 256 * KiB && new_size <= 256 * KiB &&
        heap_class(old_size) == heap_class(new_size)) {
        if (new_size > old_size && new_size - old_size > h->limit - h->used)
            heap_fail(h);
        heap_small_set_size(h, p, new_size);
        h->used = h->used - old_size + new_size;
        return p;
    }
    void *q = heap_alloc(h, new_size);
    memcpy(q, p, old_size < new_size ? old_size : new_size);
    heap_free(h, p, old_size);
    return q;
}
```

- `heap_small_set_size` writes `heap_size_code(c, new_size)` to the validated
  slot's record, where `c` is its unchanged class; it cannot allocate or fail.
  A same-class resize updates both the exact-size record and the budget. A
  moving resize charges both allocations until the old one is freed; failure
  leaves the old allocation and its contents intact.
- A request above 256 KiB is its own reservation. Check rounding for overflow
  before `vm_reserve(round_up(size, VM_GRANULE))`. Prepare registry capacity
  first, then reserve and commit the payload, then insert its record and charge
  `used` as one non-failing publication step. Commit failure releases the
  payload reservation before `heap_fail`. Enlarged registry capacity may
  survive failure, but no live record or budget charge does.
- A large free releases the exact base and reserved size from its validated
  record, not a range reconstructed from untrusted arguments. After successful
  release it removes the record and decreases `used`. A second free finds no
  record and is fatal in every build. Each live large payload is one mapping.
- `heap_fail` uses the heap's `recover` pointer or calls `die`, as for an arena.
  The budget counts requested payload bytes, not metadata, class rounding or
  retained capacity; it is not a bound on resident memory.

A class region retains its high-water mark until `heap_destroy`.
Destruction releases the data/size-record reservation, all recorded large
payloads and the registry reservation. Raw pointers carry no generation:
validation cannot distinguish a stale pointer from a later live allocation
at the same address with the same size. References requiring that guarantee
use pool handles instead.

## OWNERSHIP ACROSS THREADS

- Memory crosses threads by transferring a whole arena, or by giving a task a
  block that the receiver may write but never releases.
- The thread that created an arena, pool or heap is the one that resets and
  destroys it, unless ownership was handed over at a task boundary. Task
  boundaries are defined in [threading](threading.md).
- A parallel body allocates from the scratch arenas of its own `Ctx` and from
  arenas it was handed. It never touches `perm` or any other thread's arena.
- The kernel places physical pages on the memory node of the thread that first
  touches them. No thread pre-touches memory on behalf of another.

## ADDRESS SPACE BUDGET

| Object | Reserved | Committed at creation |
| --- | --- | --- |
| `perm` | 64 GiB | 64 KiB |
| scratch arena | 16 GiB | 64 KiB |
| thread stack | 8 MiB + guard | grows on demand |
| heap, `span_log2 = 32` | 208 GiB + size-record ranges | 64 KiB |
| large-object registry | grows with peak live large-object count | granule-rounded table |
| stream item arenas | window × caller's reservation | window × 64 KiB |

- "Committed" is commit charge. Resident memory is what has been touched: one
  page per arena for the header.
- The executor has at most 256 threads ([threading](threading.md)). If every
  thread creates both scratch arenas, that is 8 TiB of the 128 TiB of user
  address space and 32 MiB of commit charge.
- A stream window is at most 1024 slots. `par_stream` uses as many item arenas
  as it could reserve and shrinks its window accordingly.
- Mapping entries on Linux: at most two per arena, one per thread stack plus
  its guard, one per large heap payload. A heap adds at most four per class
  for data and size-record prefixes, plus its header and registry. A process
  with 256 threads, both scratch arenas everywhere, a full stream window and
  one heap stays below 4000 of the default 65530 before large payloads.
  Size records cost two committed bytes per created slot, rounded by
  granule, and remain committed with the class data. This halves raw record
  storage, not necessarily committed metadata for a sparsely used class.
- A process run under an address-space limit (`RLIMIT_AS`) cannot make these
  reservations. `arena_create` then returns null and the caller reports the
  limit by name.

## STACKS

- Every thread stack is 8 MiB of address space with an inaccessible region of
  at least `VM_GRANULE` below it. Stacks are committed lazily and are never
  executable.
- No stack frame exceeds 32 KiB. Builds use `-Wframe-larger-than=32768`,
  `-Wvla` and `-Werror`. `alloca` is not used. Larger buffers come from a
  scratch arena.
- With that limit, consecutive frames touch memory less than `VM_GRANULE`
  apart, so stack overflow always hits the guard. No stack probes are needed on
  Linux and macOS.
- On Windows the kernel grows stacks one page at a time, so the compiler calls
  `__chkstk` for frames of 4 KiB or more. The runtime provides it: touch each
  4 KiB page from the current stack pointer down to the new one, without moving
  the stack pointer. On x86-64 the size arrives in `rax`, which is preserved;
  the helper may change `r10`, `r11` and the flags. On AArch64 the size arrives
  in `x15` in units of 16 bytes, which is preserved; the helper may change
  `x16` and `x17`.

## FILE MAPPINGS

Input files may be mapped read-only when one thread needs random access to the
whole file.

| | Call |
| --- | --- |
| Linux, macOS | `mmap(0, size, PROT_READ, MAP_PRIVATE, fd, 0)` |
| Windows | `NtCreateSection` with `PAGE_READONLY`, then `NtMapViewOfSection` |

- Mapped pages belong to the page cache. They need no commit and the kernel
  can drop them at any time, but while resident they count toward the
  process's resident memory like any other page.
- A read error, or another process truncating the file, arrives as a fault
  that ends the process, not as a return value. A file is mapped only when
  that outcome is acceptable: the program's own outputs, read-only system
  files, inputs of a tool run by hand. Services and anything reading files
  that other parties can modify use positional reads into thread-owned
  buffers.
- Parallel scans at high core counts also use positional reads. Page faults on
  one shared mapping contend on the process address-space lock.

## PRIMITIVES REQUIRED BY THE COMPILER

The compiler emits calls to `memcpy`, `memmove`, `memset` and `memcmp` even in
freestanding mode. The runtime defines all four in assembly, so that no
compiler can turn their bodies back into calls to themselves.

- x86-64: up to 32 bytes by overlapping unaligned 8- and 16-byte moves; above
  that `rep movsb` and `rep stosb`.
- AArch64: up to 128 bytes by overlapping loads and stores; above that
  64-, 128- or 256-byte vector loops. Non-temporal transfers are restricted to
  non-overlapping copies. Zero filling selects vector stores or cache-block
  zeroing according to size. `dc zva` is permitted only when
  `DCZID_EL0` reports that the instruction is permitted (bit 4 clear) and the
  block size is 64 or 128 bytes. Only complete aligned blocks within the
  requested range are zeroed with `dc zva`; other bytes use ordinary stores.
  All primitive loads and stores remain within the requested ranges.

## LARGE PAGES AND PREFAULT

- Linux: when an arena's committed size reaches 8 MiB, each further commit step
  is followed by `madvise(MADV_HUGEPAGE)` on that step. Steps are 2 MiB and the
  reservation is 2 MiB-aligned, so each step can be backed by one large page.
- Linux: an arena that is about to be filled sequentially may call
  `madvise(MADV_POPULATE_WRITE)` on the committed range to take the page faults
  in one system call. This is an optimization only. It can populate part of the
  range and then fail, its result is ignored, and it does not protect against
  the OOM killer.
- macOS uses 16 KiB pages and offers no control. Windows large pages need a
  privilege and are not used.

## HARDENING

These are requirements, not options.

- **Position independence.** Executables are position-independent and loaded
  at a randomized address. Linux startup applies relative relocations before
  ordinary C startup. macOS dyld applies pointer rebases; Windows' loader
  applies its image relocations.
- **Stack canaries.** Functions with arrays or address-taken locals are
  protected. The canary is a global, `__stack_chk_guard`, because the default
  x86-64 canary lives in thread-local storage. Linux startup initializes it
  from the `AT_RANDOM` auxiliary vector entry; macOS uses the `getentropy`
  system call and treats any error as fatal.
  On Windows the PE load configuration's `SecurityCookie` field points to a
  writable, image-local 64-bit cookie initialized in the file to the standard
  64-bit default, `0x00002B992DDFA232`. The system loader initializes it before
  the executable entry point on the targeted Windows versions. Unprotected
  startup code rejects zero or the unchanged default and copies the cookie
  to `__stack_chk_guard` before calling protected code. It does not import a
  random-number DLL, open an unspecified device, call CRT initialization or
  substitute clocks and addresses as entropy. The PE link audit checks the
  load-config size, cookie VA, writable storage and relocations; startup tests
  on both Windows architectures verify initialization and rejection of an
  unset cookie. This is a startup canary source, not a general random API.
  `__stack_chk_fail` calls `die`. The initialization path and its fatal path
  are not stack-protected and never return into a frame using an older guard.
- **Shadow stacks.** On x86-64 Linux the entry function, which never returns,
  enables the user shadow stack with `arch_prctl(ARCH_SHSTK_ENABLE,
  ARCH_SHSTK_SHSTK)` (system call 158, arguments 0x5001 and 1) and ignores
  failure on kernels or processors without it. The kernel gives every new
  thread its own shadow stack. On Windows the executable is marked as
  shadow-stack compatible. The AArch64 guarded control stack is enabled the
  same way where the kernel offers it. The recover point is the only
  non-local control transfer in the system and it is shadow-stack aware (see
  FAILURE).
- **Branch protection.** AArch64 Linux builds use return-address signing and
  branch target identification. x86-64 builds emit indirect-branch landing
  pads. Every assembly entry point starts with the landing pad instruction of
  its architecture.
- **No writable code.** No mapping is writable and executable, at any time.
- **Link audit.** The build fails if the linked executable has an undefined
  symbol or references any compiler support routine.

## DEBUG BUILD

Enabled by one compile-time switch. None of it exists in release builds.

- `arena_rewind` and `arena_reset` fill the released range with `0xDD`.
- An alternative `arena_reset` decommits everything and advances the base
  offset instead of reusing addresses, until the reservation is exhausted.
  Stale pointers then fault.
- `heap_free` fills the slot with `0xDD` before writing its free-list link.
- `arena_extend` checks that `p` and `old_size` lie inside the used part of
  the arena.
- Each arena records its peak. A summary is written at exit.

Always on, in all builds: alignment and mark checks in the arena, handle
validation in the pool, exact-size/live-state records and `heap_owns` in the
heap, checked VM release/decommit results.

## COMPILATION REQUIREMENTS

```
-std=c11 -ffreestanding -nostdlib -static-pie -fPIE
-fstack-protector-strong -mstack-protector-guard=global
-march=x86-64-v2 -fcf-protection=full                          (x86-64)
-march=armv8.1-a -ffixed-x18 -mbranch-protection=standard      (AArch64)
-Wframe-larger-than=32768 -Wvla -Werror        (plus -Wclobbered on GCC)
```

Constructs that make the compiler call a support library are not used: 128-bit
division, `long double` arithmetic, `_Thread_local`.

The experimental Greenfield x86-64 guest currently falls short of these
requirements. [Milestone 5](todo.md#milestone-5-defense-in-depth-and-attack-surface-reduction)
tracks removal of the exceptions:

| Requirement | Guest exception |
| --- | --- |
| `-march=x86-64-v2` | Guest C and assembly target `x86-64` to boot the current QEMU CPU profile and firmware/emulator targets. The Docs AES profile adds explicit crypto instructions and CPU features, not a v2 baseline. |
| `-fstack-protector-strong` | Disabled until guest startup can seed `__stack_chk_guard` and handle canary failures. |
| `-static-pie -fPIE` | Guest programs use a fixed-address ELF linker layout (`-fno-pic`) until the guest loader can relocate static PIE binaries. |
| `-fcf-protection=full`, user shadow stacks | Not enabled; the guest kernel does not yet set up CET, per-thread shadow stacks, or CET-aware context switches. |

## CONSTANTS

| Name | Value |
| --- | --- |
| `VM_GRANULE` | 64 KiB |
| `ARENA_HEADER` | 64 bytes |
| arena commit step | 64 KiB below 1 MiB committed, then 2 MiB |
| maximum alignment | 64 KiB |
| large-page threshold (Linux) | 8 MiB committed |
| `perm` reservation | 64 GiB |
| `SCRATCH_RESERVE` | 16 GiB, up to two per thread |
| heap classes | 52, from 16 bytes to 256 KiB |
| small heap size record | 2 bytes; 0 free, 1 ... 32768 live |
| heap class region | `2^span_log2`, 4 GiB by default |
| pool slot lifetimes | 2³¹ |
| stack | 8 MiB, guard at least 64 KiB |
| maximum stack frame | 32 KiB |

## VERIFICATION

The [conformance regression checks](workzone/implementation.md#conformance-regression-checks)
automate a subset of these requirements.

Required tests, run on every target:

1. Reserve, commit, write, decommit, recommit: the recommitted range reads as
   zero. Access to a reserved or decommitted range faults. Every reservation
   is `VM_GRANULE`-aligned; Linux reservations of 2 MiB or more are
   2 MiB-aligned. Cover sizes below, at and above that threshold, and padding
   removal with deliberately non-granule-aligned raw mapping bases. The
   returned extent is exactly the requested size and is released as a whole.
2. Arena growth across both commit steps; contents intact; `used` never exceeds
   `limit`.
3. Reset keeps the committed size through one idle cycle and trims at the
   reset after the second.
4. A budgeted arena under a recover point: the resume branch runs, `used` is
   within `limit`, the scratch arenas are back at their entry marks (or
   `ARENA_HEADER` if created after the checkpoint), and the process continues.
   Cover zero, one and two scratch arenas present on entry, including
   non-base entry marks.
5. Write one byte past the end of an arena: the process faults.
6. Alignment 0, 3 and 128 KiB: fatal. A rewind to a mark above `used`: fatal.
   Every supported power-of-two alignment through 64 KiB is satisfied by
   returned addresses, including in arenas with reservations below 2 MiB.
7. `arena_extend` in place and by copy; shrinking is fatal. `new_array` with a
   side-effecting count evaluates it once.
8. Pool: a freed handle fails `pool_get`; a second free is fatal; the handles
   `{0, 0}`, `{0xFFFFFFFF, 0}` and a live index with an even generation return
   null; a slot whose generation reaches the limit is never handed out again.
9. Heap: for every size from 1 to 256 KiB, `heap_class_size(heap_class(s)) >= s`
   and the next smaller class is too small. Its size code is nonzero and at
   most 32768, decoding recovers exactly `s`, and no two sizes in one class
   have the same code. A cleared code rejects every size in that class.
10. Heap: `heap_owns` rejects wrong sizes both within and across classes,
    interior pointers, null, size zero, freed slots and foreign pointers;
    invalid frees are fatal in release builds. Cover a page-aligned foreign
    reservation, another heap's large object, a wrong large size that rounds
    to the same granule, and a second large free. Rejection makes no payload
    read/write or VM call and does not change either allocator's records.
11. Heap: resize across every class boundary in both directions preserves
    `min(old, new)` bytes and leaves the neighbouring slots untouched. Resize
    between a large object and a class slot works both ways. Invalid old
    pointers and sizes are rejected before allocation or copying, including
    same-class resize. Same-class growth/shrink updates the exact-size record
    and budget; failed growth preserves the old allocation.
12. A recursive function that overflows the stack faults on the guard on every
    thread, including with 32 KiB frames.
13. The hardened build (position-independent, canaries, shadow stack where the
    machine has one) passes the whole suite, including test 4.
14. A file mapped and then truncated by another process: the fault is observed
    in a child process and reported as such.
15. A binary that allocates nothing contains no allocator code after
    section-level dead-code elimination.
16. Fault-inject every fallible preparation step in pool append and heap
    allocation, including the second backing-range commit, registry growth
    and large-payload commit. After recovery, prior handles/allocations still
    work; counts, free lists and budget charges are unchanged; retries create
    no slot/generation mismatch, leaked mapping or duplicate live allocation.
17. Fault-inject decommit and release failures, including failed cleanup of a
    partial commit. Each is fatal with its operation and OS code; no caller
    resumes with success-shaped allocator bookkeeping.
18. Windows: audit the PE cookie load configuration on x86-64 and AArch64,
    verify the guard is initialized before protected code, inject an unset
    cookie and require a fatal startup error, then corrupt a protected frame
    and observe `__stack_chk_fail`. Imports remain limited to `ntdll.dll`.
19. Record stripped binary size and allocator throughput with production
    checks enabled, including same-class resize, small-slot reuse and large
    registry growth. Report reserved/committed metadata and retained data
    separately. Arena-only binaries must not retain heap validation machinery.

Windows cookie format and loader initialization are described in the
[PE load-configuration reference](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-image_load_config_directory64)
and this [loader analysis](https://blog.quarkslab.com/windows-8-ate-my-cookie.html).
They do not replace the target-specific startup tests.

## SEE ALSO

- [Threading specification](threading.md)
- [Non-normative implementation notes](workzone/implementation.md)
- [Benchmark tools and results](workzone/benchmarks.md)
- [Design rationale](workzone/design-notes.md)
