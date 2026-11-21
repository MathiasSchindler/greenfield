# Focused scenario experiments

These optional experiments extend the [fixed benchmark suite](benchmarks.md)
without changing its workload sizes, output schema, default build or PGO
training. They measure three bounded workload families, not a Cartesian
product of every available parameter. They use the shared runtime without a
scenario-specific runtime implementation.

## Build, check and collect

Run from the project root on native macOS ARM64:

```sh
make LTO=1 experiments-check CC=/opt/homebrew/opt/llvm/bin/clang

# Smoke collection: one process per family/width, two reported samples.
timeout 300 sh src/tools/scenarios_run.sh \
  build/macos/aarch64/lto/release/bench_scenarios \
  build/macos/aarch64/scenarios-quick --quick

# Full collection: three process rounds, five samples per configuration.
timeout 900 sh src/tools/scenarios_run.sh \
  build/macos/aarch64/lto/release/bench_scenarios \
  build/macos/aarch64/scenarios-full
```

Result directories must not exist. The runner defaults to widths 1/4 for
smoke runs and 1/2/4/8 plus 12/16 when available and the machine's logical
processor count for full runs. `BENCH_WORKERS='1 8 16'` selects a smaller
matrix; explicit larger widths allow oversubscription experiments. Widths
must be distinct canonical integers in 1..256. No affinity, QoS or power
settings are changed; width does not establish performance/efficiency-core
placement.

`TIMEOUT` selects the timeout executable, and `TEST_TIMEOUT` defaults to
120 seconds per process. Do not collect while compiling or running other
benchmarks. Desktop load and power policy remain uncontrolled.

Run just one family with
`bench_scenarios pipeline|scheduling|allocation [--quick]`. Native, LTO,
debug and diagnostic builds are supported. The performance runner rejects
non-release/instrumented builds and diagnostic recording variables.
It also accepts full-LTO release size policies: build with
`LTO=1 OPTIMIZE=Os` or `LTO=1 OPTIMIZE=Oz` and select the corresponding
`build/macos/aarch64/lto/{Os,Oz}/release/bench_scenarios` executable.
The [staged tuning results](runtime-tuning.md) compare both policies with O2
and record their speed/size tradeoffs.
For observation, build `make LTO=1 DIAGNOSTICS=1 experiments` and invoke a
family directly with `RT_DIAG_FILE` and an adequate `RT_DIAG_EVENTS` capacity;
see [diagnostics](diagnostics.md). Do not combine observer timings with
performance timings.

These programs are deliberately outside the existing per-program PGO corpus.
The experimental make targets reject `PGO=generate/use`. They are independent
workloads, not measurements of PGO generalization. Comparing PGO on them would
require a separate training/holdout protocol for this executable.

## Payload pipeline

Twelve configurations compare copying versus borrowing immutable input,
64-byte/4-KiB/64-KiB records, and one/16 records per stream item. Every payload
word is consumed by a checksum scan. Source, map and ordered sink form a
complete application-like scan pipeline, not a parser or storage benchmark.

Input generation and expected checksums are outside the timed interval.
The copy source copies the payload into the item's arena; the borrow source
stores a view into input held until the whole stream returns. Both variants
write per-record checksums into item-owned storage and validate ordered
delivery. There is no copy-back pass. They perform identical checksum work
and produce identical results across batching, variants and worker widths.

Each timing includes stream setup, mapping, sink validation, cleanup and
teardown. Warm-ups are unreported; variant order alternates across samples.
Quick runs additionally exercise unreported early sink stops with both
ownership modes and both batch sizes. Cleanup must balance source attempts
and return the retained payload count to its starting value, including
discarded items.

`bytes_copied` counts explicit payload copying only, not descriptors, checksum
stores or kernel traffic. `peak_live_payload_bytes` is the input plus the
maximum concurrently retained copied payload, tracked by source/cleanup on
the coordinator. `retained_payload_bound_bytes` is input plus a full window
of copies (or input alone for borrowing). Neither includes arena headers,
commit rounding, scratch, descriptors or checksum arrays. Both variants keep
the complete input alive: this does not model a copier that can release input
chunks sooner.

Full record counts are 1024 for the two smaller sizes and 128 for 64 KiB.
Quick counts are 128 and 32 respectively. Window 16 is fixed, so comparisons
change payload ownership/batching, not the requested window.

## Scheduling shape

Six configurations use the same structured stream:

- Balanced long mapping, work 16.
- Stragglers: every 64th item, including the first, has work 2048 instead of
  16; requested windows 4 and automatic are compared.
- A source-bound and a sink-bound case each add work 256 on the coordinator.
- A 64-item call after an unmeasured 2 ms sleep.

Long calls contain 8192 items, or 512 in quick mode. The automatic window
depends on width. Five shapes yield six configurations because stragglers
have two window settings. The `work` field here is a shape ID, 0..4 in the
order above; callback work is deterministic and documented rather than
randomized. These cases isolate serial stages, ordered head-of-line blocking
and short-call lifecycle overhead; they are not a statistical heavy-tail
model. The idle delay does not prove that every helper parked.

Input order, all results and source/sink side-work checksums are verified.
Timing includes source/sink work and the full stream lifecycle, but excludes
expected-result computation and the idle delay. Executor startup is outside
all scenario timings; the fixed suite measures startup separately.

## Allocation lifetimes and working sets

`mixed_lifetimes` creates one private heap per task. A quarter of its objects
remain pinned while the rest are replaced in a permuted order or resized.
The nine sizes include 127/129-byte class boundaries and 256-KiB/256-KiB+1
small/large boundaries. Objects touch and verify endpoints, not every byte.
Resizes verify preserved data and count the payload copied by moving resizes.
These are whole heap-lifecycle timings, including parallel dispatch,
creation/destruction and endpoint validation, not pure allocation latency.

Full runs use 16 tasks, 64 objects/task and 16 churn cycles; quick runs use
four tasks, 16 objects/task and three cycles. Total work is independent of
worker count. `operations` counts allocate/free/resize calls, excluding
creation/destruction; every heap ends with zero live requested bytes.
No allocator is accessed by more than one thread at a time.

The sum of task-local peak requested payload is a conservative retained
payload bound, including the transient old-plus-new payload during moving
resize. It is not a measured simultaneous process peak, so the peak column
is `NA`. Class retention, metadata and RSS are not measured here.

`copy_reused` and `copy_rotating` copy the same number of 64-KiB chunks, using
one source/destination pair or rotating across 2048 pairs (32 in quick mode).
The active working sets are 128 KiB versus 256 MiB in full mode, or 4 MiB in
quick mode. Both cases retain the complete buffer allocation, and initialization
pre-touches it. "Rotating" is a reuse policy, not a claim of cold caches or a
guaranteed DRAM measurement. All written destinations are verified outside
timing. Variant order alternates and both variants produce the same checksum.
These copy cases run serially even when the executor has multiple workers.

## Output, validation and interpretation

The new version-1, 20-column CSV is separate from the fixed suite's schema:

```text
family,case,repeat,workers,active_workers,records,bytes_per_record,batch_records,grain,window,work,working_set_bytes,buffer_policy,operations,operation_unit,ns,bytes_copied,peak_live_payload_bytes,retained_payload_bound_bytes,checksum
```

Units are explicit: records, heap calls or bytes. Unknown/inapplicable memory
measurements are `NA`, not zero or RSS estimates. Scheduling and mixed-heap
working sets are unknown. Checksums are unsigned 64-bit values and are
compared as strings by the report validator to avoid floating-point rounding.

Each process emits two quick or five full samples after warm-up. The runner
retains every raw CSV/log, rotates family order and reverses width order in
the second full round. Its environment/build manifests include the embedded
compiler/compile flags, OS/hardware/power information, source and binary
hashes, run order and deadlines. Only a directory with a `complete` marker
passed validation and unchanged-source/binary checks. A successful process
that reports an item-reservation-driven stream-window reduction is rejected:
its requested window would not describe the measured execution.

[scenarios_report.awk](../../src/tools/scenarios_report.awk) validates exact
case matrices, repeats, widths, copy/retention accounting and checksums before
publishing `summary.csv`. It takes the median within each process, then reports
the median/minimum/maximum of those process medians, sample/process counts,
normalized ns/operation, worker participation range and observed memory
maxima. Raw repeats are not treated as independent process replications.
Three processes establish a useful diagnostic spread, not a confidence
interval. No tail-percentile claim is made from five samples.

There is no global score across unlike operation units. Use related
configurations to test one hypothesis, then retain improvements only if the
fixed suite and the combined pipeline preserve behavior and performance.
The suite still does not cover completion I/O, mapped-file performance,
general parsing, statistically distributed service latency, hardware counters
or other operating systems at execution time.

## Recorded run: 2026-11-17

The [full-LTO collection](../../build/macos/aarch64/results-scenarios/release-lto/)
contains 54 raw CSVs and 1,890 reported samples at requested widths
1, 2, 4, 8, 12 and 16. The
[summary](../../build/macos/aarch64/results-scenarios/release-lto/summary.csv)
has 126 configurations, each summarized from three processes with five
samples per process. Source/binary hashes, flags, environment, order, logs
and the completion marker are retained alongside it.

The machine was a Mac16,6 with 16 logical CPUs and 64 GiB of memory, running
macOS 27.2.1 / Darwin 27.2.0. Compilation used Homebrew Clang 23.1.5, full LTO
and the bespoke linker, without PGO or diagnostic instrumentation. Collection
was sequential and did not overlap this task's builds or tests. The host was
shared, not isolated from background activity; no affinity or QoS changes
were made.

Selected results at requested width eight follow. All times are microseconds;
the range is the minimum and maximum of three process medians, not a
confidence interval. Pipeline windows are 16.

| Configuration | Median | Process-median range |
|---|---:|---:|
| Borrow 1,024 x 64-byte records, batch 1 | 310.417 | 282.333-346.333 |
| Borrow 1,024 x 64-byte records, batch 16 | 78.833 | 77.125-84.333 |
| Copy 128 x 64-KiB records, batch 1 | 413.458 | 404.250-418.583 |
| Borrow 128 x 64-KiB records, batch 1 | 94.458 | 93.625-100.583 |
| Copy 128 x 64-KiB records, batch 16 | 674.500 | 665.208-696.584 |
| Copy 256 MiB through a reused pair | 2,136.875 | 2,129.333-2,140.333 |
| Copy 256 MiB through rotating pairs | 5,447.875 | 5,321.500-5,567.167 |
| Stragglers, automatic window | 2,831.792 | 2,799.000-2,833.625 |
| Stragglers, window 4 | 7,985.208 | 7,379.792-8,108.500 |

These are workload comparisons, not runtime before/after speedups. They
identify distinct hypotheses:

- Batching reduces short-record pipeline overhead, but does not uniformly
  improve large copied records.
- Borrowing immutable input avoids explicit payload copies and copied-payload
  retention; its large-record result does not establish a general zero-copy
  application speedup.
- Rotating buffers expose costs hidden by a repeatedly reused pair. Both
  cases retain 256 MiB, but their active source-plus-destination footprints
  are 128 KiB and 256 MiB respectively.
- Ordered stragglers remain sensitive to the available stream window.
  Additional workers or a small window are not automatic throughput wins.

Validation also passed for native, full-LTO, native-debug and diagnostic
builds, including copy/borrow equivalence, early-stop cleanup, exact matrices,
malformed-input rejection, reservation-warning rejection and process-median
aggregation. Quick eight-worker diagnostic captures for all three families
were parsed in `perf`, `profile` and `strace` modes with successful status
and zero dropped events. The four original full-LTO benchmark binaries
remained byte-for-byte identical after rebuilding; ordinary runtime checks,
audits and freshly trained baseline PGO-use checks passed. The optional
scenarios remain outside that per-program training corpus.
