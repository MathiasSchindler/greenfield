# Writing freestanding C11 programs

This tutorial builds small programs with the project's memory and threading
runtime: no standard C headers, libc, pthreads or external application
libraries. You will write ordinary C functions, choose memory lifetimes,
handle bounded allocation failure and run work on multiple cores.

Start here rather than copying the algorithms from the specifications.
The [memory](../memory.md) and [threading](../threading.md) documents define
the architecture; the headers and working examples show its current API.
This tutorial does not claim that every specified facility is implemented.

Greenfield application servers are written in freestanding C and follow
these memory and threading specifications. This applies to GND and to
future services such as AGRIS. Build scripts, tests, and benchmarks may
use host tooling; the server does not depend on those tools at runtime.

## What "dependency-free" means here

Application code, startup, allocators, threading and compiler memory helpers
are linked from this project. The programs still require an operating system
and compatible hardware. Compilers, Make, shell utilities and auditing tools
are build/test dependencies, not libraries shipped with the application.

There is an important platform distinction:

- **Linux x86-64/AArch64:** the output is a static PIE with no interpreter
  or dynamic library dependencies. Startup and OS services use direct calls.
- **macOS AArch64:** the bespoke linker produces signed PIEs with no explicit
  dylib imports or binds. Nevertheless, dyld implicitly initializes libSystem
  in the process. Do not describe this as a process in which libc is absent.
  The runtime's private Darwin thread interface is experimental and tied to
  tested OS versions, not a supported stable Apple ABI.
- **Windows:** described in the specifications, but not implemented here.

These are C11 programs using documented compiler extensions: inline assembly,
attributes, overflow/atomic builtins and target-specific startup. They are
not strictly portable ISO C11 programs, and must not be compiled as C++.
See [implementation status](../workzone/implementation.md) for limitations,
including hardware shadow stacks and unfinished I/O APIs.

## Before starting

Run all commands from the **project root**, not this directory.

The native walkthrough targets macOS ARM64 with the tested LLVM 23 toolchain.
The examples reuse the project's compiler, hardening, linker and audit rules;
they do not introduce a second set of compiler flags. Full LTO additionally
needs matching `llvm-link`, `opt` and `llvm-nm`.
Checks need a timeout executable; set `TIMEOUT=gtimeout` if appropriate.

An existing checkout may already have the project linker. On a fresh macOS
setup, bootstrap it first using a compatible existing seed linker:

```sh
make bootstrap-linker CC=/opt/homebrew/opt/llvm/bin/clang \
  BOOTSTRAP_LINKER="$HOME/newos/build/host-macos-aarch64/linker"
```

That path is the development setup's external, build-time bootstrap tool,
not an application dependency. It must exist; this tutorial does not provide
a from-zero bootstrap. Subsequent builds use the retained project seed.
See [the bootstrap workflow](../workzone/implementation.md#build-tools-and-commands).

## Build and run

```sh
make -f docs/tutorial/Makefile tutorial-check \
  CC=/opt/homebrew/opt/llvm/bin/clang

WORKERS=4 build/macos/aarch64/release/tutorial_parallel
```

The check builds five examples, audits their imports and memory permissions,
then verifies their outputs at widths 1/4. It also checks stream stop, mapper
error and item-arena exhaustion, including cleanup of discarded items.
`WORKERS` is a requested executor width, not a core-pinning instruction.

## Lessons

1. [Your first program](01-first-program.md): entry, project types and output.
2. [Memory by lifetime](02-memory.md): arenas, scratch, pools and sized heaps.
3. [Recovering a failed request](03-recovery.md): a small, safe recovery boundary.
4. [Parallel loops](04-parallel-loops.md): disjoint ranges and explicit context.
5. [Ordered streams](05-ordered-streams.md): borrowing, backpressure and cleanup.
6. [Build, inspect and extend](06-build-and-tools.md): LTO, sizes, diagnostics
   and your own application.

The complete sources are in [examples](examples/). The local
[Makefile](Makefile) includes the root build rules and adds only example
source mappings and tutorial targets. It does not change the default
application build or the PGO training corpus.

For design rationale and performance guidance, read
[design notes](../workzone/design-notes.md). For observed results rather than
performance promises, see [runtime tuning](../workzone/runtime-tuning.md).
