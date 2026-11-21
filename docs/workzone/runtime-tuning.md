# Staged runtime and size tuning

These are implementation measurements, not changes to the requirements in
[memory](../memory.md) or [threading](../threading.md).

## Outcome

The changes were implemented and checked in the proposed order:

1. Replace rebased benchmark-name pointers with fixed-width character rows.
2. Budget stream helper wakeups and coalesce completion notifications.
3. Internalize whole-program C while preserving native/compiler roots;
   add isolated, optional Os/Oz release policies.
4. Try exact-size macOS VM reservations before padded alignment.

The final O2 run improves the 16-worker, window-4 cheap stream from 12.862
to 1.971 ms, and eight-worker mixed heap lifetimes from 34.029 to 26.604 ms.
Primitive/scenario executables lose an avoidable data page. Internalization
reduces code even when file-page counts do not change.

These are not universal wins. The 16-worker, window-16 cheap stream regresses
from 4.245 to 4.838 ms; the small reused-copy scenario is about 5% slower.
Os/Oz and PGO have additional tradeoffs below. O2 remains the default policy;
LTO and PGO remain opt-in.

## Evidence and method

The [preserved corpus](../../build/macos/aarch64/results-runtime-tuning-20261117/)
contains binaries, source archives, build/check logs, recordings, raw CSVs,
environment information, run order and hashes.

| Snapshot | Change relative to preceding relevant snapshot |
| --- | --- |
| `00-before` | Original full-LTO O2 |
| `01-tables` | Benchmark character rows |
| `02-wakes` | Stream notification changes |
| `03-internalize` | Native-root-aware internalization |
| `04-Os`, `05-Oz` | Size policies, before VM change |
| `06-vm` | Final O2 runtime, including VM change |
| `07-vm-Os`, `07-vm-Oz` | Final size-policy runtimes |
| `00-pgo-before`, `08-pgo-final` | Old and freshly retrained PGO production tools |
| `09-linker-tables` | Final linker-only table follow-up and source archive |

The [main collection](../../build/macos/aarch64/results-runtime-tuning-20261117/final-measurement/)
interleaves all nine non-PGO runtime snapshots: 594 CSVs, 113913 measurements,
847 configurations per snapshot. Memory/primitives run at width 1;
parallel/stream and all three scenario families run at widths 1/4/8/16.
Each configuration has three process rounds and five samples per process,
except the deliberately one-shot executor-start measurement.

Tables report the median of the three process medians. Brackets give their
minimum and maximum, not confidence intervals. Variant order reverses in
round two and rotates in round three. Workloads are full-sized, not quick.
The collector validates matching configuration matrices, repeat sets,
worker widths and checksums, rejects reduced stream windows, and verifies
input hashes again before writing `complete`. Address-dependent arena
checksums and clock/executor-start checksums are excluded from cross-build
checksum equality. Below-clock-resolution zero medians have no speedup ratio.

Hardware/software: Apple M4 Max, 16 logical CPUs, 64 GiB, macOS 27.2.1 /
Darwin 27.2.0, LLVM 23.1.5. This is a shared desktop, not an isolated host:
the main collection began with load averages 11.21/10.11/7.90. No other
project build, diagnostic capture or benchmark ran concurrently with the
timing collection, but unrelated host work remained uncontrolled. No affinity,
QoS or power changes were made; a worker width does not specify core placement.
Treat small differences and oversubscribed scheduling results cautiously.

These are freestanding before/after comparisons, not new libc/pthread
measurements. The earlier [hosted comparison](comparison.md) remains separate.

## 1. Name tables and actual sizes

The primitive/scenario name tables contained only 56/40 rebased bytes, but
forced writable file-backed data pages. Character rows eliminate the pointers.
This alone saves 16432 file bytes in each executable. It is a layout saving,
not 16 KiB of removed instructions: primitive code actually grows by 32 bytes
at this stage, and its readonly string/constant accounting also changes.

Final sizes below are **file bytes / `__text` bytes**, not rounded estimates:

| Program | Original O2 | Final O2 | Final Os | Final Oz |
| --- | ---: | ---: | ---: | ---: |
| memory | 33004 / 19272 | 33004 / 17272 | 16588 / 10328 | 16588 / 9240 |
| parallel | 33004 / 16280 | 33004 / 15688 | 16588 / 10680 | 16588 / 9384 |
| stream | 33004 / 16568 | 33004 / 16440 | 16588 / 10760 | 16588 / 9816 |
| primitives | 33020 / 9188 | 16588 / 8692 | 16588 / 5876 | 16588 / 5572 |
| scenarios | 65852 / 32080 | 49420 / 31408 | 33004 / 20432 | 33004 / 17920 |
| linker | 33004 / 21068 | 33004 / 19740 | 33004 / 16556 | 33004 / 14908 |

The [main size CSV](../../build/macos/aarch64/results-runtime-tuning-20261117/final-measurement/sizes.csv)
also records constants, C strings, data, GOT and BSS, including every
intermediate stage.

There was a follow-up discovered during measurement: initial Os/Oz linkers
had smaller code but **grew to 49436 file bytes**. A six-pointer PGO-boundary
name table survived size optimization and introduced 48 rebased data bytes.
Replacing it with character rows removes that extra page; both final linkers
are 33004 bytes. This evidence is retained, not overwritten.
The [final linker sizes and hashes](../../build/macos/aarch64/results-runtime-tuning-20261117/09-linker-tables/sizes.csv)
supersede only the main CSV's linker rows. All measured runtime/checker
executables were verified byte-identical after this linker follow-up,
including PGO. Linker execution speed itself was not benchmarked.

## 2. Stream coordination

Publication estimates the helpers needed for currently queued items, accounting
for awake helpers and reserving an item for the caller. It no longer requests
all available helpers for every refill. The caller still maps unclaimed work;
the estimate is not a progress condition.

Completion notification increments a sequence by two. Its low bit is the
coordinator's armed wait token. A completion clears that token with a CAS
before waking; the clear changes the actual kernel wait word, so a delayed
completion cannot silently disarm a subsequent wait. A failed clear due to
a newer completion transfers notification responsibility to that completion.
The specification records the sequence-wrap assumption.

Two preliminary versions using a separately cleared sleeping flag hung under
small-window perturbation stress and were discarded. The retained one-word
protocol passes those cases, including delayed maps and recovery/cleanup.

Isolated wake change, `01-tables` to `02-wakes`, all times in ms for 8192 items:

| Work / width / window | Before [range] | After [range] | Before/after |
| --- | ---: | ---: | ---: |
| Heavy / 8 / 4 | 6.772 [6.764, 6.876] | 3.851 [3.246, 3.912] | 1.76x |
| Heavy / 16 / 4 | 14.044 [13.825, 17.237] | 3.603 [3.499, 3.677] | 3.90x |
| Cheap / 16 / 4 | 13.825 [12.376, 16.361] | 2.608 [1.817, 2.715] | 5.30x |
| Cheap / 8 / 4 | 2.043 [2.001, 2.568] | 2.184 [1.981, 2.265] | 0.94x |
| Cheap / 16 / 16 | 4.466 [4.463, 5.414] | 5.939 [4.434, 5.979] | 0.75x |
| Heavy / 16 / automatic | 2.727 [2.197, 2.946] | 2.841 [2.591, 3.044] | 0.96x |

End-to-end original to final O2, including the later stages:

| Work / width / window | Before [range], ms | Final [range], ms | Before/final |
| --- | ---: | ---: | ---: |
| Cheap / 16 / 4 | 12.862 [12.674, 15.560] | 1.971 [1.850, 2.007] | 6.53x |
| Heavy / 16 / 4 | 16.903 [16.170, 18.694] | 3.719 [3.592, 3.882] | 4.54x |
| Heavy / 8 / 4 | 6.817 [6.688, 6.877] | 3.858 [3.431, 4.273] | 1.77x |
| Stragglers / 16 / 4 | 17.436 [16.110, 17.866] | 7.436 [7.310, 7.492] | 2.34x |
| Cheap / 16 / 16 | 4.245 [3.918, 5.185] | 4.838 [4.645, 5.161] | 0.88x |
| Stragglers / 16 / automatic | 3.588 [3.551, 3.687] | 3.920 [3.773, 3.959] | 0.92x |

Window 1 remains inline and essentially unchanged. Wider windows are not
claimed as uniformly improved. Raw results include all pipeline, scheduling
and allocation configurations, not just these examples.

## 3. Internalization and size-policy tradeoffs

[The LTO driver](../../src/linker/lto.sh) discovers undefined native-object
symbols, preserves their IR names and the compiler's stack-canary roots,
then internalizes before profiling/optimization. All accompanying native
objects must be listed, including the profile exporter for root discovery
in both generation and use. Only generation links that exporter.
This avoids linkage-dependent profile-name mismatches.

Internalization alone reduces `__text`, for example memory 19272 to 17176,
primitives 9220 to 8596, and linker 21068 to 19644 bytes. It also improves
the 8192-operation pool reuse allocation case from 21.291 [21.291, 22.541]
to 9.417 [9.167, 10.542] us, 2.26x. It is not universally faster:
the eight-worker, grain-1 claim case changes from 4.928 to 5.306 ms,
with overlapping process ranges.

`OPTIMIZE=Os/Oz` selects frontend size attributes and native code generation;
LLVM 23's link pipeline remains `lto<O2>`, because it rejects `lto<Os/Oz>`.
See [build details](implementation.md#optional-size-policies).

Some final size-policy costs, measured against final O2:

| Case | O2 | Os | Oz |
| --- | ---: | ---: | ---: |
| 262144 warm arena bumps, us | 409.958 | 510.666 | 752.708 |
| 8192 heap reuse allocations, us | 35.959 | 50.750 | 45.500 |
| One-worker 131072 grain-1 claims, us | 259.333 | 262.417 | 536.791 |
| Eight-worker cheap window-1 stream, us | 130.708 | 151.041 | 214.333 |
| Eight-worker heavy window-16 stream, ms | 1.417 | 1.360 | 1.366 |

Os is a useful compact option, not a free speedup. Oz often removes more
code without saving another file page, while slowing small serial paths.
Keep O2 for the speed-oriented default and choose sizes per application.

### Fresh PGO

The original corpus was preserved and the unchanged training list retrained
after the runtime/internalization changes. Separate interleaved full-workload
collections compare
[old and final PGO](../../build/macos/aarch64/results-runtime-tuning-20261117/pgo-measurement/)
and [final O2 versus final PGO](../../build/macos/aarch64/results-runtime-tuning-20261117/final-pgo-choice/).
Each contains 60 CSVs / 22794 measurements at widths 1/4/8/16.
Scenarios remain outside the per-program PGO corpus.

Final O2 versus PGO, with process-median ranges:

| Case | O2 [range], us | PGO [range], us | O2/PGO |
| --- | ---: | ---: | ---: |
| 262144 warm arena bumps | 403.250 [401.875, 410.917] | 359.458 [357.042, 367.542] | 1.12x |
| One-worker grain-1 claims | 285.167 [265.625, 347.000] | 132.833 [129.667, 132.833] | 2.15x |
| Eight-worker grain-1 claims | 5205.083 [5062.792, 5600.833] | 5213.334 [4599.167, 5333.875] | 1.00x |
| Serial claim reference, width 8 | 33.208 [32.459, 33.250] | 103.416 [97.292, 106.417] | 0.32x |
| Cheap stream, width 16/window 4 | 1951.333 [1921.583, 2179.500] | 2280.000 [2162.667, 2788.625] | 0.86x |

The serial claim reference does not dispatch workers; its regression is a
compiler/profile tradeoff, not evidence of slower multicore coordination.
PGO is not made the default. Compared with old PGO, final PGO's cheap/heavy
16-worker window-4 streams improve 7.07x/4.87x; those are combined runtime
changes, not the incremental benefit of PGO.
Production PGO has the same benchmark file sizes as final O2, with smaller
code: memory 16952, parallel 15672, stream 16136 and primitives 8276 bytes.

## 4. VM lifetime overhead and diagnostic counts

macOS first tries an inaccessible exact-size reservation. If the result is
64 KiB aligned it is retained; otherwise it is released and the original
padded alignment path runs. No heap/stream workspace cache, retained physical
memory or API ownership change is introduced. Guards, zero/recommit semantics,
whole-range release and explicit failure handling remain.

Isolated VM change, internalized O2 to final O2:

| Mixed heap lifetimes | Before [range], ms | After [range], ms | Before/after |
| --- | ---: | ---: | ---: |
| Width 1 | 35.659 [34.753, 36.616] | 33.850 [32.253, 33.975] | 1.05x |
| Width 8 | 30.786 [30.593, 34.014] | 26.604 [26.442, 27.855] | 1.16x |
| Width 16 | 40.908 [35.174, 41.080] | 34.883 [34.125, 37.348] | 1.17x |

The simple 32-MiB arena-constructor microbenchmark instead regresses from
3.459 [3.292, 4.042] to 4.583 [3.541, 4.667] us. A missed exact-size attempt
adds calls, and a single reservation is sensitive to address placement.
The fast path is not a claim that every constructor becomes faster.

[Before/after diagnostics](../../build/macos/aarch64/results-runtime-tuning-20261117/diagnostics/)
use eight workers and quick workloads, with 131072 event slots per worker.
All four recordings have status zero, zero dropped events and valid perf,
profile and strace reports. Counts, not instrumented durations:

| Calls | Before | After |
| --- | ---: | ---: |
| Allocation `mmap` | 188 | 190 |
| Allocation `munmap` | 370 | 187 |
| Allocation `mprotect` | 406 | 406 |
| Stream `ulock_wake` | 3546 | 2421 |
| Stream `ulock_wait` | 3974 | 3469 |

The allocation trace has 186 aligned exact-size hits and two padded
fallbacks out of 188 reservations. The stream trace has 326 hits and one
fallback out of 327. Allocation VM calls total 964 to 783, about 19% fewer;
unmaps fall about 49%. Stream wake calls fall about 32%. Scheduling and ASLR
change these counts; inclusive parked-worker durations are not CPU costs.
The recordings observe only the runtime's wrappers, not implicit libSystem.

## Validation and reproduction

Completed checks:

- Native and full-LTO release/debug runtime and scenario checks; final
  Os/Oz release checks, signing/import/W^X audits and linker checks.
- Native-only C function/data roots, IR internalization, optimized helper
  folding, unreachable code removal, malformed input, atomic output
  preservation and byte-identical linker self-links. Debug does not require
  folding frontend `optnone` functions.
- Perturbation stress with 200000 jobs/items at widths 1/2/4, focused
  small-window stress at 4/8 workers, and delayed-map/recovery/cleanup cases.
- Simultaneously held aligned VM reservations with endpoint writes,
  permuted releases and overflow rejection; existing guards and recommit tests.
- Diagnostic integration and all real recordings parsed in all three modes.
- Fresh PGO training/use, identical native root sets, real profile export
  after the final linker change, and 200000-job/item PGO release checks at
  widths 1/2/4. No profile mismatch warnings were waived.
- Rejection of non-LTO, debug and PGO combinations with size policies;
  actual Os/Oz performance-runner smoke collections.
- Linux x86-64/AArch64 release cross-builds and ELF audits, not execution.
  Edited shell scripts pass syntax checks.

Build the speed-oriented LTO version:

```sh
make -j4 LTO=1 all experiments audit linker-check check experiments-check \
  CC=/opt/homebrew/opt/llvm/bin/clang
```

Add `OPTIMIZE=Os` or `OPTIMIZE=Oz` for a size policy, or use the
[separate PGO workflow](implementation.md#optional-freestanding-pgo).

The corpus includes a host-only Python-standard-library
[measurement driver](../../build/macos/aarch64/results-runtime-tuning-20261117/tuning_measure.py);
it is not a project build/runtime dependency. From the project root:

```sh
r=build/macos/aarch64/results-runtime-tuning-20261117
timeout 1800 python3 "$r/tuning_measure.py" "$r/repeat-main" \
  "$r/00-before" "$r/01-tables" "$r/02-wakes" "$r/03-internalize" \
  "$r/04-Os" "$r/05-Oz" "$r/06-vm" "$r/07-vm-Os" "$r/07-vm-Oz"
TUNING_SCOPE=baseline timeout 900 python3 "$r/tuning_measure.py" \
  "$r/repeat-pgo-choice" "$r/06-vm" "$r/08-pgo-final"
```

Output directories must be new. The
[process summaries](../../build/macos/aarch64/results-runtime-tuning-20261117/final-measurement/summary.csv)
and [stage comparisons](../../build/macos/aarch64/results-runtime-tuning-20261117/final-measurement/comparisons.csv)
include unfavorable cases. Baseline configuration keys are
`case|workers|size|grain|work|units`; scenario keys follow
`family|case|workers|records|bytes_per_record|batch_records|grain|window|work|working_set_bytes|buffer_policy|operations|operation_unit`.

No safety checks were removed. The experimental private Darwin ABI and the
macOS loader's implicit libSystem boundary remain unchanged; these results
do not establish Windows support or Linux execution correctness.
