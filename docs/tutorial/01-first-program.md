# 1. Your first program

[Tutorial home](README.md) | Next: [Memory by lifetime](02-memory.md)

## Include the runtime, not the C standard library

The complete [hello example](examples/hello.c) is:

```c
#include "base.h"

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    (void)argv;
    if (argc != 1) die("usage: tutorial_hello");
    static const char message[] = "hello without libc\n";
    write_all(1, message, sizeof message - 1);
    return 0;
}
```

Build and run it from the project root:

```sh
make -f docs/tutorial/Makefile tutorial \
  CC=/opt/homebrew/opt/llvm/bin/clang
build/macos/aarch64/release/tutorial_hello
```

It prints `hello without libc` and exits with status zero.
File descriptor 1 is standard output; `sizeof message - 1` excludes the
trailing zero byte. `write_all` is the project's OS-backed function, not
libc's `write` or `fwrite`.

## Why there is no `main`

The operating system enters architecture assembly: `__start` in the Mach-O
backend or `_start` in ELF. Runtime startup initializes the canary, constructs
the calling thread's context and invokes `tool_main`. Returning from it exits
the process with that status.

You supply **one** `tool_main`; you do not implement another entry point,
call startup yourself, or initialize a second `Ctx`. Its declaration in
[base.h](../../src/shared/base.h) is explicitly non-inline, keeping protected
application frames separate from unprotected canary initialization.
Keep that declaration and the project's hardening flags.

No CRT startup, `atexit`, stdio flushing or object destructors are supplied.
Explicitly flush output and finish application-owned resources before return.
Executor workers have process lifetime; there is no application thread join API.

## Your basic vocabulary

| Instead of | Use here |
| --- | --- |
| `uint64_t`, `size_t`, `bool` from standard headers | `u64`, `usize`, `bool` from `base.h` |
| `NULL` | `0` for a null pointer |
| `printf` | `Out`, `out_text`, `out_u64`, `out_char`, `out_flush` |
| `malloc` / `free` | Choose an allocator by lifetime in the next lesson |
| `exit` / an unchecked failure return | Return from `tool_main`, or use `die` for a fatal error |
| `strlen` / `strcmp` for simple messages | Known lengths / `text_equal` where appropriate |

`Out out = {0}` initializes a fixed 512-byte output buffer. Append a line,
then call `out_flush(&out, 1)`. It is not a growable string builder and does
not flush itself. `parse_size` parses an unsigned decimal `usize`, rejecting
malformed or overflowing values using the diagnostic you provide.

The runtime also supplies `memcpy`, `memmove`, `memset` and `memcmp` through
its own declarations and assembly, without including `<string.h>`.
Use `memmove` when ranges may overlap. Other libc/libm facilities are not
implicitly available just because the compiler understands their names.

## Language mode is not the whole build

`-std=c11` selects the language. It does not remove startup or library
dependencies. The project additionally compiles freestanding, disables
builtin assumptions, supplies compiler helpers and links explicit objects
without default libraries.

Do not replace this with an ordinary `clang hello.c -o hello` command:
that chooses hosted startup and defaults. Conversely, do not disable
canaries or branch protection to make unresolved symbols disappear.
Use the existing build and audit rules, which check the resulting binary,
not merely its source includes.
