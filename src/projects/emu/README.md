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
make emu-differential-check  # run the same CPU probe in the emulator and QEMU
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
four-level paging without hardware TLB staleness or accessed/dirty-bit updates, and ring-0/3
transitions via `IRETQ` and `SYSCALL`. The master PIC delivers timer IRQ0,
keyboard IRQ1, and COM1 IRQ4 through ring-zero interrupt gates. The PIC
models masking, priority, and non-specific EOI. PIT channel 0 supports
low/high byte programming in modes 0, 2, and 3. Each emulation step
advances the virtual TSC and PIT by one unit; this is a deterministic test
clock, not a model of wall time or a calibrated oscillator.
Guest faults stop the interpreter rather than invoking an exception
handler. There is no firmware, SMP, or virtual disk/network device.
This is a development tool, not an isolation boundary for untrusted guests.

### PIT and keyboard scripts

`--pit-wakes N` allows a halted CPU to advance its clock to the next
timer deadline until at least `N` timer IRQs have been delivered. Timers
also fire when due during guest execution. Without the option, idle
time is not advanced to deliver additional timer ticks.

`--ps2-input TEXT` sends US-layout set-1 make and break codes through
port `0x60` and IRQ1, one byte per idle wake. `--vga-text` dumps the final
80x25 text buffer. These are scripted facilities, not a live keyboard or
a VGA renderer. Live `--stdin` continues to go to COM1.

## Performance

`make emu-bench` reports median and p95 host launch-to-first-prompt for
Greenfield, a six-million-instruction paged integer and stack loop, and
an eight-million-instruction read/write loop cycling over four pages.
The loop timings include host startup but amortize it over guest execution.
Set `EMU_BENCH_RUNS` to change the sample count (default 15).
Set `EMU_BASELINE` to an earlier emulator executable to alternate old
and new runs using the same images and require matching guest instruction
counts.

The interpreter remembers one 4 KiB code translation and one data
translation per CPU. Guest writes to the physical ranges containing their
paging entries invalidate the affected translations, even through a
virtual alias. Control-register, EFER, and privilege changes also clear
them, as do new execution slices. A read-only data entry cannot authorize
a write, and an access spanning two pages still checks both. This cache
preserves immediate visibility of guest page-table updates; it does not
model a hardware TLB or cache decoded instructions.

On macOS ARM64, `make DIAGNOSTICS=1 emu` emits page-walk and cache-hit
counts on stderr. Run the benchmark images with that executable to
inspect the translation workload; use a normal release build for timing.
Unaligned 1-, 2-, 4-, and 8-byte little-endian RAM accesses use fixed-width
host loads/stores when possible; odd-width fragments still use the
bytewise path.

## CPU comparison with QEMU

`make emu-differential-check` runs the same [guest probe](tests/differential.inc)
under both engines and compares its serial results. It covers signed
overflow and carry, split accesses to two non-contiguous physical pages,
a real PIT IRQ's saved IP/CS/flags/SP/SS and `IRETQ` return, followed by
ring-3 entry and `SYSCALL` back to ring 0. Debug resume (RF) is excluded
from the flag comparison; QEMU TCG can set it on the halt/interrupt path.
`make emu-check` runs the probe against expected values without QEMU.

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
mandatory boot tags. The check verifies Tiny64OS's serial output and IDT/PIC setup, then timer
wakeups and `help`/`ticks` entered via PS/2. It checks the responses in
the guest's VGA text memory.

| Candidate | Fit |
| --- | --- |
| [Tiny64OS](https://github.com/dmtomczyk/tiny64os) | The first external kernel checked here. It boots directly to its VGA shell and accepts PS/2 scripts. |
| [kvm-unit-tests](https://github.com/kvm-unit-tests/kvm-unit-tests) | Not an OS, but the best next external CPU tests. It builds individual `x86/*.flat` images for QEMU; port a small test and its startup requirements before trying the whole suite. |
| [ToaruOS](https://github.com/klange/toaruos/tree/master) | A real x86-64 OS with a [Multiboot bootstrap](https://github.com/klange/toaruos/blob/master/kernel/arch/x86_64/bootstrap.S). Its Multiboot 1 header requests graphics, and the full boot needs more than the current CPU and device models. |
| [BareMetal OS](https://github.com/ReturnInfinity/BareMetal-OS) | A small x86-64 assembly OS, but it uses Pure64 rather than the current flat Multiboot launch path. It would need a compatible loader or entry adapter and more device support. |
| [FreeDOS](https://github.com/FDOS/kernel) | Useful for testing 16-bit PC compatibility, not this long-mode implementation. It needs a real-mode BIOS and disk boot path. |
| [Minimal Linux](https://www.kernel.org/doc/html/latest/arch/x86/boot.html) | A useful longer-term target with a serial console and tiny initramfs. Even a small kernel needs the Linux boot protocol and significantly more CPU and platform support. |
