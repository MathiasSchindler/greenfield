# 6. Build, inspect and extend

[Previous](05-ordered-streams.md) | [Tutorial home](README.md)

All commands below run from the project root. Compiler tools are build
dependencies, never a reason to link libc into the application.

## Select an isolated build

```sh
make -f docs/tutorial/Makefile LTO=1 tutorial-check \
  CC=/opt/homebrew/opt/llvm/bin/clang
make -f docs/tutorial/Makefile PROFILE=debug tutorial-check \
  CC=/opt/homebrew/opt/llvm/bin/clang
make -f docs/tutorial/Makefile LTO=1 OPTIMIZE=Os tutorial-check \
  CC=/opt/homebrew/opt/llvm/bin/clang
```

| Selection | Tutorial binary directory on macOS |
| --- | --- |
| Default native O2 | `build/macos/aarch64/release` |
| `LTO=1` | `build/macos/aarch64/lto/release` |
| `PROFILE=debug` | `build/macos/aarch64/debug` |
| `LTO=1 PROFILE=debug` | `build/macos/aarch64/lto/debug` |
| `LTO=1 OPTIMIZE=Os` | `build/macos/aarch64/lto/Os/release` |
| `LTO=1 OPTIMIZE=Oz` | `build/macos/aarch64/lto/Oz/release` |

Debug enables poisoning and O0; stress adds scheduling perturbations.
Neither is a performance measurement configuration.
Size policies require full-LTO release and remain optional. LLVM 23's
frontend size attributes and matching code generation use an O2 LTO link
pipeline, not a nonexistent `lto<Os>` pipeline.

The inherited `tutorial-audit` target checks the actual images. On macOS,
it checks signing, ARM64 PIE, W^X and no explicit imports/binds; remember the
implicit-libSystem caveat. Linux checks include undefined symbols, dynamic
dependencies, interpreter and ELF permissions.

PGO profiles are per executable and control-flow graph. The tutorial wrapper
rejects `PGO=generate/use`: the existing benchmark profiles are not training
data for these examples. An application needs its own training/export/use
integration, representative inputs and held-out evaluation. See
[the existing PGO implementation](../workzone/implementation.md#optional-freestanding-pgo).

## Inspect before changing the design

For optional cooperative observations:

```sh
make -f docs/tutorial/Makefile LTO=1 DIAGNOSTICS=1 tutorial diagnostic-tools \
  CC=/opt/homebrew/opt/llvm/bin/clang
RT_DIAG_FILE=build/macos/aarch64/tutorial-parallel-01.diag \
  RT_DIAG_EVENTS=131072 WORKERS=4 \
  build/macos/aarch64/lto/diagnostics/release/tutorial_parallel
build/macos/aarch64/diagnostic-tools/rtinspect perf \
  build/macos/aarch64/tutorial-parallel-01.diag
```

Choose a **new recording filename** each time. `profile` and `strace` are
other reader modes. These are cooperative runtime scopes/counters and
wrapper call traces, not canonical perf/strace feature parity, CPU sampling
or visibility into every operation performed by the OS loader.
Check completion status and dropped-event counts.

Use uninstrumented release binaries for timings. Measure serial versus
parallel, several widths/grains/windows, representative data and multiple
processes. Report logical code/constants/data sizes as well as file bytes:
Mach-O's 16-KiB layout can hide code savings or turn a tiny pointer table into
a whole extra page. See [diagnostics](../workzone/diagnostics.md) and
[measured tradeoffs](../workzone/runtime-tuning.md).

## Make it your application

Create `src/tools/my_app.c` with a `tool_main` definition, following the hello
example. The root Makefile already has an explicit-target rule for it:

```sh
make LTO=1 build/macos/aarch64/lto/release/my_app \
  CC=/opt/homebrew/opt/llvm/bin/clang
```

Add its name to the root `TOOLS` list only if it should join the default
build. Do not assume the runtime's generic checker or fixed benchmark PGO
training script knows your application's CLI. Add application-specific
checks and, when needed, training workloads.

For multiple translation units, extend that program's object/bitcode inputs
explicitly. The narrow linker does not provide general archive/dylib support.
With LTO, every accompanying native object must be listed for root discovery;
the existing rules already handle the architecture and profiling objects.
Preserve the compiler's canary roots and the startup boundary.

## Linux and remaining limits

On native Linux x86-64, use the same examples and LLD:

```sh
make -f docs/tutorial/Makefile OS=linux ARCH=x86_64 tutorial-check \
  CC=clang LD=ld.lld NM=llvm-nm READELF=llvm-readelf
```

Use `ARCH=aarch64` for native Linux AArch64. LTO in this build system is
currently macOS-only. To cross-build, request `tutorial-audit` instead of
`tutorial-check`; the check refuses to execute a foreign OS/architecture.
Linux examples are cross-build/audit validated in this tutorial's development
environment, not execution-validated there.

File mappings, completion I/O, lock APIs and Windows backends described by
the specifications are not all implemented. Do not invent unavailable
header functions or quietly substitute libc: add an explicit, reviewed
backend or restrict the application's supported platforms.

`make -f docs/tutorial/Makefile tutorial-clean` removes only this selection's
tutorial binaries/intermediates, retaining the shared runtime and linker.
