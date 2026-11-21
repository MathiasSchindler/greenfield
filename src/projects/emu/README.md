# Greenfield x86-64 emulator

This is a freestanding C11 interpreter that boots the Greenfield kernel to
its serial shell. It does not use QEMU, libc, or an emulator library. It loads
the unmodified flat Multiboot 1 image directly into 64 MiB of guest RAM,
builds a memory map, and starts one virtual CPU in flat protected mode, as
a Multiboot loader would. The guest builds its temporary page tables,
switches into 64-bit mode, installs permanent page tables, and enters
ring 3 to run the embedded `init` and `shell` images.

From the repository root, with the usual Greenfield build tools:

```sh
make emu           # build and audit the interpreter
make emu-check     # CPU and loader checks, real shell commands, and a standalone guest
make emu-fixture   # build and copy the standalone guest to data/emu/mini-guest.bin
make emu-bench     # host launch-to-prompt and sustained guest execution
```

The integration test uses the kernel ELF only to resolve guest addresses.
It checks the boot arguments at `kernel_main`, COM1 setup at `pages_init`,
the switch to `kernel_root` in CR3 at `kernel_start`, then the task register,
IDT limit, syscall entry, and interrupt controllers at `start_program`.
It separately boots the flat image, executes `echo emulator-ok`, and checks
that `exit` returns to `init` and all allocated pages are reclaimed.
It also sends commands over stdin only after observing each prompt and
requires the guest to take two serial interrupts and exit cleanly.
To reproduce a checkpoint manually, pass the address from `llvm-nm`
with `--until`:

```sh
llvm-nm --defined-only build/kernel/x86_64/kernel.elf | grep ' kernel_start$'
build/macos/aarch64/release/emu build/kernel/x86_64/kernel.bin \
    --until ADDRESS_FROM_NM --max-steps 1000000
```

Use `build/ARCH/release/emu` for a Linux host. Without `--until`, the tool
runs until guest exit, `HLT`, an unsupported instruction or device access,
a machine fault, or the step limit. The limit also charges each iteration
of a `REP` instruction. Faults and unsupported features produce a nonzero
exit status and identify the guest address and opcode.

Preload serial input to run a script. Include the final newline:

```sh
build/macos/aarch64/release/emu build/kernel/x86_64/kernel.bin \
    --serial-input 'echo hello
exit
'
```

Serial bytes go to stdout and emulator stop diagnostics to stderr (except
requested `--until` checkpoints). Use `--stdin` instead of `--serial-input`
to type commands into the shell or supply them through a pipe:

```sh
build/macos/aarch64/release/emu build/kernel/x86_64/kernel.bin --stdin
```

The emulator reads stdin when the guest halts with COM1 receive interrupts
enabled. It leaves the terminal's existing line buffering and echo
unchanged; on a normal terminal, press Return to send a line. If stdin
ends while the guest is waiting, the emulator reports EOF and fails.
Without either option, execution stops at the first `HLT`.

The CPU and bus state are explicit. One thread owns each machine and its
arena-backed RAM; guest memory cannot become a host pointer without a
bounds check. The tests use `par_for` to run independent cases with
per-worker scratch, not to add concurrency within a virtual CPU. See the
[memory](../../../docs/memory.md) and [threading](../../../docs/threading.md)
specifications.

The prototype supports the integer instructions used on the tested paths,
four-level paging without a TLB or accessed/dirty-bit updates, and ring-0/3
transitions via `IRETQ` and `SYSCALL`. It models the required PIC and xAPIC
configuration registers and delivers COM1 IRQ4 to wake a halted kernel.
It does not deliver other interrupts or run a timer.
The virtual TSC counts execution steps instead of tracking host time.
Guest faults stop the interpreter rather than invoking an exception
handler. There is no firmware, SMP, or virtual disk/network device.
This is a development tool, not an isolation boundary for untrusted guests.

## Performance

`make emu-bench` reports median and p95 host launch-to-first-prompt for
Greenfield and total wall time for a six-million-instruction paged integer
and stack loop. The latter includes host startup but amortizes it over
the loop. Set `EMU_BENCH_RUNS` to change the sample count (default 15).
Set `EMU_BASELINE` to an earlier emulator executable to alternate old
and new runs using the same images and require matching guest instruction
counts.

Instruction fetch reuses the page translation only while decoding the
current instruction. It checks a second page when needed and carries no
translation across instructions, so guest page-table updates still take
effect immediately. This is not a guest TLB or a JIT.

## Other guests

The [mini guest](tests/mini-guest.S) is an independently linked bare-metal
test, not a second operating system. It uses a flat Multiboot 1 header,
4 KiB pages, and a small 64-bit program that checks arithmetic flags,
prints `mini-guest: x86-64 ok` over COM1, and exits. It needs no Greenfield
kernel or runtime. `data/emu/` is ignored by Git; keep source or image
provenance and reproducible build instructions here, not downloaded
binaries in the repository.

`make emu-tiny64os-check` uses `bsdtar` to extract the unmodified kernel
from the local Tiny64OS 0.1.0 ISO in `data/emu/` without booting GRUB or
modifying the ISO. Set `EMU_TINY_ISO` to override its path. The emulator
can directly load little-endian static x86-64 ELF executables with a
Multiboot 2 header, identity-linked load segments, and no unsupported
mandatory boot tags. The check verifies Tiny64OS's serial output and
IDT/PIC setup through the entry to `pit_init`. PIT and keyboard emulation
are still missing, so it does not reach the Tiny64OS shell.

| Candidate | Fit |
| --- | --- |
| [Tiny64OS](https://github.com/dmtomczyk/tiny64os) | The first external kernel checked here. The loader runs it directly to PIT setup; VGA text RAM and cursor registers are modeled, but there is no VGA renderer. |
| [kvm-unit-tests](https://github.com/kvm-unit-tests/kvm-unit-tests) | Not an OS, but the best next external CPU tests. It builds individual `x86/*.flat` images for QEMU; port a small test and its startup requirements before trying the whole suite. |
| [ToaruOS](https://github.com/klange/toaruos/tree/master) | A real x86-64 OS with a [Multiboot bootstrap](https://github.com/klange/toaruos/blob/master/kernel/arch/x86_64/bootstrap.S). Its Multiboot 1 header requests graphics, and the full boot needs more than the current CPU and device models. |
| [BareMetal OS](https://github.com/ReturnInfinity/BareMetal-OS) | A small x86-64 assembly OS, but it uses Pure64 rather than the current flat Multiboot launch path. It would need a compatible loader or entry adapter and more device support. |
| [FreeDOS](https://github.com/FDOS/kernel) | Useful for testing 16-bit PC compatibility, not this long-mode implementation. It needs a real-mode BIOS and disk boot path. |
| [Minimal Linux](https://www.kernel.org/doc/html/latest/arch/x86/boot.html) | A useful longer-term target with a serial console and tiny initramfs. Even a small kernel needs the Linux boot protocol and significantly more CPU and platform support. |
