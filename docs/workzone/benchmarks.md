# Benchmark tools and results

This document describes synthetic tools, measurement procedures and observed
results. It is not part of the [memory](../memory.md) or
[threading](../threading.md) specification. Build instructions and correctness
coverage are in [implementation](implementation.md); general sizing estimates
and design rationale are in [design notes](design-notes.md).
The [libc/pthreads comparison](comparison.md) adds a conventional hosted
baseline, fresh interleaved measurements and ranked optimization candidates.
The later [runtime diagnostics experiment](diagnostics.md#first-evidence-driven-change)
adds opt-in observation tools and supersedes the single-item parallel stream
timings below with an inline-window optimization.

## Tools

Four freestanding tools use the shared runtime; opt-in hosted builds supply
separate comparisons:

| Tool | What it distinguishes |
| --- | --- |
| [bench_memory.c](../../src/tools/bench_memory.c) | VM/first-touch costs, prefaulted allocation, reset retention/trimming, pool/heap reuse and copying |
| [bench_parallel.c](../../src/tools/bench_parallel.c) | executor startup, direct serial versus parallel copy/compute, claim-only grain sweeps, warm dispatch and dispatch after 2 ms idle |
| [bench_stream.c](../../src/tools/bench_stream.c) | ordered stream call throughput versus requested window and uneven mapping cost |
| [bench_primitives.c](../../src/tools/bench_primitives.c) | identical native/libc sweeps of copy, overlapping move, fill, zero and comparison |
| [bench_hosted.c](../../src/tools/bench_hosted.c) | opt-in libc allocation/copy, persistent pthread dynamic/static loops and batch-ordered streams |

The optional [focused scenario experiments](scenarios.md) add payload
copy/borrow pipelines, batching, burst/skew scheduling, allocation lifetimes
and rotating working sets. They use a separate explicit-unit CSV and
per-process summaries; the fixed matrices above remain unchanged.

Small binaries and high multicore throughput are measured goals, not
consequences of omitting libc. Keep validation on in production benchmarks;
report code size, metadata and retained memory as well as payload throughput.
For size comparisons, report section sizes separately from file bytes:
segment-page rounding can hide small changes or amplify a boundary crossing.
Distinguish code, constants/strings, initialized data, GOT capacity, zero-fill
BSS, headers, layout padding and signing/relocation metadata. File size and
mapped virtual size are not measurements of resident memory.

## Memory benchmark

[bench_memory.c](../../src/tools/bench_memory.c) separates reservation,
growth/page touch, prefaulted bump allocation, retained reset, trimming, pool
reuse, mixed-size heap reuse/free and copying. On macOS ARM64:

```sh
make smoke
WORKERS=1 timeout 120 build/macos/aarch64/release/bench_memory > memory.csv
```

On a matching Linux runner, explicitly select `OS=linux`:

```sh
make OS=linux ARCH=x86_64 check
make OS=linux ARCH=x86_64 smoke
WORKERS=1 timeout 120 build/x86_64/release/bench_memory > memory.csv
```

Use `ARCH=aarch64` and its output directory on AArch64. `--quick` selects
smaller workloads and two samples; the default emits five samples.
Allocator/copy checksums and invariants are checked outside the timed regions.
Normal allocator argument and ownership validation remains enabled inside
the timed operations.
Pool allocation includes handle lookup; it is not just free-list removal.
Page touch writes once per 4 KiB, covering all pages at every supported native
page size; its byte rate is address-space coverage, not memory bandwidth.
Warm bump allocation excludes VM growth and page faults, not cache misses.
Copy rates count payload bytes once, not the combined read/write bus traffic.

## Scaling measurements

Select widths appropriate for the runner:

```sh
for workers in 1 2 4 8; do
    WORKERS=$workers timeout 120 build/macos/aarch64/release/bench_parallel > "parallel-$workers.csv"
    WORKERS=$workers timeout 120 build/macos/aarch64/release/bench_stream > "stream-$workers.csv"
done
```

On Linux, use the corresponding `build/ARCH/release` directory.
Use only the release profile for comparisons. Each tool accepts `--quick`
for a bounded smoke run and emits raw CSV samples, not a claimed speedup.
The comment header identifies architecture, profile and requested width;
rows give actual executor width and observed active workers. The serial
baseline rows in the parallel tool call the compute/copy kernel directly on
one thread, even when the executor has more threads. Compare them with
parallel rows having identical size/work/checksum. `grain=0` means automatic,
so use explicit grains when comparing identical chunk boundaries across widths.

`claims_parallel` avoids per-index output writes: its integer reduction and
padded per-worker counters help expose shared claim-counter overhead without
confounding it with output-line false sharing. Tiny grains being slower than
the direct serial baseline are an expected result, not a failed benchmark.
Copy workloads are cache-size dependent, not guaranteed DRAM-bandwidth tests.
The startup row is a single cold sample; repeated warm and post-idle dispatch
are separate. The 2 ms delay is outside the measurement and does not prove
every worker was parked.

For stream rows the grain column is the requested window (0 selects
`4 * width`); compare `WORKERS=1` with larger widths as the serial schedule.
The first call per configuration is unreported warm-up. Timings are complete
`par_stream` calls, including ring/item-arena setup and teardown; they do not
isolate steady-state per-item handoff. Memory columns are `NA`, not estimated
RSS. A window-reduction warning invalidates comparisons assuming the original
window. All produced items, checksums and cleanup counts must agree before
the tool emits a successful sample.

## CSV fields and interpretation

CSV columns identify the case, sample, configured executor width, observed
participation, problem size, grain, synthetic work, operation count, elapsed
nanoseconds, units/second, checksum and committed memory. Memory cases do not
start the executor; `active_workers=1` identifies their serial execution.
For arena/pool cases the data/metadata byte columns partition the committed
backing prefixes, including headers; heap metadata includes its header,
size records and registry. These are not RSS or requested-payload budgets.
`NA` means that memory was not instrumented, not that it was zero.
The memory, parallel and stream tools emit `clock_reads` batches of 256 reads
to expose timing overhead.
Single operations can be shorter than a hardware-counter tick: these emit
`ns=0`, `units_per_s=NA` and an explicit warning, not an invented duration or
infinite throughput. Retained-reset samples are at this floor on the tested
Mac and cannot support a reliable per-reset throughput claim. Compare short
measurements with this baseline rather than blindly subtracting it.

Keep all samples, summarize their distribution and record the CPU, kernel,
compiler, affinity/quota, load and power policy with results. Checksum/order
validation stays enabled. A fallback to width 1 when more threads were
requested is an explicit validation failure for the parallel tools, not
evidence of multicore speedup. Cross-build audits establish binary structure
only; Linux correctness, liveness and bottleneck claims await actual Linux runs.

## First native measurements

The first full release run used an Apple M4 Max (12 performance and 4 efficiency
cores), Darwin 27.2 and LLVM Clang 23.1.5, with five samples per configuration.
Runs were sequential with 120-second process deadlines, at widths 1, 2, 4 and 8.
No affinity or QoS policy was imposed; this was a normally loaded desktop,
not an isolated or power-controlled laboratory. Treat these as diagnostic
results, not universal hardware limits. Raw CSV and environment/binary hashes
are in [results-native](../../build/macos/aarch64/results-native/) on the test
machine.

Selected median whole-call times:

| Case | Grain/window | 1 worker | 4 workers | 8 workers |
| --- | --- | --- | --- | --- |
| compute, 131 072 items, work 64 | grain 64 | 17.766 ms | 4.982 ms | 2.457 ms |
| element-wise copy, 32 MiB | grain 4096 | 2.151 ms | 0.599 ms | 0.316 ms |
| claim-only, 131 072 items | grain 1 | 0.317 ms | 2.296 ms | 4.482 ms |
| cheap map, 8192 items, work 1 | window 16 | 0.320 ms | 0.614 ms | 2.401 ms |
| heavier map, 8192 items, work 256 | window 16 | 6.741 ms | 2.166 ms | 1.456 ms |

Compute at eight workers is about 7.2 times faster than the direct serial
kernel in the same process. Tiny-grain claims regress severely as workers
contend on scheduling state; grain 64 also hurts the copy case. The copy
baseline is the benchmark's element-wise callback, not optimized `memcpy`;
its scaling is not evidence that an eight-worker copy beats the serial
memory primitive. The separate warm `memcpy` test is cache-dependent.
Streams need enough mapping work and enough in-flight items to amortize
publication, ordered consumption and wake-up costs. Window 1 at eight workers
was particularly poor: 26.2 ms for the heavier map versus 6.8 ms serial.

Warm dispatch of a 64-item, grain-1 job costs about 0.16 microseconds serial
versus 2.17 microseconds with eight workers; post-2-ms-idle dispatch is about
4.08 microseconds at eight workers. Cold eight-worker startup is about
59 microseconds (one sample, not a distribution). Next optimization targets
are avoiding parallel handoff for a one-item stream window, reducing
claim/wake contention for tiny bodies, and measuring useful-work thresholds
before choosing serial versus parallel execution. These are observations,
not changes already made to the scheduling policy.

Memory medians are approximately 2.0 ns per warm bump allocation,
2.9 ns per pool allocation-plus-lookup and 4.6 ns per mixed-size heap reuse
allocation with validation enabled. Retained-reset timings hit the timer
resolution and are explicitly not usable throughput numbers. Release
benchmark files are 49 420 bytes each; the checker is 65 836 bytes and the
self-hosted linker is 49 420 bytes, including in-tree signatures. No
dead-stripping or instruction-relaxation optimization is claimed.

## Primitive and linker optimization measurements

The following measurements supersede the earlier primitive/size observations,
not the unchanged scheduling-policy measurements. The macOS ARM64 assembly
and bespoke linker were updated on 17 November 2026.

### Primitive sweep

The shared [primitive harness](../../src/tools/bench_primitives.c) builds both
without libc and with system libc:

```sh
make all hosted-bench CC=/opt/homebrew/opt/llvm/bin/clang
WORKERS=1 timeout 120 build/macos/aarch64/release/bench_primitives > primitives.csv
WORKERS=1 timeout 120 build/macos/aarch64/release/bench_primitives_hosted > primitives-libc.csv
```

`--quick` reduces samples, iterations and maximum size. The current full sweep
has 46 sizes from 0 through 32 MiB, including medium crossover neighbors,
aligned and one-byte-offset pointers, and seven
cases: `memcpy`, both overlapping `memmove` directions with gap 17, nonzero
`memset`, zero `memset`, equal `memcmp` and a last-byte mismatch. Rows retain
the 13-field CSV format; `grain` is pointer offset, `units` is calls, and
`units_per_s` is calls/second, not bytes/second. Timings include benchmark
dispatch and return/result checking. Each configuration has an unreported
warm-up and five samples: 3220 rows in the current full sweep, or 756 in quick
mode. Earlier result sets below used the then-current 26-size harness.
Short calls are batched rather than timed singly.
No clock-read baseline is subtracted.

Buffers are pre-touched and contain uniform bytes. This keeps repeated
overlapping moves checkable without a reset copy inside the timed interval;
it does not represent every application's data/cache behavior. Runtime tests
separately validate moves against a nonuniform byte oracle, both overlap
directions, guard boundaries, fill truncation, every offset through 127 for
large zeroing, and first-differing-byte comparison order.

Raw data and preserved pre-change binaries are in
[results-optimization-20261117](../../build/macos/aarch64/results-optimization-20261117/).
Use its `verified/` measurements and hashes: earlier development candidates
are not the final implementation. The Apple M4 Max / Darwin 27.2 setup and
compiler were unchanged. Three interleaved before/after/libc rounds, five
samples per configuration, give 15 samples per variant. The second round
reversed variant order. No affinity/QoS policy or machine isolation was used.
The 15 retained CSV files contain 16710 rows; field counts, expected matrices,
repeat sets, worker widths, rates and cross-variant checksums were validated.

Median complete calls at 32 MiB, aligned pointers:

| Primitive | Before | After | libc | Before/after speedup |
| --- | ---: | ---: | ---: | ---: |
| `memcpy` | 562.4 us | 454.8 us | 463.0 us | 1.24x |
| Forward overlapping `memmove` | 536.0 us | 509.8 us | 523.8 us | 1.05x |
| Backward overlapping `memmove` | 8253.1 us | 615.9 us | 524.0 us | 13.4x |
| Nonzero `memset` | 266.4 us | 263.9 us | 261.8 us | 1.01x |
| Zero `memset` | 265.3 us | 132.6 us | 131.1 us | 2.00x |
| Equal `memcmp` | 8401.0 us | 587.3 us | 612.8 us | 14.3x |
| Last-byte-different `memcmp` | 8458.0 us | 584.9 us | 603.5 us | 14.5x |

The existing memory benchmark independently measured warm 32 MiB copies at
588.8 us before versus 465.1 us after. Small/medium cases are not uniformly
faster: aligned 64 KiB copies regressed from 1.14 to 1.41 us and remain slower
than libc's 0.66 us; one-byte-offset copies at that size improved from 1.80
to 1.28 us. A 7-byte last-mismatch comparison also regressed. Do not infer
that these routines now dominate libc across sizes, cache states or machines.

At this measurement, the implementation used all-loads-before-stores small copies, aligned
forward stores with an overlap-safe saved tail, vector backward moves, and
64-byte vector equality checks followed by first-differing-word/byte
resolution. Non-temporal 128-byte transfers were used only for sufficiently
large non-overlapping copies (remaining length at least 256 KiB); ordinary
copies used 64-byte loops. Applying non-temporal transfers to overlapping
forward moves was measured and rejected after a large regression.

Zero fills used ordinary stores below 2048 bytes. At/above that size the
routine checked `DCZID_EL0` and used complete aligned 64- or 128-byte blocks
only when permitted. The measured machine reported `DCZID_EL0=4`, exercising
64-byte blocks. The 128-byte hardware path awaits a machine reporting that
block size. Raising the threshold avoided the first candidate's small-zero
overhead; unsupported block sizes and prohibited zeroing used vector stores.
The [later medium-size tuning](#pgo-and-medium-size-primitive-measurements)
supersedes these transfer and zeroing thresholds.

### Reachability and executable size

Relocation-driven atom stripping is enabled by default; there is no
export-all root set. The exact root and conservative-section rules are in
[implementation](implementation.md#linker-reachability).

| Executable | Before | After |
| --- | ---: | ---: |
| Memory benchmark | 49420 bytes | 49420 bytes |
| Parallel benchmark | 49420 bytes | 33004 bytes |
| Stream benchmark | 49420 bytes | 33004 bytes |
| Primitive benchmark | 49420 bytes | 33020 bytes |
| Linker | 49420 bytes | 49420 bytes |

Parallel/stream files shrink about 33%. The memory benchmark loses substantial
code and unused executor BSS but does not cross the next 16 KiB file-layout
boundary. Its BSS falls from 23040 to 136 bytes; this is section-size
accounting, not a measured RSS reduction. Unchanged linker file size includes
the newly added reachability implementation as well as removal of unused
runtime code.

Release/debug correctness and stress with 200000 jobs/items passed at widths
1, 2 and 4, including deliberate guard faults. Linker fixtures prove dead
code/data/BSS removal and preservation of indirect references and keep roots.
Second/third self-links and a fresh newos bootstrap are byte-identical;
signing, W^X and no-explicit-import audits and Clang linker static analysis
also passed. Linux execution and Windows checks remain deferred.

## LLVM full-LTO measurements

The optional [LTO build](implementation.md#optional-llvm-full-lto) was compared
with fresh non-LTO builds using the same LLVM 23.1.5 compiler, `-O2`, ARMv8.1-A
target flags and hardening. The machine was the same Apple M4 Max / Darwin
27.2 desktop. Three interleaved process rounds, with reversed variant order
in the middle round, supplied five samples per configuration. Parallel and
stream widths were 1, 4 and 8; memory tests used width 1. Processes ran
sequentially with 120-second deadlines and no affinity/QoS changes.

Raw CSV, warnings, environment/tool versions and executable hashes are in
[results-lto](../../build/macos/aarch64/results-lto/). All 42 CSVs / 2688 rows
were checked for field counts, expected case matrices, widths, repeat sets,
rates, cross-variant checksums and compute-worker participation. Tiny
clock-resolution warnings remain explicit; they are not converted into
invented timing values.

### Executable sizes

File bytes and machine-code section bytes must not be interpreted as the
same metric. The code-section sizes below are not rounded to segment pages,
but do include alignment within `__text`.

| Executable | File bytes, non-LTO | File bytes, LTO | `__text` bytes, non-LTO | `__text` bytes, LTO | Code-section change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Runtime checker | 65836 | 65836 | 31568 | 40928 | +29.7% |
| Memory benchmark | 49420 | 33004 | 13932 | 19020 | +36.5% |
| Parallel benchmark | 33004 | 33004 | 12556 | 16028 | +27.7% |
| Stream benchmark | 33004 | 33004 | 12780 | 16252 | +27.2% |
| Primitive benchmark | 33020 | 33020 | 6992 | 8848 | +26.5% |
| Linker | 49420 | 33004 | 16968 | 19128 | +12.7% |

LTO increases the code-section size in all six executables. The roughly 33%
file-size reduction for memory/linker is not code shrinkage: both retain a
32768-byte `__TEXT` segment. Their non-LTO builds reserve GOT space for one
populated 8-byte entry (192 bytes reserved for memory, 160 for the linker).
LTO-generated code uses direct references and needs no GOT. With no other
initialized data, this eliminates a 16384-byte file-backed `__DATA` page and
32 bytes of signature hashes, saving exactly 16416 file bytes.

The parallel/stream tools instead grow `__TEXT` from 16384 to 32768 bytes
while losing that data page; unchanged file size conceals code growth.
The primitive tool retains its data page because it has 56 bytes of
initialized data even without a GOT.

| Executable | File-backed sections, non-LTO | File-backed sections, LTO | BSS, non-LTO | BSS, LTO |
| --- | ---: | ---: | ---: | ---: |
| Runtime checker | 42861 | 51689 | 23040 | 22920 |
| Memory benchmark | 16261 | 21084 | 136 | 48 |
| Parallel benchmark | 14747 | 17944 | 23040 | 22920 |
| Stream benchmark | 15082 | 18249 | 23040 | 22920 |
| Primitive benchmark | 8806 | 10436 | 136 | 48 |
| Linker | 20249 | 22244 | 24 | 24 |

All values are bytes. File-backed section totals sum code, constants, strings,
initialized data and reserved GOT space; they exclude headers, inter-section/
page padding, relocation metadata and signatures. BSS is a zero-fill section
extent, not bytes stored in the file or a measured resident-memory cost.

For example, the memory benchmark's exact file accounting is:

| Component | Non-LTO bytes | LTO bytes |
| --- | ---: | ---: |
| Headers/load commands | 944 | 944 |
| File-backed sections | 16261 | 21084 |
| Layout/alignment padding outside sections | 31958 | 10754 |
| Rebase metadata | 5 | 2 |
| Code signature | 252 | 220 |
| Total file | 49420 | 33004 |

The [section-size report](../../build/macos/aarch64/results-lto/section-sizes.tsv)
records every section category, populated versus reserved GOT bytes, padding,
headers, rebase/signature sizes, segment file sizes and image segment virtual
size excluding `__PAGEZERO`.
Each file reconciles exactly to its components. These observations establish
a page-layout benefit, not a general code-size benefit from `-O2` full LTO.
There is no new runtime library dependency, and the existing macOS loader
boundary is unchanged.

### Observed performance

Medians over the 15 samples per configuration:

| Case | Width | Non-LTO | Full LTO |
| --- | ---: | ---: | ---: |
| Warm arena bump | 1 | 1.954 ns/allocation | 1.584 ns/allocation |
| Pool reuse allocation and lookup | 1 | 2.792 ns/item | 2.609 ns/item |
| Mixed heap reuse allocation | 1 | 4.684 ns/allocation | 5.010 ns/allocation |
| Warm dispatch | 8 | 2.480 us/job | 2.279 us/job |
| Compute, 131072 items, work 64, grain 64 | 8 | 2.535 ms/call | 2.536 ms/call |
| Claims, 131072 items, grain 1 | 8 | 5.446 ms/call | 5.445 ms/call |
| Cheap stream, 8192 items, window 16 | 1 | 210.4 us/call | 176.3 us/call |
| Cheap stream, 8192 items, window 16 | 4 | 870.7 us/call | 925.9 us/call |
| Heavy stream, 8192 items, work 256, window 16 | 8 | 1.335 ms/call | 1.337 ms/call |
| Warm 32 MiB copy | 1 | 436.0 us/call | 439.8 us/call |

Per-item nanoseconds come from timed batches, not individual sub-clock
measurements. LTO improves warm bump throughput about 1.23x and reduces some
small dispatch/serial-stream costs. It does not improve the compute kernel
or remove the grain-1 shared-counter bottleneck. Assembly primitives are
outside the optimizer; the large-copy difference is under 1%.

The mixed-heap allocation median regresses about 7%, and the cheap four-worker
stream about 6%. These are diagnostic results on a normally loaded desktop,
not universal gains or statistical significance claims. LTO remains opt-in;
choose it for demonstrated size/throughput benefits in the intended workload,
not on the assumption that interprocedural optimization always makes code
faster.

Release/debug correctness, 200000-job/item stress, guard/fatal/recovery paths,
the native import/signing/W^X audits, optimized linker fixtures and
byte-identical self-links passed. Fresh LTO bootstrap also reproduces the
optimized linker. Recovery attributes, reserved x18 and canary/return-signing
code generation were inspected as well.

## PGO and medium-size primitive measurements

Freestanding counter-only [PGO](implementation.md#optional-freestanding-pgo)
was implemented and evaluated first, followed by ARM64 assembly tuning.
The final measurements below use LLVM 23.1.5, `-O2`, the same ARMv8.1-A target
and hardening, and the Apple M4 Max / Darwin 27.2 desktop. This is native
macOS execution, not Linux/Windows validation.

The [final result directory](../../build/macos/aarch64/results-pgo-medium/verified-final/)
contains environment/power settings, rotating process order, executable hashes,
raw CSV, [medians/ranges](../../build/macos/aarch64/results-pgo-medium/verified-final/summary.tsv)
and [exact section sizes](../../build/macos/aarch64/results-pgo-medium/verified-final/section-sizes.tsv).
Three sequential interleaved rounds supply 15 samples per configuration.
All 90 CSVs / 34116 rows passed field-count, matrix, repeat, width,
compute-participation, exact-rate and cross-variant checksum checks; binary
hashes were unchanged after collection. Every process had a 120-second
deadline. No affinity/QoS adjustment, machine isolation or power control was
used. Process samples are correlated; small differences are not significance
claims.

### PGO versus unprofiled full LTO

These lanes use identical final assembly; only C profile use differs. Hosted
numbers use ordinary libc/pthreads builds. Training used reduced/quick
workloads at widths 1/4/8; evaluation uses full sizes and also width 2.
All allocation validation remains enabled. The
[allocator/scheduler comparability limits](comparison.md#reproduction-and-comparability)
still apply.

| Case | Width | Full LTO | PGO + LTO | Hosted |
| --- | ---: | ---: | ---: | ---: |
| Warm arena bump | 1 | 1.534 ns/item | 1.331 ns/item | no equivalent |
| Pool allocation + handle lookup | 1 | 2.655 ns/item | 1.211 ns/item | malloc: 6.800 ns/item |
| Mixed heap allocation | 1 | 4.822 ns/item | 4.974 ns/item | malloc: 10.813 ns/item |
| Warm dispatch | 8 | 2.235 us/job | 2.017 us/job | 18.143 us/job |
| Compute, 131072 items, work 64, grain 64 | 2 | 9.969 ms | 9.938 ms | 9.957 ms |
| Same compute | 8 | 2.537 ms | 2.516 ms | 2.542 ms |
| Cheap stream, 8192 items, window 16 | 1 | 173.291 us | 170.917 us | 271.708 us |
| Same cheap stream | 8 | 1.841 ms | 2.280 ms | 9.909 ms |
| Heavy stream, work 256, window 16 | 8 | 1.318 ms | 1.346 ms | 12.570 ms |

Pool allocation/lookup improves about 2.19x and bump allocation about 1.15x;
eight-worker dispatch improves about 1.11x. Useful compute is essentially
unchanged. Mixed allocation regresses about 3%, cheap eight-worker streaming
about 24%, and heavy streaming about 2%. An earlier held-out run before
assembly tuning likewise showed a large pool gain but mixed heap/stream
results, not a universal improvement. PGO remains opt-in: train representative
application workloads and evaluate the intended case rather than enabling
it on the assumption that all hot paths become faster. It does not repair
tiny-grain contention or the single-item parallel stream handoff.

### Exact PGO code sizes

All values are bytes. `__text` includes its internal alignment, but is not
rounded to a 16 KiB segment page.

| Program | Full-LTO file | PGO file | Full-LTO `__text` | PGO `__text` |
| --- | ---: | ---: | ---: | ---: |
| Runtime checker | 65836 | 65836 | 42148 | 37524 |
| Memory benchmark | 33004 | 33004 | 19272 | 17848 |
| Parallel benchmark | 33004 | 33004 | 16264 | 15864 |
| Stream benchmark | 33004 | 33004 | 16488 | 16008 |
| Primitive benchmark | 33020 | 33020 | 9220 | 8436 |

PGO reduces these code sections by about 2.5–11%, but no file crosses a layout
boundary: file sizes are unchanged. The linked report includes all file-backed
section totals and BSS as well. This is code/layout accounting, not an RSS
measurement. Training-only counters and the exporter are absent in production.
The linker remains ordinary full LTO.

### Medium-size copy, move and fill

For assembly isolation, before and after executables were linked from the
**identical final PGO C object**, using respectively the preserved original
architecture object and final architecture object. Thus the expanded
46-size harness, C optimization and profile are identical; native layout and
assembly differ. The libc lane uses the same source harness and calls
system-library primitives. These sweeps contain 28980 of the final result rows.

Median complete calls, aligned pointers, in nanoseconds:

| Case | Before assembly | Final assembly | libc | Before/final |
| --- | ---: | ---: | ---: | ---: |
| Copy, 32 KiB | 338.21 | 262.70 | 274.09 | 1.29x |
| Copy, 64 KiB | 1448.56 | 586.59 | 705.08 | 2.47x |
| Copy, 65537 bytes | 1424.60 | 634.92 | 703.05 | 2.24x |
| Copy, 128 KiB | 1529.97 | 1337.25 | 1233.09 | 1.14x |
| Forward overlapping move, 64 KiB | 608.08 | 611.33 | 628.91 | 0.99x |
| Backward overlapping move, 64 KiB | 1040.36 | 624.34 | 624.34 | 1.67x |
| Nonzero fill, 64 KiB | 715.50 | 513.67 | 521.48 | 1.39x |
| Zero fill, 64 KiB | 714.19 | 514.97 | 518.88 | 1.39x |
| Nonzero fill, 128 KiB | 2492.19 | 1093.75 | 1334.66 | 2.28x |
| Zero fill, 128 KiB | 2022.12 | 1085.94 | 1248.72 | 1.86x |

At 32 MiB, backward moves improve from 662.87 to 535.44 us (1.24x), near libc's
535.23 us. Large copies are 454.78/459.99/452.29 us before/final/libc, nonzero
fills 272.69/267.32/272.75 us and zero fills 135.10/135.38/135.05 us.
The final routines do not dominate every size: aligned 96–112 KiB copies
remain approximately 4–10% slower than before in this run and slower than
libc. The full report includes both offsets and all comparison cases, not
just favorable examples.

The retained changes are:

- Non-overlapping temporal copies use 256-byte batches through 80 KiB.
  The original 64-byte loop handles the transition below 128 KiB, then
  128-byte non-temporal transfers handle larger copies. Forward-overlapping
  moves retain the 64-byte path. A first candidate regressed at 128 KiB;
  another switched too early at 65537 bytes. The wider sweep exposed both.
- Backward moves align the destination end and load each 128-byte source
  block before storing it. The threatened first aligned block is captured
  before the tail store, preserving correctness for tiny overlap distances.
  Small moves retain their specialized paths.
- Fills align the temporal destination to 128 bytes and use 256-byte batches
  for medium ranges, retaining 128-byte loops for larger ranges. Zero fills
  use ordinary stores below 192 KiB; at/above that threshold, checked
  `DCZID_EL0`-permitted 64-/128-byte cache-block zeroing is available.
  The former 2 KiB threshold lost to vector stores at medium sizes.
  Unrolling the hardware-zero loop did not help reliably and was discarded.

These thresholds are measurements for this CPU/cache/harness, not universal
ARM64 constants. Uniform pre-touched buffers and repeated warm calls are not
a cold-memory or arbitrary-alignment benchmark. The tested host reports
64-byte hardware zeroing; the 128-byte hardware path remains unexecuted.
Runtime checks use separate nonuniform oracles, both overlap directions,
tiny gaps, and committed ranges bounded by inaccessible pages, including
copy/zero sizes around the crossovers and truncated fill values.

Final ordinary native, LTO, PGO, LTO debug and scheduling-perturbation stress
checks passed. Both stress and final PGO release checks exercised 200000
jobs/items at widths 1/2/4. Guard/fatal/recovery checks, signing/import/W^X
audits, linker rejection/reachability fixtures and byte-identical self-links
also passed. Profile switching, incomplete/stale/mismatched rejection,
unchanged-profile no-ops and clean rebuilds were checked separately.

## Staged runtime and size tuning

The subsequent [runtime-tuning report](runtime-tuning.md) measures name-table
layout, stream wake coalescing, LTO internalization, optional Os/Oz policies
and exact-size VM reservation attempts in separate stages. It preserves
113913 main measurements and separate fresh-PGO comparisons, reports logical
section sizes as well as file bytes, and includes unfavorable results.
These are new freestanding before/after comparisons, not new hosted runs.
