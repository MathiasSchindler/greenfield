# Implementation status and development workflow

For a hands-on introduction to writing applications, start with the
[freestanding C11 tutorial](../tutorial/README.md) and its runnable examples.

This document records implementation details, validation status, build tools
and platform investigations. It is not normative. The specifications are
[memory](../memory.md) and [threading](../threading.md). Benchmark usage and
results are in [benchmarks](benchmarks.md); rationale and performance estimates
are in [design notes](design-notes.md). The separate
[hosted comparison](comparison.md) records libc/pthreads reference code and
measurements.
Optional [scenario experiments](scenarios.md) exercise combined workloads
without changing the fixed benchmarks or their PGO training corpus.
The [runtime diagnostics guide](diagnostics.md) describes the optional
cooperative `perf`, `profile` and `strace` reports and the first optimization
validated using them.
Subsequent [runtime and size tuning](runtime-tuning.md) records staged
wakeup, internalization, size-policy and VM measurements, including regressions.

## Shared runtime

[src/system/greenfield](../../src/system/greenfield/) contains the guest
runtime: the boot syscall wrapper, completion-based I/O, IPv4/TCP/DNS,
and the Docs guest entry and platform adapter. The kernel selects these
sources separately from the hosted runtime. Shared TLS keeps the same
state layout in both builds; callers can request handshake timing without
changing that state.

[src/shared](../../src/shared/) contains an initial implementation, not a
certified implementation of every requirement in the specifications:

- [memory.h](../../src/shared/memory.h) and
  [memory.c](../../src/shared/memory.c): aligned VM reservations, guarded arenas,
  scratch checkpoints, generation pools, exact-size checked heaps and the
  large-object registry. Constructors can fail; allocation operations recover
  or terminate. `heap_create(..., 0)` selects an unlimited requested-byte
  budget. Pool capacity includes the permanently unavailable slot 0.
- [os_linux.c](../../src/shared/os_linux.c): direct Linux x86-64/AArch64 system
  calls, startup, relative ELF relocation, `AT_RANDOM` canary initialization,
  read-only sealing of ELF RELRO pages, monotonic timing and diagnostics.
  Startup reads `AT_PAGESZ` for ELF permissions only; public VM operations
  retain their fixed 64 KiB granularity.
- [os_macos.c](../../src/shared/os_macos.c),
  [darwin.h](../../src/shared/darwin.h) and
  [arch_macos.S](../../src/shared/arch_macos.S): native ARM64 startup, direct
  Darwin VM/entropy/clock/thread/wait operations, recovery and compiler memory
  primitives. VM reservations first try an exact-size mapping and retain it
  when already 64 KiB aligned; otherwise they release it and use padded
  alignment. Linux's additional 2 MiB alignment rule is unchanged. The clock
  reads `cntvct_el0`, scaled by `cntfrq_el0`.
- [os_windows.c](../../src/shared/os_windows.c) and
  [io_windows.c](../../src/shared/io_windows.c): Windows 11 ARM64 PE startup,
  loader-initialized stack canary, `Nt` virtual memory operations and clocks,
  and completion-port file reads. The
  [emulator build](../../src/projects/emu/README.md#native-windows-arm64)
  imports only `ntdll.dll` and accepts redirected byte-stream stdin without
  adding a worker thread. The file queue supports one pending operation
  and one open handle at a time. Direct console input, general I/O, host
  threading, and Windows x86-64 are not implemented.
- [src/linker](../../src/linker/): a narrow C11 Mach-O ARM64 linker, including
  checked object parsing, symbol resolution, branch/page/GOT relocations,
  writable-data pointer rebases, W^X segments and SHA-256 ad-hoc signing.
  Container/signing details and scalar SHA-256 reuse CC0 newos work.
  It accepts thin native objects, not archives, dylibs or raw LLVM bitcode.
  Optional LLVM full-LTO and counter-profile-guided build stages produce native
  objects for it. Local branch/page/GOT relocations and general subtractor
  relocations are rejected when reachable; the narrow profiling exception is
  described below. TLS and other
  unsupported payload sections are rejected during parsing.
  Clang's external-symbol page/GOT relocations are
  supported. Relocation-driven reachability removes unused code, constants,
  data and BSS before layout. Literal merging and instruction relaxation are
  not implemented; 16 KiB output pages still quantize file sizes.
- The architecture assembly supplies entry, clone trampolines, recovery and
  compiler memory primitives. The macOS ARM64 routines now implement
  size-specialized copies/fills, overlap-safe vector moves, vector/word
  comparisons and checked `dc zva` zeroing. Large non-overlapping copies use
  non-temporal transfers; overlapping forward moves retain ordinary transfers.
  Linux assembly remains the earlier baseline.

The freestanding C is C11 with the explicitly described compiler extensions.
No standard C headers, libc/pthread imports, Linux sysroot or compiler support library are
used by project code. Linux has no dynamic loader; macOS has the loader
boundary described below. LLVM Clang, LLD, the one-time newos bootstrap linker,
LLVM binary-inspection tools, Make and ordinary shell utilities are build/check
tools, not application dependencies.

[bench_hosted.c](../../src/tools/bench_hosted.c) is an opt-in comparison tool,
not part of that runtime: it deliberately uses standard headers, libc and
pthreads. `make hosted-bench` builds it with the platform linker on native
macOS ARM64; `make all` and the freestanding import audits exclude it.
The same target builds a libc version of
[bench_primitives.c](../../src/tools/bench_primitives.c), using the identical
primitive measurement harness as the freestanding version.

### Linker reachability

The entry symbol `__start`, symbols marked `N_NO_DEAD_STRIP` or
`REFERENCED_DYNAMICALLY`, and sections marked `S_ATTR_NO_DEAD_STRIP` are roots.
Code/data relocations retain their target atoms, including function pointers,
GOT references, interior pointers and paired addends. Only reachable
relocations allocate GOT/rebase capacity.

Objects carrying `MH_SUBSECTIONS_VIA_SYMBOLS` are split at section-defined
symbol boundaries. Same-address aliases share an atom; `N_ALT_ENTRY` symbols
remain inside their enclosing atom. Without that object flag, a reachable
input section is conservatively retained whole. The macOS assembly explicitly
declares `.subsections_via_symbols`, allowing unused entry/recovery/primitive
routines to be removed independently.

Duplicate definitions remain errors. Undefined references in discarded atoms
do not require definitions. The linker still validates object ranges and
relocation extents; unsupported reachable relocations fail rather than
producing a partial image. `S_ATTR_LIVE_SUPPORT` is accepted only for the known
LLVM profile-data section; other live-support sections remain unsupported.
There is no dynamic symbol-export mechanism or constructor
discovery; external reachability not represented by supported relocations
requires an explicit keep root.

## Threading implementation

The shared runtime implements the board executor, `par_for`, ordered
`par_stream`, scratch restoration and item cleanup for Linux x86-64/AArch64
and macOS ARM64. Atomics are inline compiler builtins; Linux uses
`clone3`/private futexes, macOS uses the private `bsdthread`/`ulock` interface
and the newos-compatible existing-registration path. Bounded static board and
context storage replace the specification's allocation of executor metadata
from `perm`; the main thread still keeps its original `Ctx`. No worker is
started until all worker IDs have been initialized. Unexpected wait/wake
errors are fatal; only interruption and value-changed wait results are normal.
Stream publication wakes only the estimated additional helpers needed for
queued items, reserving work for the caller. Completion notification uses one
word containing both a sequence and a wait token; clearing that token changes
the kernel's expected value. The caller still helps with unclaimed work.

This is an experimental prototype, execution-validated on Darwin 27.2 ARM64
but only cross-built for Linux. Completion I/O and the lock API in the
specification are not implemented.

## Validation status and gaps

Native macOS ARM64 release/debug checks pass at `WORKERS=1,2,4`, including
helper participation, allocation/recovery, invalid operation diagnostics and
guard faults. Stress passes with 200 000 jobs and stream items at each width.
Linker tests cover relocated code/data, GOT, large BSS, signing,
malformed/unresolved/duplicate/unsupported inputs and byte-identical
second/third self-links. They also verify removal of a 256 KiB dead constant,
2 MiB dead BSS and an unused function with an undefined callee; explicit keep
roots, transitive data-to-code-to-constant retention, alternate entries,
alignment, local absolute pointers and conservative whole-section retention.
A fresh newos seed bootstrap produces the same final linker byte-for-byte.
Clang static analysis also passes for the new linker
and native backend. Release benchmarks have run at widths 1, 2, 4 and 8; see
[native measurements](benchmarks.md#first-native-measurements).

Linux x86-64 and AArch64 release, debug and stress profiles have been
cross-built and passed ELF link audits. These results are not execution
validation. Native Windows ARM64 checks cover the PE audit, canary, memory
recovery, Unicode image paths, and an x86-64 Greenfield shell command.

The Linux and macOS prototypes do not enable CET shadow stacks or AArch64
GCS, and do not advertise compatibility with them. x86-64 recovery explicitly rejects an
already active shadow stack. It does use static PIE, canaries, branch landing
pads, AArch64 return-address signing, non-executable stacks and no
writable/executable mappings. Hardware-control-stack recovery needs an
ABI-specific non-local-transfer sequence; saving a pointer alone is
insufficient. No such transfer is implemented. This remains a production
hardening gap.

Deterministic VM/thread-start failure injection, counter-wrap injection,
board-state dumps on timeout and the remainder of the specifications'
verification matrices are outstanding, as are file mappings, prefaulting and
completion I/O. These omissions do not waive specification requirements.

### Runtime-check coverage

[runtime_check.c](../../src/tools/runtime_check.c) checks compiler memory
primitives at misaligned/guard boundaries, including nonuniform overlapping
moves with tiny gaps and copy/zero cases around the medium-size crossover
thresholds. It also checks VM zeroing/alignment, arena
growth/retention, lazy scratch recovery, pool generations and alignment,
transactional budget failures, every small-heap size code, every heap class
transition and large-registry deletion. Concurrency checks require exactly
one visit per index, validate observed worker IDs against kernel thread IDs,
exercise repeated and nested jobs, early stop, and ordered streams at windows
1 and 8. Stream cases cover normal/empty input, partial source EOF/error,
ordered map errors, item exhaustion, nested mapping followed by exhaustion,
sink stop/error and cleanup/resource-transfer accounting.

These are a subset of the full
[memory verification](../memory.md#verification) and
[threading verification](../threading.md#verification) requirements, not a
claim that every specified test has passed.

### Conformance regression checks

Run `make conformance-check` on a native macOS ARM64 or Linux host with
`LTO=0`. The check uses the normal build tools for Docs, GND and the
x86-64 guest ELF images, plus Node.js, `timeout` and the Docs smoke test's
`/usr/bin/nc`. The [checker](../../src/tools/conformance/conformance.c)
is freestanding C11 and has no libc or application-library dependency.
The three layers can also run separately:

| Target | What it verifies |
| --- | --- |
| `make policy-check` | Scans active Clang preprocessed C and assembly for hosted allocation and threading APIs, TLS, fork, stack allocation, and direct access to thread-start and raw VM interfaces. The matrix includes Linux x86-64/AArch64, native macOS on macOS, guest userland, Multiboot, UEFI, and Docs Wasm. Compiler resource headers are available; host SDK headers are not. |
| `make conformance-binaries` | Runs the existing link audits and checks required/forbidden symbols in the unstripped x86-64 ELF builds of Docs, GND server/importer, and guest Docs/echo. For example, Docs must keep its arena and I/O code without pulling in the executor; GND server must keep `par_for`. |
| `make conformance-runtime` | Runs the native runtime and Docs suites, depth-one I/O cancellation smoke test, and GND fixture. Test-only builds inject VM reservation and commit failures (including both pool-append commits) and a thread-start failure after one helper starts. GND checks actual helper participation and exclusive request slots in a batch, then compares HTTP statuses and bodies at widths 1, 2 and 4. |

Source diagnostics identify the rule, source path, and line. Exceptions are
kept in the C rule table, scoped to a file and, for existing application
departures, named operations. The hosted comparison programs are excluded;
the freestanding branch of `bench_primitives.c` is checked. The source scan
does not resolve arbitrary indirect calls or decode numeric syscalls from
expanded macros or assembly. The batch test checks ownership at GND's
handoff, not allocator ownership in every caller. These checks are a
regression gate, not a substitute for the complete verification matrices
or native execution on every target.

## Build tools and commands

On macOS ARM64, bootstrap once using the existing CC0 newos linker:

```sh
make bootstrap-linker CC=/opt/homebrew/opt/llvm/bin/clang \
  BOOTSTRAP_LINKER="$HOME/newos/build/host-macos-aarch64/linker"
make all audit linker-check CC=/opt/homebrew/opt/llvm/bin/clang
make check CC=/opt/homebrew/opt/llvm/bin/clang
```

The bootstrap uses separate unprotected seed objects because newos does not
handle Clang's canary GOT relocations. The final linker and tools retain
strong stack protection. Subsequent builds need no newos binary: a retained
seed links a candidate, and that candidate links the final linker using the
current implementation. `linker-check` verifies reproducible self-linking.
Native outputs are under `build/macos/aarch64/{linker,release,debug,stress}`.
The Mach-O audit checks signing, PIE, W^X, entry/loader commands and the absence
of explicit dylib imports/binds; it does not establish that dyld cannot
implicitly load libSystem. Debug sections are accepted but not retained in
output.

Build both Linux targets, including their import/relocation/permission audit:

```sh
make cross
```

Or build one with `make OS=linux ARCH=x86_64 all audit` or
`make OS=linux ARCH=aarch64 all audit`. `PROFILE=debug` enables `-O0`, compiler
debug information and poisoning; `PROFILE=stress` enables `-O2`, symbols and
scheduling perturbations. Outputs are separated by architecture and profile
under `build/`. The ELF audit rejects undefined symbols, library dependencies,
an interpreter, non-relative relocations, writable/executable segments and
executable stacks. Relative-only relocations are applied before ordinary C
startup.

### Optional LLVM full LTO

Native macOS ARM64 builds support an opt-in whole-program optimization stage:

```sh
make LTO=1 all audit linker-check check CC=/opt/homebrew/opt/llvm/bin/clang
make LTO=1 PROFILE=debug check CC=/opt/homebrew/opt/llvm/bin/clang
make LTO=1 stress CC=/opt/homebrew/opt/llvm/bin/clang
```

`LTO=0` remains the default. LTO outputs are isolated under
`build/macos/aarch64/lto/{linker,release,debug,stress}`; switching modes does
not reuse the other mode's objects. Benchmark headers identify
`release-lto`, `debug-lto` or `stress-lto`. The hosted comparison targets
remain conventional non-LTO builds.

The [Makefile](../../Makefile) and
[lto.sh](../../src/linker/lto.sh) implement this pipeline separately for each
executable, including the linker itself:

1. Clang compiles each C translation unit with `-flto=full` and the existing
   freestanding target, ABI and hardening flags.
2. `llvm-link` combines that program's bitcode modules.
3. `llvm-nm` discovers every undefined symbol from the native objects that
   accompany the result. After removing one Mach-O underscore, those names
   and the backend-generated canary roots form the preserved API for LLVM's
   `internalize` pass.
4. LLVM `opt` runs the full link-time `lto<O2>` pipeline.
5. Clang emits a native Mach-O object using the matching target/code-generation
   flags, with a second IR optimization pipeline disabled.
6. The bespoke linker combines that object with the ordinary architecture
   assembly object, applies native reachability stripping, relocates and signs.

Debug programs use `lto<O0>` and `-O0` code generation, retaining `optnone`;
the linker itself remains optimized rather than inheriting debug settings.
Intermediate linked/internalized/optimized bitcode, the root list and the
generated native object are retained for
inspection. Bitcode compilation has its own header dependency files.
`make LTO=1 clean` removes the selected profile's generated files, while
retaining the linker/seed as ordinary clean builds already do.

Use matching LLVM tools; LLVM 23.1.5 has been tested. `LLVM_LINK` and
`LLVM_OPT` and `LLVM_NM` can override tool paths. They default to siblings of a
path-qualified `CC`, or to `llvm-link`, `opt` and `llvm-nm` on `PATH`. LLVM is a build-time
dependency only: neither the freestanding linker nor its output links against
libLLVM, libc or compiler support libraries. The macOS implicit-libSystem
loader boundary described below is unchanged.

Unneeded externally linked C definitions can now become internal, enabling
whole-program elimination and optimization. `LTO_NATIVE_OBJECTS` must list
every accompanying native object: its references, plus `__stack_chk_guard`
and `__stack_chk_fail`, must remain resolvable. Native objects are normal
prerequisites, so changes repeat root discovery and optimization. Native atom
reachability still removes remaining unreachable definitions.
`tool_main` is explicitly non-inline so
protected application frames cannot be merged into unprotected startup
before canary initialization. Fixed x18, inline atomics, return signing,
stack protection and the recovery attributes survive code generation.

The first LTO build obtains an ordinary project linker, building it if needed,
and retains it as the LTO seed. That seed links the optimized candidate,
which self-links the final optimized linker. Only the original native
bootstrap needs newos. The native CLI still accepts objects, not raw bitcode;
passing bitcode directly reports the required LTO build stage.

`linker-check` additionally verifies that a cross-translation-unit helper
call exists before LTO and is constant-folded afterwards in optimized builds.
It checks internalization, unreachable-function elimination and C function/data
references reachable only from native assembly, executes the
optimized relocation/SHA fixtures, checks failed-input object preservation,
and compares second/third self-links byte-for-byte. Release/debug checks and
stress at widths 1, 2 and 4 also pass in LTO mode. Linux/Windows LTO and ThinLTO
are not enabled. See [measurements](benchmarks.md#llvm-full-lto-measurements)
for file-size/layout effects, code growth, and both performance improvements
and regressions.

### Optional size policies

`OPTIMIZE=O2` remains the default. Native macOS full-LTO release builds also
accept `OPTIMIZE=Os` and `OPTIMIZE=Oz`:

```sh
make -j4 LTO=1 OPTIMIZE=Os all experiments audit linker-check check \
  CC=/opt/homebrew/opt/llvm/bin/clang
make -j4 LTO=1 OPTIMIZE=Oz all experiments audit linker-check check \
  CC=/opt/homebrew/opt/llvm/bin/clang
```

Outputs are isolated under `build/macos/aarch64/lto/{Os,Oz}/{release,linker}`;
benchmark headers identify `release-lto-Os` or `release-lto-Oz`. The seed
bootstrap uses the ordinary native O2 linker. Debug/stress, non-LTO and
PGO combinations with these size policies are rejected.

LLVM 23 does not accept `lto<Os>` or `lto<Oz>`. These modes use the selected
frontend's `optsize`/`minsize` function attributes, the `lto<O2>` link pipeline
and matching `-Os`/`-Oz` native code generation, not a second IR optimizer.
They are measured size/speed tradeoffs, not uniformly faster alternatives;
see [the staged results](runtime-tuning.md).

### Optional freestanding PGO

Counter-based profile-guided optimization is available for the five native
tools, including the checker, with `LTO=1`, `PROFILE=release` and matching
LLVM 23 tools. `PGO=off` is the default. The linker itself remains ordinary
full LTO: it is not trained or PGO-optimized by these targets.

```sh
timeout 480 make LTO=1 PGO=generate pgo-train \
  CC=/opt/homebrew/opt/llvm/bin/clang
timeout 300 make -j4 LTO=1 PGO=use all audit check \
  CC=/opt/homebrew/opt/llvm/bin/clang
WORKERS=8 timeout 120 build/macos/aarch64/lto/pgo-use/release/bench_parallel
```

Plain `make pgo-train` also selects the generation configuration. Generation
and use outputs are isolated under
`build/macos/aarch64/lto/pgo-{generate,use}/release`. `PGO_DIR` defaults to
`build/macos/aarch64/pgo-profiles`; training requires a new output directory
and refuses to overwrite an existing one. Select another directory when
retraining, passing the same `PGO_DIR` to generation/training and use.
`LLVM_PROFDATA` overrides the merging tool, defaulting to a sibling of
path-qualified `CC`. Clean removes the selected build's profiling objects,
IR and successful-selection markers, but preserves the trained corpus.

The [LTO script](../../src/linker/lto.sh) inserts a profiling step after
internalization and before ordinary full-LTO optimization. Both generation
and use compile the native exporter for root discovery, preserving identical
linkage-dependent profile names. Only generation links that exporter:

1. Generation runs `pgo-instr-gen,instrprof` with
   `-instrprof-atomic-counter-update-all` and `-disable-vp`.
2. Instrumented programs link the uninstrumented, in-tree
   [profile exporter](../../src/shared/profile_macos.c), not compiler-rt.
   On normal return from `tool_main`, startup snapshots the counters and
   writes a raw profile to the exact `RT_PROFILE_FILE` path. Missing/empty
   paths, existing files and export errors are fatal; incomplete writes are
   removed. File names do not implement LLVM's template expansion.
3. The [training script](../../src/tools/pgo_train.sh) merges each executable's
   runs separately with `llvm-profdata`, verifies nonzero IR counts and writes
   `complete` only after all training/export checks pass.
4. Use runs `pgo-instr-use`, again with `-disable-vp`, then full LTO and native
   code generation. LLVM 23's explicitly invoked pass consumes
   `-pgo-test-profile-file`, despite that option's testing-oriented name.
   Diagnostics are fatal except the exact zero-discarded-count warning for
   deliberately uninstrumented `runtime_entry`; all diagnostics are retained.
5. Final tools omit the exporter and instrumentation. Their ordinary
   freestanding import/signing/W^X audits still apply; the macOS implicit
   libSystem loader boundary is unchanged.

The exporter supports LLVM 23's 64-bit little-endian raw format v11, with IR
branch/counter profiles only. It validates the version, record shape and
counter ranges, uses atomic loads for its snapshot, and writes via direct
Darwin calls. Value/indirect-call target profiling, bitmap/MC/DC, uniform
counters and vtable profiling are not supported. Matching `-disable-vp` on
generation and use is required. The snapshot is not a stop-the-world freeze:
idle worker bookkeeping can continue, with atomic access to counters.
Training instrumentation changes timing and scheduling; its timings must
not be used as performance results.

The linker retains complete `__llvm_prf_cnts`, `__llvm_prf_data` and
`__llvm_prf_names` sections and supplies their six `rt_pgo_*` boundary symbols.
It supports 8-byte external `SUBTRACTOR`/`UNSIGNED` relocation pairs only
inside profile data, for relative counter pointers; general subtractors
remain rejected. Optional compact-unwind and call-graph optimization metadata
are ignored, not emitted as runtime support.

Training uses quick workloads at widths 1/4/8, with memory/primitives at
width 1, plus reduced checker runs. Full workloads and width 2 are held out
for evaluation. The corpus retains raw/indexed profiles, source/binary
hashes, tool versions, logs and summary counts. Source manifests conservatively
cover shared/tool C and headers, the Makefile and LTO script. Assembly is
excluded deliberately so primitive tuning does not invalidate C control-flow
profiles. Source changes require retraining; changed compiler/flag overrides
also require a clean rebuild and retraining, since make does not track those
command-line changes.

Use rejects incomplete training directories and source mismatches. Successful
per-object selection records hash the absolute profile directory and indexed
profile contents; switching directories or replacing profiles invalidates
objects even with older file timestamps. These records are written only after
successful optimization, avoiding stale output after a failed profile use
and Darwin make's whole-second timestamp granularity. Unchanged selections
are incremental no-ops.

Generation export, `llvm-profdata` consumption, actual profile metadata in IR,
absence of production profiling symbols, clean rebuilds, profile switching
and repeated mismatch failures were checked. Final PGO release checks and
200000-job/item checks pass at widths 1/2/4, alongside ordinary native/LTO,
LTO debug/perturbation-stress, linker fixtures and reproducible self-links.
See [PGO and medium-primitive measurements](benchmarks.md#pgo-and-medium-size-primitive-measurements)
for both gains and regressions.

### Correctness and stress commands

On macOS ARM64, after the one-time linker bootstrap:

```sh
make all audit linker-check
make check
make PROFILE=debug check
make stress
make smoke
```

On a native Linux runner, from the project root:

```sh
make OS=linux ARCH=x86_64 all audit
make OS=linux ARCH=x86_64 check
make OS=linux ARCH=x86_64 PROFILE=debug check
make OS=linux ARCH=x86_64 stress
make OS=linux ARCH=x86_64 smoke
```

Use `ARCH=aarch64` for a native Linux AArch64 runner. Cross-building either
target on macOS is supported with `make cross`; running ELF checks there exits
with an explicit "execution deferred" diagnostic.
`check` runs at `WORKERS=1,2,4`, checks clamping without starting 256 threads,
and runs invalid-operation/fault cases in separate processes. Fatal tests
must have the expected exit status and diagnostic; merely crashing or
returning a generic failure is not a pass. Fault cases require SIGSEGV on
Linux and SIGBUS on the tested macOS host.
The default deadline is 120 seconds per ordinary process and 10 seconds per
fatal test, controlled by `TEST_TIMEOUT` and `TIMEOUT` for the runner.
`stress` adds per-thread pseudo-random spin delays around the board/stream
protocol steps and requests 200 000 short jobs and stream items. It is not a
performance profile. No test starts more than four threads by default.

## macOS startup investigation and compatibility

A signed standalone ARM64 Mach-O startup probe was rejected before entry on
the release kernel. Apple's
[Mach-O loader](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/kern/mach_loader.c)
disallows static executables for this architecture outside development/debug
kernels. A private thread ABI version gate does not resolve executable
rejection.

The in-tree linker instead emits `LC_LOAD_DYLINKER`, `LC_MAIN` and an in-tree
ad-hoc signature, matching newos. These binaries run on the tested release
kernel without explicit dylib imports or dyld binds. Import-table inspection
alone is insufficient: dyld adds libSystem implicitly when there are no
dependencies. This was confirmed by tracing initialization with the native
debugger. An `LC_UNIXTHREAD` alternative was also rejected by this host's dyld.
This path does not bypass dyld or eliminate mapped libSystem.

On the tested dyld-loaded path, libSystem has already registered its
trampoline and `bsdthread_register` returns `EINVAL`. Following newos, the
backend verifies the main thread's expected TSD/self layout, derives its
signature token, and prepares the private per-thread fields expected by that
existing trampoline. It does not treat arbitrary registration errors as
success. The existing-registration path uses the loader's registered
trampoline and private TSD layout rather than an independently owned
trampoline. Kernel-created workers have their read-only thread register
initialized.

This is an additional private ABI dependency, not a pthread-free process.
The existing-registration bootstrap reads the OS-managed thread register;
it therefore differs from the specification's T3 prohibition on thread-pointer
register access. Application per-thread state still uses an explicit `Ctx *`.
The backend remains experimental; the version gate does not establish
compatibility for executable startup or the other system calls. Validation
has covered Darwin 27.2 only; the current major-version gate is not proof of
compatibility with every release in that major version.

Explicitly importing and using libSystem allocation/thread APIs would also
differ from the specified dependency and ownership contracts. The implicit
loader initialization described here is distinct from those project imports.
