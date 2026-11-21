# Design rationale and performance guidance

This document records rationale, sizing estimates and possible extensions.
It is not normative. The specifications are [memory](../memory.md) and
[threading](../threading.md). Observed measurements are in
[benchmarks](benchmarks.md); implementation status is in
[implementation](implementation.md).
The [application tutorial](../tutorial/README.md) turns these choices into
buildable C11 examples using the current public API.

## Memory design choices

- **Allocation failure is a non-local exit, not a return value.** Returning a
  status puts a failure branch at every allocation and through every function
  between it and the request boundary; those branches are rarely exercised and
  each is a place to leak or to continue on bad data. Reserving a request's
  whole budget up front does not replace it, because the sizes are not known
  before the work is done. The recover point confines failure handling to one
  small function per lifetime. Its cost is rules R1-R7 and about forty lines of
  assembly per ABI. It does not require giving up shadow stacks, return-address
  signing or stack canaries.
- **Pool handles stay 8 bytes.** A 64-bit generation would double the handle.
  Parity plus retirement gives the same guarantee: a stale handle never becomes
  valid again. The price is that one slot leaves circulation after 2^31 reuses.
- **Heap classes are fixed regions, not extents with a lookup table.** A fixed
  region turns "which class owns this address" into one shift, which is what
  makes locating the out-of-line size record cheap. Two bytes per slot
  encode the difference from the class size and enforce exact-size and
  live-state validation without an in-band header; arenas pay none of that
  cost. The capacity limit is explicit and chosen at creation. Extents could
  return wholly free runs to the kernel; that needs a lookup structure on
  every free and bookkeeping per extent. The heap is the allocator of last
  resort here, so it stays simple; data with phases belongs in arenas, which
  do return memory.
- **Sizes are passed to `heap_free`.** The caller always knows the size, the
  check in `heap_owns` catches a wrong one, and no header has to be read or
  trusted.
- **One hardware baseline per architecture, no run-time dispatch.** The
  baselines exist so that atomics and bit operations are inline. Dispatching
  among several implementations at startup adds indirect calls, code size and
  paths that most test machines never execute. A faster variant for newer
  processors is a second build with a higher `-march`, not a mechanism inside
  the program. `rep movsb` was selected for large copies to avoid a separate
  vector-state implementation at the baseline.
- **Constant alignment checks.** An alignment check can be eliminated when
  its argument is a compile-time constant. This is a compiler optimization,
  not an exception to the arena's required alignment validation.
- **The macOS system call boundary** has platform-specific risks described
  in the [specification](../memory.md#stability-of-the-boundary) and observed
  behavior recorded in [implementation](implementation.md#macos-startup-investigation-and-compatibility).

## Atomic-ordering rationale

Sequential consistency keeps the sleep and reclamation proofs in terms of
one total order. Per-item publication has a separate happens-before proof.

The original cost rationale was that an x86-64 atomic add or compare-and-swap
uses the same locked instruction for every ordering, whereas a sequentially
consistent store uses an exchange instead of a move. The protocols perform
stores once per job or stream item, not once per element. AArch64's baseline
provides inline atomic instructions. These instruction-level observations do
not establish end-to-end costs or prove that waking a sleeping worker always
dominates; actual measurements are recorded separately.

`isb` was selected instead of `yield` for AArch64 spin back-off. The intended
property is a noticeable delay without a full-speed empty loop, analogous to
`pause` on x86-64. `yield` is a scheduling hint and can execute as a no-op on
cores without relevant simultaneous-multithreading behavior. The original
expectation was that `isb` would take longer than an ordinary instruction
without changing user-visible program state. Its timing remains
processor-dependent; the fixed number of spin rounds is a tuning point.

## Threading design choices

- **One claim counter per job instead of a deque per worker.** Loops and task
  arrays are the workloads. A shared counter balances them with one atomic add
  per chunk, preserves ascending order for read-ahead, and has two small
  ordering arguments instead of a lock-free deque. Recursive divide-and-conquer
  is expressed as nested `par_for` calls.
- **No pinning.** The design avoids a policy that assumes one program owns
  the machine; tools may run simultaneously in pipelines and builds. Affinity
  masks and processor sets imposed from outside are enforced by the kernel.
- **Sequentially consistent atomics and `isb` as the spin instruction:**
  see the rationale above.
- **Event loops on executor threads.** A separate set would need its own
  creation path, `Ctx` numbering and a rule for how the two sets share
  processors. Choosing the number of loops, `k`, expresses the split with
  one executor.
- **Completion-based I/O.** It is the native model of two of the three kernels
  and can be emulated on the third. Readiness does not exist for regular
  files, so the opposite choice could not cover file I/O.
- **No join.** Threads are never destroyed, so there is no exit notification,
  no stack release and no thread handle on any system.
- **No thread-local storage for application state.** An explicit pointer
  avoids compiler TLS setup on three ABIs. The macOS existing-registration
  exception in the prototype is documented separately.
- **Stream failures are reported in input order,** not in the order they
  happen. The first-detected failure would differ from run to run; the
  first-in-order failure is a property of the input.

## Initial cost estimates

These are sizing estimates from the design, not measured guarantees for every
2026 processor. Measure end-to-end throughput and tail latency across worker
counts with production validation and cleanup enabled; report the compiler,
hardware, input and binary size. Dependency restrictions alone establish no
speedup.

| Operation | Estimated cost |
| --- | --- |
| Claim one chunk | one atomic add, tens of nanoseconds when contended |
| Publish and retire a job while the workers are still spinning | a few atomic operations, usually no system call |
| Publish and retire a job that wakes sleeping workers | several microseconds |
| Hand one stream item to a sleeping worker and back | several microseconds |

The original sizing guidance was:

- Run a `par_for` inline below roughly 100 microseconds of total work, by
  selecting `grain` so that `count <= grain`.
- Aim for at least 20 microseconds per chunk.
- Keep the shared claim rate, `width` divided by chunk duration, below about
  one million per second: at 64 threads this means chunks of 64 microseconds
  or more.
- Aim for at least 50 microseconds of `map` work per stream item; for byte
  streams, consider blocks of 64 KiB to a few MiB.

These thresholds are workload guidance, not API preconditions or automatic
scheduling-policy thresholds. The initial expectation that the default grain
would suffice for any worthwhile parallel loop requires measurement.

For a seekable input, a low-cost `source` can emit an offset/length descriptor
and leave the read to `map`. For a pipe, `source` can read one block. Batching
publication delays mapping until refill ends, so source cost also affects
parallel overlap.

## Scaling considerations and possible extensions

The executor was designed primarily for one processor package with up to
about 64 threads. Correctness is specified up to `WORKERS_MAX`, independently
of that performance target.

- **One claim counter per job.** Contending claims transfer ownership of one
  cache line among cores. Very small explicit chunks on wide machines can be
  limited by this.
- **No placement.** Threads are not pinned and jobs are not partitioned by
  memory node. First-touch placement associates pages with the thread that
  first uses them, but an unpinned thread may migrate and another node's
  thread may claim a chunk.
- **One board.** An idle thread scans 64 slots. Concurrent nested jobs share
  scan and wake-up activity.

A possible multi-package extension would keep the API but use one claim
counter per memory node, claim locally before stealing from other nodes,
and place threads per node at startup without hard pinning. This is not
specified or implemented. The original development machines did not provide
the topology needed to validate that policy.
