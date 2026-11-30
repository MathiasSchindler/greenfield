# THREADING

## NAME

threading - threads, wait and wake, the executor, parallel loops, ordered
streams, and completion-based I/O

## SCOPE

This document specifies concurrency for freestanding C11 programs with
statically linked application/runtime code and the OS boundaries described in
[memory](memory.md). Project code imports no C/thread-library functions and
adds no third-party application dependency. The macOS loader boundary,
including implicit libSystem loading, is defined in [memory](memory.md#scope).
Compiler builtins and assembly supply the operations not expressible in
ISO C11 alone.

Targets, hardware baseline, the kernel calling conventions, the basic types,
the arena allocator and the recover point are defined in [memory](memory.md).

Creating child processes is outside this document. The only rule it sets for
them is T8.

## RULES

- T1. Only the executor creates threads. Program code never starts, joins,
  names or signals a thread.
- T2. There is one executor per process. It starts on the first parallel call
  that needs it. Its threads live until the process exits.
- T3. There is no thread-local storage. No code reads or writes a thread
  pointer register. Per-thread state is reached through an explicit `Ctx *`
  parameter.
- T4. All parallelism is structured. A parallel call returns only when
  everything it started has finished. Nothing outlives the call.
- T5. Serial execution is one of the schedules, not a separate mode. A call
  whose bodies follow the output rules given with `par_for` and `par_stream`
  produces the same result for every worker count, including one.
- T6. A parallel body writes only to memory it owns by index or was handed
  exclusively. Inputs are immutable for the duration of the call.
- T7. There is no task cancellation, no detach, no priority, no condition
  variable, no recursive lock and no reader-writer lock. I/O cancellation is
  an operation on an `Io`, not a non-local interruption of program code.
- T8. The process never forks. A child process is created by a call that
  starts a new program image directly.
- T9. A parallel body does not wait for external events (sockets, timers,
  other processes). Such waiting happens in an `Io` object. The one exception
  is a body whose entire purpose is to run an `Io` event loop; it is described
  under I/O PATTERNS together with its consequences for the executor.

## CONTEXT

```c
typedef struct Ctx {
    u32    worker;       // 0 for the main thread, 1 … width-1 for workers
    Arena *scratch[2];   // owned by this thread; each is created on first use
} Ctx;
```

Startup code builds the `Ctx` of the main thread and passes it to the program
entry point. Every function that allocates temporary memory or starts parallel
work takes the `Ctx *` of the thread it runs on. A parallel body receives the
`Ctx *` of whichever thread executes it.

## ATOMICS

Atomics are compiler builtins. No header and no support library is involved;
the hardware baseline makes every operation inline.

```c
#define load(p)          __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define load_relaxed(p)  __atomic_load_n((p), __ATOMIC_RELAXED)
#define load_acquire(p)  __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define store(p, v)      __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define fetch_add(p, v)  __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define fetch_sub(p, v)  __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define cas(p, e, v)     __atomic_compare_exchange_n((p), (e), (v), 0, \
                             __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
```

- Every atomic operation in this document is sequentially consistent unless it
  is written `load_relaxed`, `load_acquire` or `store_release`.
  `load_relaxed` is used only for hints that are re-checked with a sequentially
  consistent operation. Acquire/release is used only for the stream's `done`
  flag, with the happens-before argument given under PAR_STREAM.
- The protocols below contain store-then-load pairs whose correctness depends
  on this. On AArch64 the operations compile to `stlr` and `ldar`, which the
  architecture orders with respect to each other. A plain load after `stlr` is
  not ordered and would break the protocols.
- `CACHE_LINE` is 64 on x86-64 and 128 on AArch64. Independently contended
  shared words occupy separate lines; aligning only their enclosing structure
  is not enough. An item's payload and completion flag may share a line
  because ownership of that payload is handed over as a unit.
- `cpu_relax()` is `pause` on x86-64 and `isb` on AArch64.
- Atomic-protocol verification includes AArch64 stress tests.

The specified acquire/release completion publication must pass the AArch64
stress tests below. An implementation may weaken additional operations only
with a written happens-before argument for their protocol and a passing
AArch64 stress run. The store-then-load pairs
marked A, B, C, D, E and F below must keep a sequentially consistent store and
load, or an equivalent full barrier between them.

## LAYER 0

The kernel provides three services. Nothing else in this document enters the
kernel, except the I/O backend.

### Wait and wake

```c
void wait32(u32 *addr, u32 expected);   // sleep while *addr == expected
void wake_one(u32 *addr);
void wake_all(u32 *addr);
```

`wait32` checks `*addr == expected` and goes to sleep as one atomic step with
respect to wakes on the same address. It may return at any time for any
reason. Every caller re-checks its condition in a loop. Return values of the
kernel calls are ignored.

The word is naturally aligned, committed, and bound to the same logical
object until all potential waiters and wakers have quiesced. Reusing the
address or decommitting its storage is not a wake operation; see
[virtual memory](memory.md#layer-0-virtual-memory). This contract does not
require a global kernel lock or forbid per-address synchronization.

| | wait | wake |
| --- | --- | --- |
| Linux | `futex(addr, 128, expected, 0)`; number 202 (x86-64), 98 (AArch64); 128 is `FUTEX_WAIT \| FUTEX_PRIVATE_FLAG` | `futex(addr, 129, n)` with n = 1 or 0x7fffffff |
| macOS | `__ulock_wait(1, addr, expected, 0)`; number 515; 1 is `UL_COMPARE_AND_WAIT` | `__ulock_wake(1, addr, 0)`; number 516; add 0x100 (`ULF_WAKE_ALL`) to wake all |
| Windows | `RtlWaitOnAddress(addr, &expected, 4, 0)` | `RtlWakeAddressSingle(addr)`, `RtlWakeAddressAll(addr)` |

### Thread start

```c
bool thread_start(void (*entry)(void *arg), void *arg);   // entry never returns
```

There is no join, no exit and no handle. A thread ends when the process ends.
If `thread_start` returns false, it has released everything it reserved.

**Linux.** Reserve `VM_GRANULE + 8 MiB`, commit the upper 8 MiB, leave the
lowest granule as guard. Store `entry` and `arg` in the two top words of the
stack. Call `clone3` (number 435 on both architectures):

```c
struct clone_args { u64 flags, pidfd, child_tid, parent_tid, exit_signal,
                        stack, stack_size, tls; };          // 64 bytes

bool thread_start(void (*entry)(void *), void *arg) {
    u8 *base = vm_reserve(VM_GRANULE + STACK_SIZE);
    if (!base) return false;
    if (!vm_commit(base + VM_GRANULE, STACK_SIZE)) goto fail;
    u64 *top = (u64 *)(base + VM_GRANULE + STACK_SIZE);
    top[-2] = (u64)entry;
    top[-1] = (u64)arg;
    struct clone_args ca = {0};
    ca.flags      = 0x50F00;  // VM | FS | FILES | SIGHAND | THREAD | SYSVSEM
    ca.stack      = (u64)(base + VM_GRANULE);
    ca.stack_size = STACK_SIZE - 16;
    if (thread_clone(&ca, sizeof ca) > 0) return true;
fail:
    vm_release(base, VM_GRANULE + STACK_SIZE);
    return false;
}
```

The kernel sets the child's stack pointer to `stack + stack_size`, which
points at the stored pair. The trampoline is the only assembly:

```asm
# x86-64                               // AArch64
thread_clone:                          thread_clone:
    mov   $435, %eax                       mov   x8, #435
    syscall                                svc   #0
    test  %rax, %rax                       cbnz  x0, 1f
    jnz   1f                               mov   x29, #0
    xor   %ebp, %ebp                       ldp   x1, x0, [sp], #16
    pop   %rax          # entry            blr   x1
    pop   %rdi          # arg              brk   #1
    call  *%rax                        1:  ret
    ud2
1:  ret
```

After the two pops the x86-64 stack pointer is 16-byte aligned at the call, as
the ABI requires. The thread inherits the signal mask of its creator.

**macOS.** Thread creation uses the `bsdthread` system calls. Their argument
layout is a private kernel interface (see "Stability of the boundary" in
[memory](memory.md)).

1. Gate: before the first use, read the kernel release with
   `sysctlbyname("kern.osrelease")`. If its major version is outside the
   backend's validated version range, do not attempt thread creation:
   `thread_start` returns false, the executor has width 1, and the program
   runs correctly on one thread (T5). Setting `WORKERS` explicitly overrides
   the gate.
2. Once per process: `bsdthread_register` (number 366) with the address of the
   thread entry trampoline, the address of a second trampoline for kernel work
   queues (never used; it traps), the size of the per-thread block, and a
   pointer to and the size of the registration data structure.
3. Per thread: allocate the stack as on Linux plus one zeroed per-thread block
   of the registered size. Call
   `bsdthread_create(entry, arg, stack_top, block, 0x01000000)` (number 360).
   The flag selects a caller-provided stack.
4. The kernel starts the thread at the registered trampoline with
   `x0` = block, `x1` = thread port, `x2` = entry, `x3` = arg, and `sp` at the
   given stack top:

```asm
thread_entry:
    mov   x29, #0
    mov   x0, x3
    blr   x2
    brk   #1
```

The kernel initializes the read-only thread register for the per-thread block.
Program code does not read it. Any failure in steps 2 or 3 makes `thread_start`
return false with the same effect as the gate.

The gate covers this private thread ABI only. Passing it, or running serially
when it is closed, is not a compatibility guarantee for other kernel
interfaces.

**Windows.**

```c
NtCreateThreadEx(&handle, 0x1FFFFF, 0, (HANDLE)-1, entry, arg,
                 0, 0, 64 * KiB, 8 * MiB, 0);
NtClose(handle);
```

The kernel allocates the stack with 8 MiB reserved and grows the committed
part on demand. `entry` uses the Windows C calling convention.

### Processor count

| | Source |
| --- | --- |
| Linux | `sched_getaffinity(0, size, mask)`, number 204 (x86-64), 123 (AArch64); count the set bits |
| macOS | `sysctlbyname("hw.logicalcpu")`, number 274 |
| Windows | `NtQuerySystemInformationEx` with the logical-processor-information class, relationship "group"; sum the active processors of all groups |

- The count is clamped to 1 … `WORKERS_MAX` (256).
- The environment variable `WORKERS=n` overrides the count and is clamped the
  same way. It is the only tuning input.
- On Windows the minimum system version distributes a process's threads over
  all processor groups by default, so no group assignment is made. A count
  taken from a single-group interface would be wrong on machines with more
  than 64 logical processors; the sum over groups is required.
- On processors with fast and slow cores all logical processors are used; the
  claim protocol below adapts to their speed.
- Linux control-group processor quotas are not read. A container that grants
  fewer processors than its affinity mask shows sets `WORKERS`.

## EXECUTOR

The executor is a fixed set of `width` threads: the main thread and
`width - 1` workers. Work is published on a job board. Any thread that has
nothing to do scans the board and helps.
The portable executor does not request worker affinity or partition jobs by
memory node. Affinity masks and processor sets imposed externally remain in
effect. In a native Greenfield guest, the kernel currently assigns each
generic worker to one CPU and does not migrate it; this does not bind jobs
to that CPU, since all workers can claim work from the board.

### Data

```c
typedef struct Job Job;
struct Job {
    bool (*help)(Job *j, Ctx *c, usize max);   // run up to max units; true if any ran
};

#define JOB_NONE   ((Job *)0)     // slot is free
#define JOB_DRAIN  ((Job *)1)     // slot is being retired

typedef struct {
    _Alignas(CACHE_LINE) Job *job;
    _Alignas(CACHE_LINE) u32 refs;
} Slot;

static Slot board[BOARD_SLOTS];            // BOARD_SLOTS = 64
static _Alignas(CACHE_LINE) u32 epoch;     // incremented whenever new work appears
static _Alignas(CACHE_LINE) u32 sleepers;  // workers inside wait32(&epoch, …)
static u32  width;                         // fixed at start
static Ctx *ctxs;                          // width entries, allocated from perm
```

A job lives on the stack of the thread that publishes it. A slot goes through
free → live → draining → free. `refs` counts the threads that have announced
interest in the slot. It has its own cache line so reference-count updates do
not invalidate the job-pointer line scanned by idle workers. A slot occupies
two cache lines.

### Worker

```c
static bool board_help(Ctx *c) {
    bool did = false;
    for (u32 i = 0; i < BOARD_SLOTS; i++) {
        if ((usize)load_relaxed(&board[i].job) <= 1) continue;
        fetch_add(&board[i].refs, 1);                       // A1
        Job *j = load(&board[i].job);                       // A2
        if ((usize)j > 1) did |= j->help(j, c, ~(usize)0);
        if (fetch_sub(&board[i].refs, 1) == 1 &&            // A3
            load(&board[i].job) == JOB_DRAIN)               // A4
            wake_all(&board[i].refs);
    }
    return did;
}

static void worker_main(void *arg) {
    Ctx *c = arg;
    for (;;) {
        u32 e = load(&epoch);                               // B1
        if (board_help(c)) continue;
        bool changed = false;
        for (u32 spin = 1; spin <= 64 && !changed; spin <<= 1) {
            for (u32 k = 0; k < spin; k++) cpu_relax();
            changed = load(&epoch) != e;
        }
        if (changed) continue;
        fetch_add(&sleepers, 1);                            // B2
        wait32(&epoch, e);                                  // B3
        fetch_sub(&sleepers, 1);
    }
}
```

### Publish, wake, retire

```c
static int board_publish(Job *j) {
    for (u32 i = 0; i < BOARD_SLOTS; i++) {
        Job *expect = JOB_NONE;
        if (load_relaxed(&board[i].job) == JOB_NONE && cas(&board[i].job, &expect, j)) {
            fetch_add(&epoch, 1);                           // C1
            return (int)i;
        }
    }
    return -1;                                              // board full: caller runs serially
}

static void board_wake(usize want) {
    u32 s = load(&sleepers);                                // C2
    if (s == 0 || want == 0) return;
    if (want >= s) wake_all(&epoch);
    else while (want--) wake_one(&epoch);
}

static void board_retire(int i) {
    store(&board[i].job, JOB_DRAIN);                        // D1
    u32 r;
    while ((r = load(&board[i].refs)) != 0)                 // D2
        wait32(&board[i].refs, r);
    store(&board[i].job, JOB_NONE);
}
```

The publisher always works on its own job before retiring it. A job therefore
makes progress even if no worker ever helps.

### Sleep and reclamation invariants

- **Sleep.** A worker executes B2 (write `sleepers`) and then B3 (the kernel
  reads `epoch`). A publisher executes C1 (write `epoch`) and then C2 (read
  `sleepers`). In any sequentially consistent order, either the kernel sees the
  new `epoch` and B3 does not sleep, or the publisher sees `sleepers > 0` and
  wakes. `e` was read at B1 before the scan, so work that the scan missed
  always has a later `epoch`.
- **Retire.** A helper executes A1 (write `refs`) and then A2 (read `job`). The
  publisher executes D1 (write `job`) and then D2 (read `refs`). Either the
  helper sees `JOB_DRAIN` and does not touch the job, or the publisher sees
  `refs > 0` and waits. The same holds for A3/A4 against D1/D2: the helper that
  drops `refs` to zero either sees `JOB_DRAIN` and wakes, or the publisher has
  not yet stored it and will read zero. The slot stays in `JOB_DRAIN` until
  `refs` is zero, so no other publisher can take it meanwhile.
- **Stale hints.** The first test in `board_help` is only a hint. A helper may
  act on an old value and execute A1 after the job it saw has been retired and
  the slot has been reused, so `refs` can be nonzero while the slot is free and
  a new job can be installed while such a reference exists. This is safe: the
  helper dereferences only what A2 returns. If A2 returns a live job, the
  reference taken at A1 already protects that job, whichever one it is. If A2
  returns `JOB_NONE` or `JOB_DRAIN`, nothing is dereferenced. Safety rests on
  A2 and on D2 waiting, not on a free slot having `refs == 0`.

`epoch` wraps after 2³² increments. The sleep protocol assumes fewer than 2³²
publications occur while a worker is between B1 and B3.

### Start

On the first parallel call that does not run inline, the calling thread, which
is the main thread, does the following in order:

1. Determine and clamp `width`.
2. Allocate `ctxs[width]` from `perm`, zeroed, and set `ctxs[i].worker = i`
   for every entry before starting any thread. Scratch pointers remain null.
3. Call `thread_start(worker_main, &ctxs[i])` for `i = 1 … width - 1`. Stop at
   the first failure and set `width` to the number of threads that exist.

A worker needs nothing but its `Ctx`; its scratch arenas are created on first
use. Start therefore cannot leave a half-initialized worker: a thread either
exists and is fully operational or was never counted. With `width == 1`
nothing is started and every parallel call runs inline.
The main thread keeps its startup `Ctx`, including any existing scratch
arenas, with `worker == 0`; the reserved `ctxs[0]` entry does not replace it.
If thread creation stops early, surviving workers keep their contiguous IDs
in `1 ... width - 1`.

## PAR_FOR

```c
typedef bool ParFn(void *arg, usize begin, usize end, Ctx *c);

bool par_for(Ctx *c, usize count, usize grain, ParFn *fn, void *arg);
```

Calls `fn` on disjoint ranges that together cover `[0, count)`, each at most
`grain` items long, and returns when all of them have returned. The result is
true if every call returned true.

```c
typedef struct {
    Job    job;
    ParFn *fn;
    void  *arg;
    usize  count, grain;
    _Alignas(CACHE_LINE) usize next;     // first unclaimed index
    _Alignas(CACHE_LINE) u32 stop;
} ParJob;

static bool par_help(Job *j, Ctx *c, usize max) {
    ParJob *p = (ParJob *)j;
    bool did = false;
    while (max--) {
        if (load_relaxed(&p->next) >= p->count) break;
        usize b = fetch_add(&p->next, p->grain);
        if (b >= p->count) break;
        usize e = b + p->grain;
        if (e > p->count) e = p->count;
        if (!p->fn(p->arg, b, e, c)) {
            store(&p->stop, 1);
            store(&p->next, p->count);       // no further claims
        }
        did = true;
    }
    return did;
}

bool par_for(Ctx *c, usize count, usize grain, ParFn *fn, void *arg) {
    if (grain == 0) {
        grain = count / (8 * executor_width());
        if (grain == 0) grain = 1;
    }
    if (count <= grain || executor_width() == 1)
        return par_serial(c, count, grain, fn, arg);
    executor_start();
    ParJob p = { {par_help}, fn, arg, count, grain, 0, 0 };
    int slot = board_publish(&p.job);
    if (slot < 0) return par_serial(c, count, grain, fn, arg);
    board_wake((count + grain - 1) / grain - 1);
    par_help(&p.job, c, ~(usize)0);
    board_retire(slot);
    return !p.stop;
}
```

`par_serial` calls `fn` on the same ranges in ascending order on the calling
thread and stops at the first false.

Semantics:

- **Chunks.** With an explicit `grain`, range boundaries are multiples of
  `grain` and do not depend on the worker count. `grain == 0` selects about
  eight chunks per thread; the boundaries then depend on the width.
- **Balance.** Chunks are claimed in ascending order by whichever thread is
  free. A slow chunk delays one thread by one chunk. Fast and slow cores take
  work in proportion to their speed.
- **Early stop.** A false return stops further claims. Chunks already claimed
  run to completion. Which chunks ran is not defined; only the boolean result
  is.
- **Nesting.** A body may call `par_for` or `par_stream`. The inner job is
  published like any other; the inner caller works on it itself and idle
  threads help. When the board is full, or every thread is busy, the inner call
  degenerates to a serial loop on the calling thread. No thread ever waits for
  a job that nobody is running.
- **Irregular tasks.** A set of unequal tasks is `par_for` over an array of
  task descriptors with `grain == 1`.
- **Limits.** `count + width × grain` must not overflow `usize`.

Output rules. A call that follows them is deterministic in the sense of T5:

- Results go to slots indexed by item, or by chunk (`begin / grain`) when the
  grain is explicit. The caller reads them after the call returns, in index
  order.
- Per-worker slots indexed by `c->worker` are allowed only for results whose
  combination does not depend on order or grouping: integer sums and counts,
  minimum and maximum, set union. They are not allowed for floating-point
  sums, for concatenation, or for anything "first".
- A body that can fail records the failure in the slot of its item or chunk.
  The caller finds the first failure by scanning the slots. The boolean result
  of `par_for` only says whether there was one.
- Temporary memory comes from `scratch_begin(c, 0)` and is released before the
  body returns.
- Output that must appear in order is produced by the caller after the call
  returns, from the per-index results.

## PAR_STREAM

`par_for` needs the item count up front and keeps all results until the end.
`par_stream` processes an input of unknown length in bounded memory and
delivers results in input order.

```c
typedef struct { void *data; usize len; u64 tag; } Item;

typedef struct {
    i32 (*source)(void *source_arg, Item *out, Arena *a);    // 1 item, 0 end of input, <0 error
    i32 (*map)(void *map_arg, Item *io, Arena *a, Ctx *c);   // 0 ok, <0 error
    i32 (*sink)(void *sink_arg, Item *in);                   // 0 continue, 1 stop, <0 error
    void *source_arg, *map_arg, *sink_arg;
    u32   window;          // 0 selects 4 × width; at most 1024
    usize item_reserve;    // reservation of each item arena
    usize item_limit;      // budget of each item arena; 0 means item_reserve
    void (*cleanup)(void *cleanup_arg, Item *item);   // optional; before every item reset
    void *cleanup_arg;
} Stream;

#define STREAM_NO_MEMORY ((i32)0x80000000)

i32 par_stream(Ctx *c, Stream *st);
```

Result of `par_stream`:

| Value | Meaning |
| --- | --- |
| 0 | `source` reported end of input and every item was delivered |
| 1 | `sink` asked to stop |
| negative | the first failure in input order: the code returned by `source`, `map` or `sink`, or `STREAM_NO_MEMORY` |

"First in input order" makes the result independent of the schedule. If `map`
fails for item 70 000 and item 60 000 exhausts its arena, the result is
`STREAM_NO_MEMORY`, `sink` has seen exactly items 0 to 59 999, and this is so
for every worker count. An error from `source` at position k is reported after
items 0 to k−1 have been delivered. Negative codes other than
`STREAM_NO_MEMORY` are defined by the program.

Stage contracts:

- `source`, `sink` and `cleanup` run on the calling thread only, never
  concurrently with each other or with themselves. Their argument objects
  may therefore be ordinary mutable state. `sink` sees items in the order
  `source` produced them.
- `map` runs on any thread, on up to `window` items at once. `map_arg` is
  shared by all of them: it is immutable, or every write to it follows SHARED
  STATE. `map` replaces the item in place. When the effective window is 1,
  mapping runs inline on the calling thread without publishing a stream job.
  Nested `par_for` calls from that mapper may still use the executor.
- Each ring slot owns one arena. `source` and `map` allocate the item's data
  from it; `cleanup` runs before it is reset after delivery or discard. A
  memory-only stream in steady state performs no memory system calls.
- `source` is not called while `window` items are outstanding. Memory use is
  bounded by `window × item_limit` for item-arena bump usage; arena headers,
  commit rounding, retained capacity, scratch and coordinator metadata are
  not additional payload budget.

### Resource cleanup

`cleanup` is optional only when no external resource survives a `source` or
`map` call. Otherwise it is required. Every invocation of `source` starts with
a zeroed `Item` and has exactly one matching `cleanup` call when the callback
is present:

- For a produced item, after `map` has returned or recovered and after `sink`
  if it was called, whether the item succeeded, failed or was discarded.
- For a source attempt returning end-of-input or an error, immediately after
  that return, even if it constructed only part of an item.

Cleanup runs while the item arena and its records are still valid, before any
reset or destruction. It sees no mapper still using that item. It may overlap
mapping of other items, so it must not access their state.

Resource records are reachable from the `Item`, not from a mapper's stack or
scratch. Allocate and initialize a record before acquiring a resource, then
record the acquired resource before the next allocation or other recoverable
operation. Replacing `item.data` must preserve access to all such records.
Every partial state is cleanup-safe. A sink taking ownership of a resource
removes it from the item's records; cleanup releases only what remains.

`cleanup` cannot allocate, start parallel work or take a recover jump. It
handles any release error explicitly; an unrecoverable cleanup error calls
`die`, rather than being hidden behind the stream's earlier result. Cleanup
does not change the ordered `source`/`map`/`sink` result protocol. A callback
must not leave an asynchronous release outstanding when it returns.

Allocation failure in `map`: the thread that runs `map` installs a recover
point on its own stack for exactly the duration of the call, as rule R2 of
[memory](memory.md) requires. Exhausting the item arena therefore fails that
item with `STREAM_NO_MEMORY` and does not end the process. `map` follows rule
R5: it holds no resource other than item-arena memory across an allocation, or
records it where `cleanup` can release it, including after a recover jump.
Scratch exhaustion still follows the scratch arena's own failure policy; this
wrapper recovers exhaustion of the item arena, not every allocation in `map`.

While `source` runs, the item arena has no recover point, so exhausting it
there is fatal. A source that can meet oversized input checks the size against
`item_limit` and returns an error code instead.

### Slot states

Slot `k % window` holds item `k`. Its state follows from three counters and
one flag:

| State | Condition | Owner | Entered by |
| --- | --- | --- | --- |
| EMPTY | `k >= filled` | coordinator | coordinator advancing `head` past the previous item in this slot |
| SOURCED | `claim <= k < filled` | nobody | coordinator: `store(&filled, batch_end)` after `source` wrote every item in the batch |
| MAPPING | `k < claim`, `done == 0` | the thread whose `cas` on `claim` succeeded | that `cas` |
| DONE | `done == 1`, `k >= head` | coordinator | mapping thread: `store_release(&done, 1)` after writing `status` and the item |

Each transition is published by exactly one atomic operation, and each state
has at most one owner. One `filled` store may publish several sourced slots.
A produced item's arena is reset only by the
coordinator, only from DONE and after cleanup. Every produced item reaches
DONE exactly once and is then either delivered to `sink` or discarded.
An unsuccessful source attempt is never published; the coordinator cleans it
up and resets its arena directly.

### Algorithm

```c
typedef struct { _Alignas(CACHE_LINE) Item item; Arena *arena; u32 done; i32 status; } StreamSlot;

typedef struct {
    Job         job;
    Stream     *st;
    StreamSlot *ring;
    u32         window;
    _Alignas(CACHE_LINE) usize claim;    // next item for map
    _Alignas(CACHE_LINE) usize filled;   // items produced; written by the coordinator only
    _Alignas(CACHE_LINE) u32 signal;     // completion sequence; low bit is the wake token
} StreamJob;

static __attribute__((noinline)) i32 stream_run_map(Stream *st, StreamSlot *sl, Ctx *c) {
    Recover r;
    volatile ScratchMarks scratch = scratch_marks(c);
    i32 status;
    sl->arena->recover = &r;
    if (recover_save(&r) == 0) {
        status = st->map(st->map_arg, &sl->item, sl->arena, c);
    } else {
        status = STREAM_NO_MEMORY;
    }
    scratch_restore(c, scratch);
    sl->arena->recover = 0;
    return status;
}

static bool stream_help(Job *j, Ctx *c, usize max) {
    StreamJob *s = (StreamJob *)j;
    bool did = false;
    while (max) {
        usize k = load(&s->claim);
        if (k >= load(&s->filled)) break;
        if (!cas(&s->claim, &k, k + 1)) continue;
        StreamSlot *sl = &s->ring[k % s->window];
        sl->status = stream_run_map(s->st, sl, c);
        store_release(&sl->done, 1);
        u32 previous = fetch_add(&s->signal, 2);            // E1
        if (previous & 1) {
            u32 expected = previous + 2;
            if (cas(&s->signal, &expected, expected & ~1u))
                wake_one(&s->signal);                      // E2
        }
        did = true;
        max--;
    }
    return did;
}
```

The calling thread is the coordinator:

```c
i32 par_stream(Ctx *c, Stream *st) {
    /* W = window, clamped; ring[W] from scratch; create item arenas and shrink W
       to the number that could be reserved (fatal if none); slot = published
       board index, or -1 when W == 1 or otherwise running inline */
    i32 result = 0, src = 1;
    usize head = 0, filled = 0;
    for (;;) {
        u32 sig = load(&s.signal);
        bool progress = false;
        while (head < filled && load_acquire(&ring[head % W].done)) {  // deliver in order
            StreamSlot *sl = &ring[head % W];
            if (result == 0) {
                if (sl->status < 0) result = sl->status;
                else                result = st->sink(st->sink_arg, &sl->item);
            }
            if (st->cleanup) st->cleanup(st->cleanup_arg, &sl->item);
            arena_reset(sl->arena);
            head++; progress = true;
        }
        usize batch_begin = filled;
        while (src == 1 && result == 0 && filled - head < W) {         // refill
            StreamSlot *sl = &ring[filled % W];
            sl->done = 0;
            sl->item = (Item){0};
            src = st->source(st->source_arg, &sl->item, sl->arena);
            if (src != 1) {
                if (st->cleanup) st->cleanup(st->cleanup_arg, &sl->item);
                arena_reset(sl->arena);
                break;
            }
            filled++;
            progress = true;
        }
        if (filled != batch_begin) {
            store(&s.filled, filled);
            if (slot >= 0) {
                fetch_add(&epoch, 1);                                // C1
                usize queued = filled - load(&s.claim);
                usize helpers = executor_width() - 1;
                usize awake = helpers - min_size(load(&sleepers), helpers);
                if (queued > awake + 1)
                    board_wake(queued - awake - 1);                   // C2 inside
            }
        }
        if ((src != 1 || result != 0) && head == filled) break;
        if (progress) continue;
        if (stream_help(&s.job, c, 1)) continue;                       // map one item itself
        if (cas(&s.signal, &sig, sig | 1u)) {                           // F1
            wait32(&s.signal, sig | 1u);                               // F2
        }
    }
    /* retire the job, destroy the item arenas, rewind scratch */
    return result != 0 ? result : (src < 0 ? src : 0);
}
```

The refill loop builds a batch of at most `W` items before publishing its
successful prefix with one `filled` store. A nonempty published batch then
increments `epoch` once. The coordinator estimates awake helpers from the
executor width and sleeper count, reserves one queued item for itself, and
wakes only for queued items exceeding that estimated capacity.
`board_wake` limits actual wakes to the sleepers. Empty batches and inline
execution do not announce work to the board. If source reports end-of-input
or an error partway through refill, the successful prefix is still published
and announced before testing for termination.

Publishing `filled` before C1, and executing C1 before C2, preserves the
executor's epoch ordering. A wake-capacity estimate may be stale or count a
helper occupied by another job. The coordinator still maps unclaimed items
itself before waiting, so it does not depend on that estimate for progress.
Delaying publication until the refill ends is a valid schedule at every width.

Completion publication uses release/acquire, not the global SC order. The
mapper's item and status writes precede `store_release(&done, 1)`; a
coordinator observing 1 with `load_acquire` therefore sees those writes before
calling the sink, cleanup or reset. Clearing `done` to zero happens while the
coordinator owns the slot, before the next `filled` publication; a new mapper
acquires that publication before touching the slot. No previous mapper
accesses the slot after publishing `done`.

The mapper still increments `signal` with a sequentially consistent operation
after publishing `done`. If the coordinator reads that new signal value, the
completion store happens before its subsequent check of `done`. Otherwise
the changed signal prevents sleeping or triggers a wake through E/F.

`signal` combines a completion sequence with a low-bit wake token. E1 advances
the sequence by two. F1 arms the token only if the signal still equals the
value read before checking completions and trying to help. An intervening
completion makes F1 fail. A completion observing the token attempts to clear
it for its exact sequence value and only the successful clearer calls E2.
Clearing the token changes the kernel's expected word as well, so even a
delayed completion cannot disarm a newer wait without preventing that wait
or waking it. If a newer completion makes the clearing CAS fail, that newer
completion observes the still-armed token and takes responsibility for
notification. Spurious wake-ups may leave the token armed.

The sequence wraps after 2³¹ completions. F1 assumes fewer than 2³¹
completions between the coordinator's signal read and token-arm operation.

Once `result` is nonzero, no further items are produced or delivered. Up to
`window` items already produced are still mapped, cleaned up and then
discarded. An item's cleanup is never delegated to its sink.

With `width == 1` the same loop runs without publishing: the coordinator
produces up to `window` items and maps and delivers them itself.

### Nested parallel calls

`map` may call `par_for`, but nested bodies must not allocate from, reset,
transfer or replace the enclosing item's arena or its recover point.
Allocate disjoint output blocks from that arena before the nested call;
bodies write their assigned blocks and use their own `Ctx` scratch.
Alternatively give each nested task a separate allocator with its own
recover point and return any failure normally. After the nested call has
fully returned, `map` may allocate from its item arena again or return an
error. These restrictions apply at width 1 as well as in parallel (R2/R7).

## SHARED STATE

Shared mutable state uses atomic counters or locks as specified below.

Counters use `fetch_add` on a word that is alone on its cache line.

A lock is one word. Zero is unlocked, so a zeroed structure needs no
initialization. It is not recursive, has no owner and no destructor.

```c
typedef struct { u32 s; } Lock;     // 0 free, 1 held, 2 held with waiters

void lock(Lock *l) {
    u32 v = 0;
    if (cas(&l->s, &v, 1)) return;
    if (v != 2) v = __atomic_exchange_n(&l->s, 2, __ATOMIC_SEQ_CST);
    while (v != 0) {
        wait32(&l->s, 2);
        v = __atomic_exchange_n(&l->s, 2, __ATOMIC_SEQ_CST);
    }
}

void unlock(Lock *l) {
    if (__atomic_exchange_n(&l->s, 0, __ATOMIC_SEQ_CST) == 2) wake_one(&l->s);
}
```

Rules: a lock protects data, not code, and is declared next to that data. No
lock is held across a parallel call, an allocation that can fail over to a
recover point, or an I/O wait. Two locks are never held at once.

Global state that is initialized lazily is initialized on the main thread
before the first parallel call.

## I/O

I/O concurrency is completion-based: the program submits an operation with its
buffer and later receives the finished operation. Readiness notification is
not part of the interface.

```c
typedef struct IoOp IoOp;
struct IoOp {
    u32   kind;      // IO_READ IO_WRITE IO_RECV IO_SEND IO_ACCEPT IO_CONNECT
                     // IO_CLOSE IO_SYNC IO_TIMER IO_CANCEL IO_POST
    u32   state;     // IO_IDLE, IO_PENDING, IO_DONE; written by the implementation
    i32   status;    // 0, or a negative IO_ERR code; valid in IO_DONE
    u32   len;       // buffer length
    u64   result;    // bytes transferred; the new handle for IO_ACCEPT
    u64   handle;
    void *buf;       // the buffer; the target operation for IO_CANCEL
    u64   offset;    // file position; absolute deadline for IO_TIMER
    void *user;
    IoOp *next;      // used by the implementation
    u64   os[2];     // backend storage
};

Io  *io_create(Arena *a, u32 depth);
bool io_submit(Io *io, IoOp *op);              // false: applicable capacity reached; nothing submitted
u32  io_wait(Io *io, IoOp **done, u32 max);    // blocks for at least one completion
u32  io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline); // zero on monotonic deadline
void io_post(Io *io, IoOp *op);                // from any thread; op arrives as a completion
u64  io_now(void);                             // monotonic nanoseconds
```

### Operation lifecycle

`io_wait_until` uses an absolute monotonic deadline, with zero meaning no
deadline. It does not submit, cancel, or retire any operation on timeout.

```
IO_IDLE --io_submit returns true--> IO_PENDING --returned by io_wait--> IO_DONE --caller reuses--> IO_IDLE
```

- **Exactly once.** Every operation for which `io_submit` returned true is
  returned by `io_wait` exactly once, with `state == IO_DONE`. No other path
  ends an operation.
- **Ownership.** While an operation is `IO_PENDING`, the `IoOp` and its buffer
  belong to the implementation. The caller neither reads nor writes them and
  keeps both alive.
- **Depth.** `depth` is positive and bounds ordinary submitted operations,
  excluding `IO_CANCEL`. One additional control slot is reserved exclusively
  for cancellation, including its completion. An ordinary submission returns
  false at `depth`; a cancel submission returns false only while that control
  slot is occupied. Capacity is returned when the corresponding completion is
  delivered by `io_wait`, not merely when the kernel finishes the operation.
  The caller drains completions and retries on false.
  Queue sizes and their arithmetic are checked at creation, with space for
  ordinary operations, the reserved control operation and backend wake
  machinery. Ordinary traffic and `io_post` wakes cannot consume cancellation
  capacity.
- **Invalid submissions** (unknown kind, state not `IO_IDLE`) are fatal errors.
- **Status and count are separate.** `status` is zero or one of a small set of
  codes: `IO_ERR_CANCELLED`, `IO_ERR_CLOSED` (peer closed or reset),
  `IO_ERR_ACCESS`, `IO_ERR_NO_SPACE`, `IO_ERR_UNSUPPORTED`, `IO_ERR_OTHER`. For
  `IO_ERR_OTHER` the system's own code is in `os[1]`. `result` is 64 bits, so a
  full 4 GiB buffer is representable.
- **Partial transfers are normal.** `IO_READ`, `IO_WRITE`, `IO_RECV` and
  `IO_SEND` complete with `result <= len`. The implementation does not retry to
  fill the buffer. A read with `status == 0` and `result == 0` is end of file
  or an orderly close by the peer.
- **Cancel.** `IO_CANCEL` names its target in `buf`. The target still completes
  exactly once: with its normal result if it finished first, otherwise with
  `IO_ERR_CANCELLED`. In those two cases the cancel operation itself completes
  with status 0. An unexpected backend cancellation failure is instead
  reported on the cancel operation with an error status; it does not end the
  target's lifetime.
  A target is an ordinary operation submitted to this same `Io` and not yet
  returned by `io_wait`; it cannot be another cancel or a posted completion.
  Invalid targets or a second outstanding cancel for the same target are
  fatal errors. The caller may name the target without accessing its pending
  fields; the implementation checks its own pending-operation records.
  Submitting the reserved cancel must not wait for an ordinary operation to
  complete or require ordinary depth to become available. Its completion
  acknowledges the cancellation attempt; it is not delayed until the target's
  completion is returned to the caller. If the control slot is occupied,
  draining the previous cancel completion allows the next cancel even while
  ordinary depth remains full.
  Target and cancel completions may arrive in either order. The target's
  buffer is reusable after its own completion, but its `IoOp` storage is not
  reused or released until both completions have been delivered.
- **Close.** `IO_CLOSE` is submitted only for a handle with no pending
  operation. A program that wants to close early cancels the pending
  operations and closes after their completions. The kernels disagree about
  what a close does to operations in flight; this rule removes the
  disagreement.
- **Timers.** `IO_TIMER` completes when `io_now()` reaches `offset`. Timers
  are a binary min-heap inside the `Io` on all systems; the kernel wait is
  given the earliest deadline as its timeout.
- **Threads.** An `Io` belongs to one thread. Only `io_post` may be called
  from others. It pushes the operation onto an atomic singly linked list in
  the `Io` and wakes the owner; the operation is then returned by `io_wait`
  like any other. Post wakes are coalesced to at most one outstanding internal
  wake operation per `Io`; posted items stay on the list rather than consuming
  reserved cancellation queue entries.

### Backends

The current Linux Docs backend uses `epoll` for hosts without `io_uring`.
It attempts socket operations nonblocking and retries them inside
`io_wait` when ready. Each descriptor has at most one pending read side
and one pending write side. Regular-file operations run synchronously
at submit time and are still returned as completions. A timed wait
rounds its remaining timeout up to milliseconds and rechecks the
monotonic deadline. Like the current macOS implementation, this is a
subset of the interface: `IO_CONNECT`, `IO_TIMER`, and `io_post` are
not implemented.

| | Linux (`io_uring`, planned) | Windows | macOS |
| --- | --- | --- | --- |
| Object | `io_uring_setup` (425) with `SINGLE_ISSUER \| DEFER_TASKRUN`; rings mapped with `mmap` | `NtCreateIoCompletion` | `kqueue` (362) |
| Submit | write a submission entry with `user_data = op` | `NtReadFile` / `NtWriteFile` with `ApcContext = op` and `&op->os` as the `IO_STATUS_BLOCK` | try the operation non-blocking; if it would block, register a one-shot `EVFILT_READ` or `EVFILT_WRITE` with `udata = op` |
| Wait | `io_uring_enter` (426) with `GETEVENTS` and a timeout | `NtRemoveIoCompletionEx` | `kevent` (363), then retry the operations that became ready |
| Regular files | native | native | executed synchronously at submit; kernel asynchronous file I/O cannot report through `kqueue` |
| Cancel | `ASYNC_CANCEL` | `NtCancelIoFileEx` | delete the registration, complete with `IO_ERR_CANCELLED` |
| Wake for `io_post` | write to an `eventfd` that the ring reads | `NtSetIoCompletion` | `EVFILT_USER` with `NOTE_TRIGGER` |
| `io_now` | `clock_gettime(CLOCK_MONOTONIC)` | `NtQueryPerformanceCounter` | the virtual counter register, scaled |

Obligations per backend:

- **Linux.** `DEFER_TASKRUN` requires `SINGLE_ISSUER`, and completions are
  processed only when the owning thread calls `io_uring_enter` with
  `GETEVENTS`; no other thread may submit to or wait on the ring. The wait
  timeout uses the extended-argument form of `io_uring_enter`. Reserve
  submission space for the cancel and internal wake operation; flush queued
  ordinary submissions without waiting for their completion if necessary to
  submit the cancel. The completion queue has at least
  `2 × (depth + 1) + 2` entries, including control and internal wake headroom.
  This capacity rule does not permit extra completions to escape the
  exactly-once operation protocol.
- **Windows.** The `IO_STATUS_BLOCK` that `NtReadFile` and `NtWriteFile`
  require lives in `op->os` and so has the lifetime of the operation. Its
  status and byte count are copied to `status` and `result` when the
  completion is dequeued. A handle is associated with the completion object
  once, with `NtSetInformationFile`. Socket operations (`IO_RECV`, `IO_SEND`,
  `IO_ACCEPT`, `IO_CONNECT`) are not specified here; they require the system's
  socket driver interface, which needs a document of its own. Until that
  exists, an implementation completes them with `IO_ERR_UNSUPPORTED`.
- **macOS.** A registration and the retry it triggers count as one pending
  operation. Regular-file operations complete inside `io_submit` and are
  returned by the next `io_wait`.

### I/O patterns

Two patterns are specified. They differ in what T9 calls the exception.

**Loop on the main thread.** The main thread owns one `Io` and runs the event
loop outside any parallel call. A handler that needs processors calls
`par_for`; all executor threads are available to it. The loop does not turn
while the call runs, so this fits tools and services whose processor-heavy
steps are short or rare.

**Loop per thread.** A server runs `par_for(c, k, 1, serve, state)`, where each
of the `k` chunks is an event loop that returns only when a stop word is set.
Each loop thread owns its `Io`, a pool of connection state and the request
arenas, and shares nothing. On Linux each loop has its own listening socket
with `SO_REUSEPORT`; elsewhere one loop accepts and hands connections over with
`io_post`.

This is the declared exception to T9, with these consequences:

- A thread inside `serve` is not available to the executor. With `k == width`
  the executor has no idle thread, and a `par_for` called from a handler runs
  inline on that handler's thread. That is the intended behaviour of a
  shared-nothing server: a request stays on the core that accepted it.
- A server whose requests need multi-core bursts chooses `k < width`. The
  remaining `width - k` threads stay idle on the board and help any job a
  handler publishes.
- `serve` is the only kind of body that may block on external events.

## SIGNALS AND EXIT

Signals (Linux, macOS):

- Startup sets `SIGPIPE` to ignored. Write errors are returned to the caller.
- No signal handler runs program logic. A program that wants an orderly stop
  blocks `SIGINT` and `SIGTERM` before the executor starts, so that every
  thread inherits the mask, and receives them through its `Io`: `signalfd` on
  Linux, `EVFILT_SIGNAL` on macOS.
- Faults are not handled. A guard-page hit or an invalid access ends the
  process.

Exit:

- The process ends with `exit_group` (Linux 231 / 94), `exit` (macOS 1) or
  `NtTerminateProcess((HANDLE)-1, status)`. The kernel ends all threads.
  Nothing is joined, destroyed or released first.
- Only the main thread ends the process normally, after it has written all
  output.
- `die(message)` may be called from any thread: one write of one line to the
  error stream, then process exit with a nonzero status.

## CONSTANTS

| Name | Value |
| --- | --- |
| `WORKERS_MAX` | 256 |
| `BOARD_SLOTS` | 64 |
| `CACHE_LINE` | 64 (x86-64), 128 (AArch64) |
| `STACK_SIZE` | 8 MiB |
| worker spin before sleep | 7 rounds of 1, 2, …, 64 `cpu_relax` |
| default `grain` | `count / (8 × width)`, at least 1 |
| default stream window | `4 × width`, at most 1024 |
| scratch arenas per thread | up to 2 × 16 GiB reserved, created on first use |

Raising `WORKERS_MAX` requires re-checking the address space budget in
[memory](memory.md).

## VERIFICATION

The [conformance regression checks](workzone/implementation.md#conformance-regression-checks)
automate a subset of these requirements.

Required tests. Each runs at `WORKERS=1`, at the machine's width and at four
times the machine's width, on x86-64 and on AArch64.

1. `par_for` over several million items: every index is visited exactly once
   and the result equals the serial result.
2. 200 000 consecutive jobs of 64 items with `grain == 1`: exercises publish,
   sleep, wake and retire at the highest rate.
3. Nested `par_for`: 64 outer items, each running an inner loop of 4096;
   sums match.
4. Early stop: the call returns false and only a fraction of the chunks ran.
5. `par_stream` with 200 000 items of uneven cost: `sink` sees every tag in
   order and the checksum equals the serial one.
6. `par_stream` failures, each checked for the result code and for the exact
   number of items delivered: `map` returns an error; `map` exhausts the item
   budget on a worker thread; `sink` stops; `source` fails; two failures at
   different positions. After each, scratch arenas are back at their entry
   marks and the process continues. Repeat with zero, one and two scratch
   arenas present before mapping, with first-use scratch creation immediately
   before exhaustion and with non-base entry marks. Newly created scratch
   arenas end at `ARENA_HEADER`.
7. Lock: two counters incremented under one lock from all threads stay equal.
8. Thread start failure after some threads exist: `width` equals the number
   started and all tests pass at that width. Every worker sees its initialized,
   unique ID in `1 ... width - 1` before entering its body; main uses ID 0.
   Per-worker result slots remain distinct, including after partial startup
   failure, and startup preserves the main thread's existing scratch arenas.
9. `WORKERS=0`, `WORKERS=100000`: clamped.
10. I/O: an operation cancelled while it completes is returned exactly once
    with one of the two permitted statuses; `io_submit` beyond `depth` returns
    false and succeeds after an `io_wait`; a short read is reported as such.
    At `depth == 1`, submit a receive with no incoming data and then cancel
    without freeing ordinary depth: cancellation is accepted and both
    completions arrive within the test deadline. At full ordinary depth,
    cancel several targets using the control slot in succession; test both
    completion orders, control-slot backpressure and backend cancel errors.
    Keep each target's `IoOp` alive until both completions are delivered.
11. Server pattern with `k < width`: a handler's `par_for` is helped by the
    idle threads; with `k == width` it runs inline.
12. Every test is wrapped in a time limit. A hang is a failure and the board
    state is dumped.
13. A debug build inserts a random `cpu_relax` loop or a yield at each labelled
    point (A1–A4, B1–B3, C1–C2, D1–D2, E1–E2, F1–F2) to widen the interleavings.
14. Counters near wrap: `epoch` and `signal` are started at 2³² − 1000 in a
    test build and tests 1 to 6 pass.
15. Windows: on a machine with more than 64 logical processors, `width` equals
    the total and threads run in every group.
16. macOS: with the version gate forced closed, every test passes at width 1.
17. A binary that never calls `par_for`, `par_stream` or `io_create` contains
    no executor or I/O code after section-level dead-code elimination.
18. Stream cleanup: track live external resources per source attempt and
    require exactly one cleanup before its arena reset. Cover normal delivery,
    a failed map, item exhaustion after acquisition, a later successful map
    discarded because an earlier item failed, sink stop/error, and a partial
    source returning error or end-of-input. Include sink ownership transfer;
    no resource is leaked or released twice. Callbacks see zeroed new items,
    valid resource records and no mapper still using that item.
19. Nested stream mapping: preallocate indexed output blocks in the item arena,
    run `par_for` using those blocks and per-thread scratch, and compare with
    serial output. After the nested call returns, exhaust the item arena:
    recovery leaves no published inner job or outstanding helper reference.
20. Check layouts at both cache-line sizes: each board slot occupies two
    lines, its job pointer and reference count have different line indices,
    and the independently contended `ParJob` and `StreamJob` words have
    distinct line indices. Do not rely on enclosing-structure alignment alone.
21. Stream refill batching: at window 1 and larger windows, including ring
    wrap, publish every successful item exactly once. Cover source end/error
    after a partial refill; that prefix must still reach map and ordered
    delivery. Instrument one epoch increment and one wake decision per
    nonempty published batch, none for empty batches or inline execution.
    Park workers around C1/C2 and require progress within the test deadline.
    At effective window 1, require every map on the original calling thread;
    also cover nested parallel maps, recovery and all cleanup/error paths.
22. Completion publication on AArch64: repeatedly fill every item with a tag
    and checksum before the release store, acquire it on the coordinator,
    then clean up, reset and reuse the arena immediately. Insert scheduling
    delays before and after the release/acquire operations and require no
    stale payload or status across ring wrap. Run with sleeping coordinators
    as well as spinning workers to exercise the unchanged E/F protocol.

## SEE ALSO

- [Memory specification](memory.md)
- [Non-normative implementation notes](workzone/implementation.md)
- [Benchmark tools and results](workzone/benchmarks.md)
- [Design rationale](workzone/design-notes.md)
