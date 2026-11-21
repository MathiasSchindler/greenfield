# Runtime diagnostics on macOS ARM64

This is implementation/tooling documentation, not part of the
[memory](../memory.md) or [threading](../threading.md) specification.

## Scope

[rtinspect.c](../../src/tools/rtinspect.c) is a freestanding C11 reporting tool
with three modes:

| Mode | Reports | Does not provide |
| --- | --- | --- |
| `perf` | allocation/executor software counters, per-worker call counts, errors and elapsed-time summaries | PMU counters, cycles, cache misses or instruction samples |
| `profile` | inclusive elapsed time, completions and pending calls for named runtime regions and callback identities, sorted by total elapsed time | self CPU time, arbitrary C function instrumentation, symbolized stacks or sampling |
| `strace` | recorded runtime syscall numbers, seven raw arguments, normalized results, durations and worker/kernel-thread IDs | arbitrary-process attachment, kernel tracing or pointer/string dereferencing |

These are cooperating-runtime tools, not canonical perf/strace replacements.
The newos tools supplied useful precedents: its perf sampler requires Linux
`perf_event_open`; its macOS tracing uses runtime cooperation. The project
keeps its existing freestanding ABI and helpers rather than importing the
newos runtime or hosted tooling.

The collector is [diagnostics_macos.c](../../src/shared/diagnostics_macos.c).
It is separate from [profile_macos.c](../../src/shared/profile_macos.c), which
writes LLVM counter profiles for [PGO](implementation.md#optional-freestanding-pgo),
not timing/hot-path reports. The formats are not interchangeable.

No libc, pthread or compiler-rt import was added. Neither collection nor
reporting requires root, debugging entitlements or a SIP change. The existing
[macOS loader/private-thread ABI limitations](implementation.md#macos-startup-investigation-and-compatibility)
still apply.

## Build and run

```sh
make diagnostics-check CC=/opt/homebrew/opt/llvm/bin/clang
# Or use optimized whole-program C:
make LTO=1 diagnostics-check CC=/opt/homebrew/opt/llvm/bin/clang

RT_DIAG_FILE=stream.diag RT_DIAG_EVENTS=32768 WORKERS=8 timeout 120 \
  build/macos/aarch64/lto/diagnostics/release/bench_stream --quick > stream.csv

build/macos/aarch64/diagnostic-tools/rtinspect perf stream.diag > perf.csv
build/macos/aarch64/diagnostic-tools/rtinspect profile stream.diag > profile.csv
build/macos/aarch64/diagnostic-tools/rtinspect strace stream.diag > syscalls.csv
```

`RT_DIAG_FILE` must name a new file in an existing directory. Creation is
exclusive, with mode 0600; an existing file is never overwritten.
`make diagnostic-tools` builds only the reader.
`make diagnostics` builds the reader and instrumented tools;
`DIAGNOSTICS=1 all` selects instrumented programs directly. Native outputs
are under `build/macos/aarch64/diagnostics/PROFILE`; LTO outputs add `lto/`
before `diagnostics/`. Debug is supported as well.

Ordinary builds preprocess out the hooks and do not link the collector.
The linker and reader are always uninstrumented. In a diagnostic build,
omitting `RT_DIAG_FILE` disables recording, allowing ordinary correctness
checks; an explicitly empty path is an error. Diagnostic build headers carry
the `-diagnostics` suffix. Do not use even an inactive diagnostic build as
the production performance baseline.

`RT_DIAG_EVENTS` is a per-worker capacity, defaulting to 8192, with a maximum
of 1048576. A record is 96 bytes, so the default active-worker buffer is
768 KiB, plus fixed bookkeeping. Buffers are allocated as workers register.
Setting the capacity to 0 keeps summaries but disables individual records;
`strace` explicitly rejects such a file. Exhausting a positive capacity
drops later records, not summary updates. Both collection and reporting warn,
and report metadata gives the total dropped count.

Diagnostics and LLVM PGO generation/use are intentionally separate build
modes; combining them is rejected. After runtime/source changes, retrain PGO
as usual. No profile corpus is deleted by selecting the diagnostic mode.
Linux and Windows diagnostic backends are not implemented.

## Reading the reports

CSV comments identify the collection interval, program return status,
registered workers, capacity and dropped events. The reader's exit status
describes successful parsing/reporting, not the recorded program's status.
Per-worker rows carry both the logical `Ctx` worker and its kernel thread ID.
Memory counters are aggregated across owner-address shards and use
`worker=all`, not a guessed thread attribution.

`profile` and `perf` summary rows include:

- `calls`, `completed` and `pending`: calls begun before collection stopped,
  completed calls, and their difference.
- `units`: requested indices for loop/body scopes, calls for stream stages,
  and requested byte counts for read/write/mapping syscalls where applicable.
- `errors`: negative completed results. EOF, successful stop and a boolean
  false callback are not automatically errors.
- `inclusive_ns` and `max_ns`: elapsed durations of completed calls only.
  Nested regions overlap, and different workers can overlap. Do not sum
  these as a partition of CPU or wall time, or derive CPU percentages.
- `tag`: requested grain for `par_for`, requested window for `par_stream`
  (0 still means automatic), and callback identity for body/source/map/sink.
  Callback IDs are unsigned address offsets from `tool_main`, modulo 2^64:
  stable under ASLR for the same binary, but not symbolized names or stable
  identifiers across builds. `board_retire` uses tag 0.

Named scopes cover whole parallel loops, individual loop callbacks, board
retirement, whole streams and source/map/sink stages. Map timing surrounds
the recovery boundary, so item-arena exhaustion can still complete that
scope with `STREAM_NO_MEMORY`. A nonlocal exit abandoning some other scope
leaves it pending rather than inventing an exit event.

Memory/executor counter units:

| Counter | Units |
| --- | --- |
| `arena_alloc` | requested bytes from successful bump allocations |
| `arena_reset` | bump bytes in use before reset, excluding the arena header |
| `pool_alloc`, `pool_free` | slot bytes |
| `heap_alloc`, `heap_free` | requested bytes for successful operations |
| `allocation_failure` | 0; counts arena/heap exhaustion paths |
| `parallel_claim` | indices in successfully claimed parallel chunks |
| `claim_overshoot`, `stream_cas_miss` | 0; counts unsuccessful attempts |
| `board_scan` | board slots examined |

These are operation/request counters, not live-byte, fragmentation or RSS
accounting. A same-class heap resize is not a new heap allocation.
Raw syscall arguments are numbers/addresses; the reader never follows them.
Trace rows are grouped by worker and ordered by that worker's call entry,
not globally sorted. A call still blocked at collection stop is `pending`
with duration/result `NA`, not a successful zero-duration call.

## Overhead and collection boundaries

Use diagnostics to find hypotheses, then measure an ordinary release build.
Timers, atomics, summary lookups and buffer writes perturb short callbacks.
Syscall recording also performs a raw kernel-thread-ID lookup. Its reported
interval includes wrapper bookkeeping and descheduling, not just kernel
service time. No observer-overhead subtraction is attempted.

Each worker writes its own bounded event storage. Allocation/executor
counters use 64 owner-address shards with atomics; collisions remain
possible. There is no global file lock/write for every event. At normal
`tool_main` return, collection stops, in-flight record/counter writers drain
with a one-second deadline, and the collector writes summaries/records plus
a completion footer. Existing blocked syscalls do not have to return.
Collector I/O, buffer mappings and thread-ID lookups are excluded from the
observed syscall stream.

The recording interval excludes dyld/startup before diagnostic initialization
and process exit after the final snapshot. It sees only calls through the
project's Darwin wrapper, not implicit libSystem operations or arbitrary
assembly `svc` instructions. Fatal exits, signals, timeouts and crashes may
leave only an incomplete file; the reader rejects it. Live flushing, external
attachment, instruction/stack sampling, PMU counters, arbitrary function
profiling and symbol maps remain future work.

The versioned little-endian format is in
[diagnostics_format.h](../../src/shared/diagnostics_format.h). The reader
checks structure sizes/version, workers, scope/syscall codes, counts,
timestamps, record-loss accounting and a completion footer, rejecting
truncation and trailing bytes.

## First evidence-driven change

Raw observations and uninstrumented measurements are in
[results-diagnostics](../../build/macos/aarch64/results-diagnostics/).
This run used the same Apple M4 Max / Darwin 27.2 desktop and LLVM 23.1.5.

An eight-worker quick stream observation recorded 8765 wait calls, 7369 wake
calls and 24 board retirements. Its six single-window calls accumulated
8.945 ms, versus 2.367 ms for six window-16 calls. These instrumented times
were a clue, not a production speedup measurement.

The resulting change keeps an effective one-item stream window on its
calling thread, without a stream board publication or wake. There is no
independent map work to overlap in that window. Executor startup is unchanged,
and a mapper's nested `par_for` can still use the workers. Cleanup, ordering,
source/map/sink errors and recovery retain the same paths.

The follow-up observation had 4076 waits, 3855 wakes and 18 retirements.
The six single-window calls accumulated 1.827 ms; other windows still publish.
Total wait durations include parked workers and are not CPU consumption.

The separate
[uninstrumented LTO comparison](../../build/macos/aarch64/results-diagnostics/stream-inline/summary.tsv)
used three interleaved before/after process rounds, five samples each,
full 8192-item workloads, widths 1/2/4/8 and 120-second deadlines. All 24 CSVs /
1080 rows passed matrix, repeat, checksum and rate checks. Every final
window-1 sample observed exactly one mapper worker.

| Work | Workers | Window | Before | After | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| Cheap map | 2 | 1 | 670.125 us | 130.583 us | 5.13x |
| Cheap map | 4 | 1 | 1264.042 us | 128.541 us | 9.83x |
| Cheap map | 8 | 1 | 6951.917 us | 132.125 us | 52.62x |
| Heavy map | 8 | 1 | 26.523 ms | 6.288 ms | 4.22x |
| Cheap map | 8 | 16 | 2.390 ms | 2.456 ms | 0.97x |
| Heavy map | 8 | 16 | 1.338 ms | 1.365 ms | 0.98x |

No affinity/QoS or power control was imposed. Window 16 is deliberately not
claimed as improved. At width 1/window 1 the cheap-map median was
131.583/137.875 us before/after, about 5% slower; that path was already inline.
Desktop variance and layout effects remain. See the raw
[environment and hashes](../../build/macos/aarch64/results-diagnostics/stream-inline/)
when interpreting small changes.

Focused diagnostic fixtures pass in native, LTO and LTO-debug builds:
exact allocation/claim totals, helper participation, EBADF results, pending
spans, capacity loss with complete summaries, summaries-only mode, exclusive
creation, nonzero program status reporting, malformed/truncated/trailing
input, and nested-map recovery. Ordinary release/debug checks, 200000-job/item
LTO perturbation stress, import/signing/W^X audits and linker fixtures also
pass. Ordinary release objects contain no diagnostic references. PGO was
retrained and its release checks passed after the runtime change.

The real quick memory and parallel benchmarks also produced valid reports
in all three modes with `WORKERS=1` and `WORKERS=8`, without event loss.
The memory-only benchmark does not start the executor and correctly registers
only its caller even with `WORKERS=8`.
The single-worker parallel trace uses 131072 event slots: its earlier
32768-slot run dropped 37203 records while preserving summaries. That
[capacity probe](../../build/macos/aarch64/results-diagnostics/capacity-probes/)
is retained separately; the final reports have no drops.

## Further wake and VM tuning

The [staged runtime-tuning report](runtime-tuning.md) pairs production timings
with a subsequent eight-worker, quick-workload observation:

| Workload / calls | Before | After |
| --- | ---: | ---: |
| Stream `ulock_wake` | 3546 | 2421 |
| Stream `ulock_wait` | 3974 | 3469 |
| Allocation `munmap` | 370 | 187 |
| Allocation `mmap` | 188 | 190 |
| Allocation `mprotect` | 406 | 406 |

All four observations returned status zero, recorded zero drops and parsed
in all three reader modes. These counts vary with scheduling and address
placement; they are not CPU samples or production timing improvements.
The extra mmap calls show that the exact-size reservation attempt can miss
alignment and require a padded fallback. Full results, old/new binaries,
recordings and reports are preserved in
[the tuning corpus](../../build/macos/aarch64/results-runtime-tuning-20261117/).
