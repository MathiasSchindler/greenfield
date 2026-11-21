# Native runtime versus libc and pthreads

This is a non-normative experiment and optimization assessment, not a change
to the [memory](../memory.md) or [threading](../threading.md) specification.
The [existing benchmarks](benchmarks.md) describe the native workloads.
The [refreshed comparison](#refreshed-comparison-with-full-lto) includes the
optimized memory primitives and both non-LTO and full-LTO project builds.
The subsequent [PGO and medium-size tuning](benchmarks.md#pgo-and-medium-size-primitive-measurements)
records newer controlled assembly comparisons and held-out PGO/libc results,
including regressions; it supersedes the medium-size primitive timings here.
The later [diagnostics-guided stream change](diagnostics.md#first-evidence-driven-change)
removes the single-item parallel-window handoff measured in the tables below.
The original measurements later in this document precede the
[primitive and linker optimizations](benchmarks.md#primitive-and-linker-optimization-measurements);
their executable sizes and primitive timings are historical baseline values.

## What a conventional program looks like

[bench_hosted.c](../../src/tools/bench_hosted.c) is a separate, opt-in C11
program using supported macOS system-library APIs:

- Ordinary `main`, system startup and the platform linker.
- `malloc`, `calloc`, `aligned_alloc`, `free` and library `memcpy`.
- A persistent pthread pool, mutex and condition variables; the calling
  thread participates, so width 8 means seven helpers plus the caller.
- Either dynamic atomic chunk claiming or static contiguous partitions of
  the same chunk set.
- A bounded, ordered stream that allocates each payload and temporary buffer,
  maps a batch in parallel, then consumes and frees it in input order.
- `clock_gettime(CLOCK_UPTIME_RAW)`, `nanosleep`, `printf` and diagnostics.

It does not link the project runtime. The production tools remain
freestanding; `make all` and their import audits do not include this baseline.
On macOS this conventional executable links dynamically to
`/usr/lib/libSystem.B.dylib`. It is not a static-libc comparison: a supported
static libSystem build is not available. The project tools also use dyld,
which implicitly initializes libSystem despite their lack of explicit imports;
see the [loader boundary](implementation.md#macos-startup-investigation-and-compatibility).

## Reproduction and comparability

```sh
make all hosted-bench audit CC=/opt/homebrew/opt/llvm/bin/clang
CC=/opt/homebrew/opt/llvm/bin/clang timeout 600 \
  sh src/tools/compare_macos.sh build/macos/aarch64/results-comparison-new
```

The output directory must not already exist. Append `--quick` for a smaller
one-round smoke test, not for the results below. To include a separate LTO
lane in the same run:

```sh
make LTO=1 all audit CC=/opt/homebrew/opt/llvm/bin/clang
CC=/opt/homebrew/opt/llvm/bin/clang \
  LTO_BUILD=build/macos/aarch64/lto/release timeout 900 \
  sh src/tools/compare_macos.sh build/macos/aarch64/results-comparison-lto-new
```

`LTO_BUILD` is optional; without it the runner compares non-LTO and hosted
builds. With it, native/LTO/hosted order rotates across the three rounds.
Hosted dynamic and static scheduling are measured separately. Each benchmark
process has a 120-second deadline. Individual examples:

```sh
WORKERS=1 timeout 120 build/macos/aarch64/release/bench_hosted memory
WORKERS=8 timeout 120 build/macos/aarch64/release/bench_hosted parallel
WORKERS=8 timeout 120 build/macos/aarch64/release/bench_hosted parallel-static
WORKERS=8 timeout 120 build/macos/aarch64/release/bench_hosted stream
```

The native and hosted benchmarks share the exact integer work and checksum
functions in [bench_work.h](../../src/tools/bench_work.h). Parallel cases use
the same input sizes, grains, useful work, per-worker accounting and output
validation. Both dynamic schedulers use sequentially consistent fetch-add
claims. Both programs use LLVM Clang 23.1.5, `-O2`, the same ARMv8.1-A baseline,
inline atomics and strong stack protection. Hosted `memcpy` is forced to be a
library call with `-fno-builtin-memcpy`; it is not an optimized-away copy.
The native clock reads and converts the hardware counter directly; the
hosted clock uses the corresponding raw uptime API. Their read overhead
is separately reported.

These are complete implementation comparisons, not isolation of libc's cost:

- The pthread pool supports one submitted job at a time, without nesting,
  cancellation or concurrent submitters. It waits for every helper to
  acknowledge completion; the native board can retire unclaimed work without
  that barrier and supports nested helping. There is no pthread creation per
  loop. Different waiting and publication policies affect dispatch costs.
- Hosted startup waits until all helpers report ready. Native startup returns
  after thread creation, without the same ready barrier. Neither is whole
  process startup time, and their startup rows are not equivalent readiness
  measurements.
- The hosted stream has a barrier after each batch, unlike the native ring's
  incremental completion and refill. Window 1 runs inline in the hosted pool.
  Payloads and the 512-byte temporaries stay live through mapping until ordered
  consumption. The hosted version validates successful workloads and cleanup,
  but does not implement the native API's recovery, failure-ordering and nested
  parallel contracts. It is not a feature-equivalent replacement.
- Pool allocation includes generation-handle lookup; ordinary `malloc` does
  not provide stale-handle checking. Heap operations validate ownership and
  exact requested size; the project heap is thread-confined, whereas libc's
  allocator supports concurrent calls. Arenas provide phase lifetimes rather
  than general individual frees.
- Timing does not establish RSS, long-lived fragmentation, allocation-tail
  latency or concurrent allocator performance. The large virtual reservations
  of the project heap are not charged in these operation timings.

## Refreshed comparison with full LTO

This rerun on 17 November 2026 uses the current optimized primitives and
linker, the same LLVM Clang 23.1.5 / `-O2` / ARMv8.1-A settings, and the same
Apple M4 Max / Darwin 27.2 desktop. Hosted builds remain ordinary non-LTO
programs using libc and pthreads. The comparability limitations above still
apply; in particular this is not an isolation of library or syscall costs.

The [raw results](../../build/macos/aarch64/results-comparison-lto-20261117/)
include run order, environment, hashes, file sizes, dependency listing,
[per-case medians/ranges](../../build/macos/aarch64/results-comparison-lto-20261117/summary.tsv)
and [section sizes](../../build/macos/aarch64/results-comparison-lto-20261117/section-sizes.tsv).
Three sequential, interleaved rounds at widths 1, 2, 4 and 8 supplied five
samples per process: 15 samples per configuration. Native/LTO/hosted ordering
was rotated, not run as three separate blocks.

All 102 benchmark CSVs / 22548 rows passed complete matrix, field-count,
repeat-set, rate, checksum and worker-width checks. Grain-64 compute used
every requested worker in every sample. Binary hashes matched after collection.
All processes finished within their deadlines. The only stderr was 21 explicit
below-clock-resolution warnings. Both the optional three-way runner and its
default two-way mode passed quick checks; existing-result and missing-LTO
rejections were checked too.

Medians below pool the 15 samples; samples within a process are correlated.
There was no CPU affinity, QoS adjustment, machine isolation or power control.
Do not treat small differences as statistical significance or universal
hardware limits.

### Current allocation and copying

Single-threaded warm allocation, 8192 items per sample:

| Operation | Project non-LTO | Project LTO | libc |
| --- | ---: | ---: | ---: |
| Allocate 32 bytes and write first word | pool + lookup: 2.742 ns | 2.640 ns | malloc: 6.765 ns |
| Free 32-byte objects | pool: 1.022 ns | 0.646 ns | free: 5.508 ns |
| Allocate mixed sizes | heap: 4.629 ns | 5.025 ns | malloc: 10.824 ns |
| Free mixed sizes | heap: 5.702 ns | 5.534 ns | free: 12.522 ns |
| Warm 32 MiB copy, complete call | 451.8 us | 472.5 us | 468.3 us |

Warm arena bump allocation was 1.939 ns without LTO and 1.502 ns with it;
there is no directly equivalent general-purpose malloc operation. LTO mixed
heap allocation is about 8.6% slower than non-LTO in this run, although about
2.15x the libc allocation throughput. Pool/generation and heap ownership
guarantees remain different from malloc/free.

The independent same-source primitive sweep gives these aligned complete-call
times. Every column uses the same iteration/validation harness:

| Primitive and size | Project non-LTO | Project LTO | libc |
| --- | ---: | ---: | ---: |
| Copy, 32 MiB | 470.4 us | 471.4 us | 468.6 us |
| Forward overlapping move, 32 MiB | 568.7 us | 539.4 us | 539.0 us |
| Backward overlapping move, 32 MiB | 689.5 us | 677.2 us | 573.9 us |
| Nonzero fill, 32 MiB | 278.4 us | 271.6 us | 270.6 us |
| Zero fill, 32 MiB | 135.8 us | 136.4 us | 132.7 us |
| Equal comparison, 32 MiB | 588.8 us | 588.4 us | 615.7 us |
| Last-byte mismatch, 32 MiB | 597.6 us | 596.3 us | 619.9 us |
| Copy, 64 KiB | 1.376 us | 1.393 us | 0.683 us |
| Backward overlapping move, 64 KiB | 1.003 us | 1.069 us | 0.640 us |
| Nonzero fill, 64 KiB | 0.723 us | 0.762 us | 0.514 us |

The earlier large-copy deficit is gone in this harness: LTO and libc differ
by under 1%. That does not establish parity across sizes. Libc remains about
2x faster for aligned 64 KiB copies and about 18% faster in throughput for
the LTO 32 MiB backward move. Assembly primitives are identical in the two
project builds; differing harness code, layout, cache state and desktop load
can affect their measured timings.

For context, the three process medians of the separate memory-copy case were
447.6/473.0/435.8 us non-LTO, 482.6/520.4/443.9 us LTO and
449.7/471.9/468.3 us libc. This variation is why neither one large-copy number
nor a sub-percent difference is sufficient to claim superiority.

### Current parallel loops and dispatch

Eight workers; complete calls unless stated otherwise:

| Case | Project non-LTO | Project LTO | pthread dynamic | pthread static |
| --- | ---: | ---: | ---: | ---: |
| Compute, 131072 items, work 64, grain 64 | 2.544 ms | 2.544 ms | 2.544 ms | 2.552 ms |
| Element-wise copy, 32 MiB, grain 4096 | 339.4 us | 336.7 us | 345.4 us | 308.5 us |
| Claims, 131072 items, grain 1 | 5605.5 us | 4805.3 us | 4761.7 us | 52.0 us |
| Claims, automatic grain | 16.2 us | 15.6 us | 37.1 us | 31.2 us |
| Warm dispatch, per job | 2.313 us | 2.153 us | 18.670 us | 17.931 us |

Useful compute remains essentially equal. Warm LTO dispatch is about 8.7x
faster than this pthread dynamic pool, whose waiting/completion protocol is
different. The three process medians were 2.132/2.179/2.153 us LTO versus
18.839/17.798/18.651 us pthread dynamic.

Static partitioning is about 92x faster than LTO grain-1 claiming in the
claim-only case because it avoids the per-chunk contended counter. Project
automatic grain is faster still. The scheduling-policy lesson survives LTO:
coarsen trivial work before adding scheduling machinery; LTO does not remove
the shared-counter bottleneck.

### Current ordered streams

8192 items; hosted streams still use barrier-per-batch consumption rather
than the project's incremental ring and recovery/cleanup semantics:

| Width | Work | Window | Project non-LTO | Project LTO | Hosted batches |
| --- | --- | --- | ---: | ---: | ---: |
| 1 | 1 | 1 | 0.152 ms | 0.133 ms | 0.331 ms |
| 8 | 1 | 1 | 6.391 ms | 6.262 ms | 0.334 ms |
| 8 | 1 | 16 | 2.243 ms | 2.027 ms | 10.489 ms |
| 1 | 256 | 1 | 6.475 ms | 6.586 ms | 6.949 ms |
| 8 | 256 | 1 | 26.594 ms | 26.474 ms | 7.133 ms |
| 8 | 256 | 16 | 1.363 ms | 1.359 ms | 12.878 ms |

At width 8/window 16, heavy LTO mapping is about 9.5x faster than this hosted
batch implementation. That is not evidence that libc allocation or pthreads
inherently have this cost. The single-item parallel-window regression remains
large and is not repaired by LTO; avoiding useless handoff remains a clear
optimization candidate.

### Current file and code sizes

All numbers are bytes. `__text` is the code-section extent including internal
alignment, not a segment-page-rounded size:

| Executable | File, non-LTO | File, LTO | `__text`, non-LTO | `__text`, LTO |
| --- | ---: | ---: | ---: | ---: |
| Memory | 49420 | 33004 | 13932 | 19020 |
| Parallel | 33004 | 33004 | 12556 | 16028 |
| Stream | 33004 | 33004 | 12780 | 16252 |
| Primitives | 33020 | 33020 | 6992 | 8848 |
| Hosted memory/parallel/stream combined | 35664 | not built with LTO | 8872 | not built with LTO |
| Hosted primitives | 34312 | not built with LTO | 1864 | not built with LTO |

The hosted files exclude the system-library implementation they call, and
combine different modes; these columns do not compare total runtime code or
resident memory. Project LTO grows code while sometimes reducing file size
by eliminating a GOT-backed data page, as detailed in
[section accounting](benchmarks.md#executable-sizes).

### Conclusions from the rerun

- Useful compute is tied; omitting libc does not provide an arithmetic
  throughput advantage.
- The project retains low warm-dispatch costs and fast specialized
  allocation, subject to different contracts from the hosted baseline.
- Large copies now approach libc, but medium copies and backward moves
  still have concrete optimization headroom.
- LTO is not a blanket win: it grows code and slows mixed allocation versus
  non-LTO, while improving some small operations.
- Single-item parallel streams and tiny-grain dynamic claims remain the
  clearest avoidable overheads. None of these comparisons justify removing
  validation or weakening recovery/cleanup semantics.

## Measurements, 17 November 2026

The following tables are the original pre-optimization baseline, retained
for historical comparison rather than descriptions of the current code.

Raw CSVs, execution order, environment, binary sizes, dependency listing and
hashes are in
[results-comparison-20261117](../../build/macos/aarch64/results-comparison-20261117/).
The machine was an Apple M4 Max, 12 performance plus 4 efficiency cores,
macOS 27.2.1 / Darwin 27.2.0. No affinity or QoS changes were applied.

There were three sequential process rounds at widths 1, 2, 4 and 8, five
samples per configuration per round. Native and hosted runs were interleaved;
the second round reversed their order. The tables pool the 15 samples per
configuration and report medians, not confidence intervals. Samples in one
process are correlated. This was a normally loaded desktop, not an isolated
or power-controlled experiment.

All 66 CSV files / 4431 rows passed shape, repeat-set, rate, checksum and worker
width validation. Compute at grain 64 used every requested worker in every
sample. All processes completed within 120 seconds; binary hashes matched
after collection. Hosted quick modes also passed address and undefined-behavior
sanitizers; dynamic/static parallel and stream quick modes passed ThreadSanitizer
at width 4. Native signed/import-free Mach-O audits passed.

### Allocation and memory copy

Single-threaded warm allocation, 8192 allocations per sample:

| Operation | Project runtime | libc baseline |
| --- | ---: | ---: |
| Allocate 32 bytes and write first word | pool + lookup: 2.77 ns | malloc: 6.59 ns |
| Free 32-byte objects | pool: 1.05 ns | free: 5.08 ns |
| Allocate mixed sizes, 24 through 32767 bytes | heap: 5.10 ns | malloc: 10.50 ns |
| Free those mixed-size objects | heap: 5.83 ns | free: 11.84 ns |
| Warm 32 MiB `memcpy`, complete call | 565.5 us | 443.4 us |

Warm arena allocation of 32 bytes was 1.94 ns, but has no directly equivalent
general-purpose `malloc` operation. Retained resets remain below useful timer
resolution and are not given a throughput claim.

The library copy was about 1.28 times as fast, or 22% less elapsed time.
Observed payload rates were approximately 59 versus 76 GB/s, not read-plus-write
bus rates or established DRAM bandwidth. The 15-sample copy ranges were
542.9-596.0 us native and 413.9-484.6 us libc.

### Parallel loops and dispatch

Eight workers; complete calls unless stated otherwise:

| Case | Project board | pthread dynamic | pthread static |
| --- | ---: | ---: | ---: |
| Compute 131072 items, work 64, grain 64 | 2.532 ms | 2.496 ms | 2.547 ms |
| Copy 32 MiB through element-wise callback, grain 4096 | 326.5 us | 326.2 us | 332.1 us |
| Claim-only 131072 items, grain 1 | 5622.4 us | 5994.7 us | 56.3 us |
| Claim-only, automatic grain | 15.8 us | 35.5 us | 27.1 us |
| Warm dispatch of 64 items, grain 1, per job | 2.26 us | 17.53 us | 18.32 us |
| One dispatch after 2 ms idle | 5.29 us | 14.54 us | 18.42 us |

Useful compute throughput is essentially equal; the small median differences
are within the observed timing variation. No libc-free arithmetic advantage
is established. Warm dispatch favors the project executor by about 7.7 times
over this particular pthread implementation, not over every possible pool.
Its native per-process medians were 2.35, 2.20 and 2.29 us; the pthread dynamic
medians were 17.66, 17.52 and 17.53 us.

Static partitioning removes the contended claim from every tiny chunk, making
the grain-1 synthetic case about 100 times faster. However, the existing
native automatic grain is faster still: 15.8 us, about 356 times faster than
native grain 1. It also makes far fewer callback invocations. Coarsening is
the simpler first response; this experiment does not justify replacing
dynamic scheduling for uneven or nested work.

Serial library `memcpy` at 443.4 us also beats the four-worker element-wise
copy at 618.6 us. The eight-worker case wins in this cache-dependent test,
but needs eight cores. Compare against an optimized serial primitive before
spending cores on copying.

### Ordered streams

8192 items; work 1 also includes the existing `tag & 7` uneven work component.
The hosted column uses batch barriers as described above.

| Width | Work | Window | Project ring | Hosted malloc/batches |
| --- | --- | --- | ---: | ---: |
| 1 | 1 | 1 | 0.176 ms | 0.322 ms |
| 8 | 1 | 1 | 5.256 ms | 0.302 ms |
| 8 | 1 | 16 | 1.716 ms | 9.786 ms |
| 1 | 256 | 1 | 6.081 ms | 6.591 ms |
| 8 | 256 | 1 | 26.216 ms | 7.029 ms |
| 8 | 256 | 16 | 1.340 ms | 12.356 ms |

The project ring amortizes dispatch much better than this barrier-per-batch
pool once there is enough in-flight work. Conversely, neither adding workers
to a cheap map nor handing off a single-item window is beneficial here.
At width 8/window 1 the native heavy case ranged from 20.122 to 26.619 ms;
the regression is not explained by a sub-percent timing difference.

The hosted stream's slower parallel cases do not establish that libc
allocation or supported pthread creation is intrinsically that slow. A better
persistent queue, longer batches or different waiting policy could change
these comparisons substantially.

### Executable size

Each native benchmark executable was 49420 bytes; the hosted executable
containing all three modes was 35664 bytes. These are executable file sizes,
not the sum of mapped libraries, proportional memory use or startup costs.
The system library's code is not included in the hosted file, and dyld also
implicitly initializes that library for the native tools.

The custom linker retains unused runtime sections and uses 16 KiB output
pages. Removing explicit imports alone does not ensure the smallest program.
Measure reachable-section elimination and layout before adding more linker
features; any smaller artifact must retain the required signing and page
permission boundaries.

## Ranked changes to investigate

1. **Inline a one-item stream window.** Run source, map, sink and cleanup on
   the caller without board publication, worker wakeups or completion atomics.
   Keep item-arena recovery, scratch restoration, cleanup and input-order
   failure semantics. A window of one permits no useful map overlap. This is
   both an internal simplification and the clearest avoidable regression.
   The measured serial path is a reference, not a measured optimized result.
2. **Use that serial mode for cheap pipelines.** Once window 1 is inline,
   callers can select it without adding a separate execution-policy API.
   Do not infer callback cost from item count or install a machine-specific
   time threshold as an API rule. Larger records or mapping several logical
   items per callback can amortize handoff when parallelism is useful.
3. **Prefer coarse grains before adding a scheduler.** Keep dynamic claiming
   for irregular work, encourage automatic grain for uniform loops, and test
   fewer outstanding chunks. An optional static-range path is plausible for
   uniform work, but needs uneven-work and nested-call tests before becoming
   a general policy. Do not trade away helping to win claim-only benchmarks.
4. **Improve the actual memory primitives.** The current ARM64 assembly is a
   basic 32-byte loop. The memory specification already calls for small-copy,
   overlap and zeroing specialization that the prototype does not implement.
   Start with library-comparison sweeps over sizes, alignment, overlap and
   cache state, then implement only demonstrated gaps. Current evidence
   supports copy tuning, not a specific unmeasured `memset` speedup.
5. **Reduce linked code before weakening safety.** Reachability-based section
   elimination in the custom linker could reduce duplicated, unused runtime
   code. Output-page granularity may mask small reductions. The allocation
   results do not give a reason to remove ownership, exact-size or generation
   checks.
6. **Keep implementation choices replaceable in the specifications.** Define
   range coverage, completion, nesting, ordering, recovery and lifecycle
   contracts as requirements; make the board layout, grain heuristic, spin
   budget and claim policy candidate mechanisms rather than fixed policies
   where their exact form is not externally observable. Preserve the existing
   correctness arguments for whichever protocol is implemented.
7. **Consider a supported macOS boundary if the dependency rule is negotiable.**
   Keeping the arenas, pools, heap and board while using ordinary process
   startup, public VM/thread/wait APIs and the platform linker would remove
   substantial private-ABI and executable-format maintenance. Useful compute
   parity and the smaller hosted executable weaken any claim that avoiding
   imports is inherently faster or smaller. This would abandon the no-libc
   requirement on macOS, not deliver a supported static-libc executable.
   The existing implicit libSystem initialization makes the distinction
   particularly relevant. Test the same board with that backend before
   attributing this baseline's barrier-pool latency to pthreads themselves.

No runtime optimization or normative specification change was made as part
of this comparison. In particular, replacing the whole executor with a
single-job pthread barrier pool would remove useful semantics and regress
small-call latency. A supported pthread-backed implementation of the same
board would be a separate experiment isolating the private-ABI tradeoff.
GCD, wider worker counts, skewed jobs, realistic applications, concurrent
allocator workloads, process-start latency and RSS remain unmeasured here.
