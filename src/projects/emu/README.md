# Greenfield x86-64 emulator

This is a freestanding C11 interpreter that boots the Greenfield kernel to
its serial shell. It does not use QEMU, libc, or an emulator library. It loads
the unmodified flat Multiboot 1 image directly into 64 MiB of guest RAM,
builds a memory map, and starts the bootstrap CPU in flat protected mode,
as a Multiboot loader would. The guest builds its temporary page tables,
switches into 64-bit mode, installs permanent page tables, and enters
ring 3 to run the embedded `init` and `shell` images.

### Browser wasm64 build

The browser build targets **Memory64** only. Use Clang with a wasm64
backend and `wasm-ld` (set `WASM_CC` if your default Clang lacks it), plus
Node.js 24 or newer for the build and smoke test:

```sh
node src/projects/emu/build-wasm.mjs
node src/projects/emu/tests/check-wasm.mjs
```

The smoke test expects the normal `build/kernel/x86_64/kernel.bin`
(`make kernel KERNEL_BOOT=multiboot`). It boots the unchanged image, sends
`echo wasm-ok` after the prompt, then sends `exit` and checks clean shutdown.
The module imports JavaScript output and Web Crypto entropy callbacks, but
no libc or WASI. Web Crypto supplies the guest's emulated CPU entropy source.

To try it in a browser, serve the repository root over local HTTP (for
example, `python -m http.server 8000 --bind 127.0.0.1`) and open
`http://127.0.0.1:8000/src/projects/emu/wasm/` in a Memory64 browser.
Choose **Boot** to load the default `build/kernel/x86_64/kernel.bin`, or
select a custom Multiboot image first. Type at the serial prompt inside
the terminal and press **Enter**. Click the terminal to return focus to
the prompt. The guest runs in a Web Worker; custom images stay local.
Keep the HTTP server running while using the page: the worker and WASM
module are loaded when you choose **Boot**, not when the page first opens.

This initial port supports one vCPU, 64 MiB of guest RAM and a flat
Multiboot 1 image up to 8 MiB. SSE floating-point arithmetic stops with
an explicit diagnostic rather than approximating the guest's rounding
or exception flags. UEFI and general guest networking are not exposed by
the browser build.

The page's **WebUSB NIC check** is a host-side prerequisite test, not
passthrough. It requests a Realtek `0bda:8152` or `0bda:8153`, verifies the
vendor interface and bulk endpoints, reads the silicon XID, and closes
the handle. It does not reset the adapter or send Ethernet frames. On
Windows, the adapter normally needs to be bound to WinUSB rather than the
Realtek network driver; changing that binding takes it away from Windows
networking. Use only a spare adapter on an isolated cable. A successful
check does not verify bulk transfers, guest enumeration, or guest-driver
operation.

#### Experimental guest RTL8152 cable test

Build the separate Multiboot test image and the browser emulator:

```sh
make kernel KERNEL_BOOT=multiboot KERNEL_EMU_RTL8152=1
node src/projects/emu/build-wasm.mjs
node src/projects/emu/tests/check-wasm-usb.mjs
```

In standalone Chrome or Edge, open **WebUSB NIC check** and choose
**Boot with RTL8152**. This loads `build/kernel/x86_64/emu-rtl8152/kernel.bin`
instead of the normal image. Use only a spare `0bda:8152` adapter bound to
WinUSB on Windows. Set the other end of the isolated cable (for example
the host-owned RTL8153) to `192.0.2.2/24`, without a gateway or DNS. No raw
socket program is needed: the host answers an ordinary ARP request.

Greenfield discovers a polled virtual xHCI controller on PCI, enumerates
the RTL8152, runs its Realtek initialization, and uses the physical NIC
to send an ARP request from `192.0.2.1`. Success prints
`matched ARP reply from 192.0.2.2` on COM1. The test stops the NIC and
disables the slot before the shell starts; the browser then closes its
USB handle. If the test fails, inspect the USB status and COM1 output.

The browser forwards the supported USB transfers, not Ethernet frames.
The controller models one USB 2 root port and one device slot, without
MSI, hubs, hotplug, a physical USB reset, or generic USB passthrough. The
included check exercises the actual kernel and optional controller against
a simulated WebUSB adapter; it is not evidence of physical cable traffic.

#### Experimental RTL8153 networking

```sh
make kernel KERNEL_BOOT=multiboot KERNEL_EMU_RTL8153_NET=1
node src/projects/emu/build-wasm.mjs
node src/projects/emu/tests/check-wasm-usb-net.mjs
```

In standalone Chrome or Edge, choose **WebUSB NIC check → Boot with RTL8153
networking** and select `0bda:8153` (WinUSB on Windows). This profile attaches
the adapter to Greenfield's network stack instead of running the cable test.
At the shell, run `dhcp`, then `netinfo` and `ping` followed by the gateway
address reported by DHCP. The browser keeps the USB handle open until the
guest exits or the page is closed. Windows does not use this adapter while
it is bound to WinUSB. Use only a network you are authorized to connect to.

To test incoming connections, run `httpcheck` after DHCP. On another
device on the same LAN, open `http://GUEST_IP:8080/` (use the **guest's**
DHCP address, not `127.0.0.1` or the Windows host address), or run:

```sh
curl --max-time 10 http://GUEST_IP:8080/
```

The guest replies with `greenfield guest` and exits after the client
acknowledges the response and the server's TCP FIN. It does not wait
for the client's own FIN or for unrelated connections to close.
No browser proxy or host port forwarding is needed. Client isolation or
network filtering can still prevent access; use plain HTTP, not HTTPS.

The test script runs the real guest's DHCP and ICMP commands against a
simulated USB 3 adapter and peer, then connects from the peer to the
guest HTTP server. Physical link and traffic on a real switch are
separate checks. There is no hotplug or automatic recovery after a failed
USB transfer.

The RTL8153 profile keeps two bulk IN reads in flight where possible.
Receive completions raise a virtual interrupt, so the guest does not need
a 1 ms polling wakeup. TCP and carrier timers still use the guest PIT.
The driver packs up to eight TX frames from a network batch into one
bulk OUT transfer and flushes at submission; a lone frame is not held
for coalescing. TX still waits for the aggregate to complete.

`netinfo` reports negotiated Ethernet speed, link changes, RX/TX frame
counts, USB transfer counts and interrupts. The driver rechecks carrier
while networking is active and when opening the NIC or running `netinfo`.
It advertises 1000BASE-T full duplex as well as 10/100 fallbacks. If the
Ethernet link stays at 100 Mb/s, use the local and peer gigabit advertisements
in `netinfo` to narrow down negotiation. If both advertise gigabit, check
the switch's port settings and try a known-good four-pair cable and port.
The WebUSB attachment message reports USB speed separately.
After a cable pull and reconnect, rerun `dhcp`: the previous lease is no
longer valid. After a fatal USB transfer failure, reboot the browser guest.
For physical before/after measurements, compare idle browser CPU with
a server waiting for traffic, peer-measured RTT and TCP throughput, and
the change in USB transfers per transmitted frame. `httpcheck` tests
connectivity, not throughput.

### Native Windows ARM64

On Windows 11 ARM64, run from PowerShell with Clang and LLVM tools on
`PATH` (`clang`, `ld.lld`, `llvm-dlltool`, and `llvm-readobj`). The optional
checks and benchmarks also use Node.js:

```powershell
.\src\projects\emu\build-windows.ps1 -Check
```

The result is `build\windows\aarch64\release\emu.exe`. The PE audit checks
that it imports only `ntdll.dll`; there is no C runtime, Windows SDK
library, third-party library, or WSL dependency. `-Check` runs an
x86-64 Multiboot fixture from a Unicode path, tests the serial checkpoint,
and exercises the runtime's loader canary, virtual memory, and arena
recovery. To boot a Greenfield Multiboot kernel image and run a command:

```powershell
.\build\windows\aarch64\release\emu.exe .\build\kernel\x86_64\kernel.bin --serial-input "echo hello`nexit`n"
```

Pass `-KernelImage .\build\kernel\x86_64\kernel.bin` to the build script
to verify that boot and shell-command path automatically. Build the image
with the kernel's `KERNEL_BOOT=multiboot` profile; do not use a UEFI image.
Redirect stdout and stderr if the terminal does not provide file handles
usable by the native NT output path. `--stdin` accepts a redirected
byte-stream pipe, not a direct Windows console or a file handle. With
`-Check -KernelImage`, the prompt-driven test sends two commands, checks
clean shutdown and EOF, and repeats with two guest CPUs. For direct use
from a terminal, use `--serial-input`. `--net-local`/`--net-peer` and
`--host-workers` remain unavailable on Windows. Emulated `RDRAND` and
`RDSEED` use the OS `ProcessPrng` provider loaded from `System32`, without
adding a static DLL import. Use QEMU, not this interpreter, for physical
USB passthrough.

### Linux and macOS builds

From the repository root, with the usual Greenfield build tools:

```sh
make emu           # build and audit the interpreter
make emu-check     # CPU and loader checks, real shell commands, and a standalone guest
make emu-smp-check # Greenfield boots with 2, 3, 4, and 16 vCPUs
make emu-alpine-smp-check # stock Alpine brings 4 vCPUs online and shuts down
make emu-smp-bench # fixed Linux userspace work on 1, 2 and 4 guest CPUs
make emu-fixture   # build and copy the standalone guest to data/emu/mini-guest.bin
make emu-bench     # host launch-to-prompt and sustained guest execution
make emu-differential-check  # run the same CPU probe in the emulator and QEMU
make emu-crypto-check        # compare cryptographic instruction results with QEMU TCG
make emu-alpine-check        # real Linux decompression and early kernel boot
make emu-alpine-userspace-check       # diskless PID 1 answers a serial command
make emu-alpine-qemu-userspace-check  # verify the same diskless fixture under QEMU
make emu-alpine-apic-check   # Linux I/O APIC serial round trip and TSC-deadline interrupts
make emu-alpine-login-check  # check stock /init, ISO reads, and the stock login prompt
make emu-alpine-platform-check  # delayed serial login, RTC, huge pages and ACPI shutdown
make emu-net-check           # real Greenfield PCI virtio-net ARP and HTTP exchange
make emu-churn-check         # shared isolated TCP churn and recovery fixture over UDP
make emu-alpine-bench        # Alpine banner latency and phases through ttyS0 setup
```

The integration test uses the kernel ELF only to resolve guest addresses.
It checks the boot arguments at `kernel_main`, COM1 setup at `pages_init`,
the switch to `kernel_root` in CR3 at `kernel_start`, then the task register,
IDT limit, syscall entry, and interrupt controllers at `start_program`.
It separately boots the flat image, executes `echo emulator-ok` and `probe`,
and checks that `exit` returns to `init` and all allocated pages are reclaimed.
The ring-3 probe checks a zeroed stack with `REPE SCASQ` and reserves,
commits, decommits, and releases guest virtual memory.
It also sends commands over stdin only after observing each prompt and
requires the guest to take two serial interrupts and exit cleanly.
To reproduce a checkpoint manually, pass the address from `llvm-nm`
with `--until`:

```sh
llvm-nm --defined-only build/kernel/x86_64/kernel.elf | grep ' kernel_start$'
build/macos/aarch64/release/emu build/kernel/x86_64/kernel.bin \
    --until ADDRESS_FROM_NM --max-steps 1000000
```

Use `build/ARCH/release/emu` for a Linux host. Without a checkpoint, the tool
runs until guest exit, all CPUs halt without a wakeup, an unsupported instruction or device access,
a machine fault, or the step limit. The limit also charges each iteration
of a `REP` instruction. Faults and unsupported features produce a nonzero
exit status and identify the guest address and opcode.
Use `--until-serial TEXT` to stop successfully after an exact substring
appears on the guest serial console, instead of breaking at an address.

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
enabled. On Linux guests it checks for ready stdin before blocking, so
idle PIT and APIC deadlines can still wake the guest when no input is
available. It leaves the terminal's existing line buffering and echo
unchanged; on a normal terminal, press Return to send a line. If stdin
ends while the guest is waiting, the emulator reports EOF and fails.
Without either option, Multiboot guests stop at `HLT` unless a device
wakeup was requested. Linux boots advance idle time to an unmasked PIT
deadline; if no timer can wake the guest, `--stdin` may wait for COM1 input.

The CPU and bus state are explicit. One thread owns each machine and its
arena-backed RAM; guest memory cannot become a host pointer without a
bounds check. The tests use `par_for` to run independent cases with
per-worker scratch. See the
[memory](../../../docs/memory.md) and [threading](../../../docs/threading.md)
specifications.

The prototype supports four-level paging and updates accessed bits on
page walks and dirty bits on writes. It advertises 2 MiB pages and does
not model hardware TLB staleness. `INVLPG` clears the translation cache.
It supports common integer operations, including `ADC`/`SBB`, `MOVSXD`,
`CWD`/`CDQ`/`CQO`, signed `IDIV`, rotates, and `BSF`/`BSR`. It supports
`XCHG`, `XADD`, `CMPXCHG`, `CMPXCHG8B`, `CMPXCHG16B`, and `LOCK` on their
valid memory forms. It also implements `POPCNT` and long-mode `LAHF`/`SAHF`.
The atomics run indivisibly because virtual CPUs execute serially on their
one host thread. `SCAS` and `CMPS` support both `REPE` and `REPNE`; faults
preserve completed index/count updates and restore the comparison flags
from before the repeated instruction.

Long-mode ring transitions use `IRETQ`, `SYSCALL`, and `SYSRETQ`. FS/GS
overrides use their respective base MSRs; FSGSBASE instructions are
available when enabled by CR4. The master PIC delivers timer IRQ0,
keyboard IRQ1, and COM1 IRQ4 through the guest IDT. Long-mode delivery
supports ring-3 entry on the TSS's ring-0 stack and IST stacks. Selected
architectural faults (`#DE`, `#UD`, `#GP`, and `#PF`) enter the guest's
handler, with error codes and CR2 where applicable. Guest debugging
supports TF single-stepping and DR0–DR3 execution, write, and read/write
breakpoints via `#DB` and DR6/DR7. Faulting instruction breakpoints can be
resumed with RF. I/O breakpoints and a host debugger transport are not
implemented. `RDTSC`/`RDTSCP` use virtual ticks; `RDTSCP` returns the
guest-programmed `IA32_TSC_AUX`, and CR4.TSD gates user-mode reads.
If delivery fails
or a feature is not implemented, the emulator reports the stop rather
than pretending to execute it.

The cascaded PICs model masking, priority, IRR/ISR readback, and specific,
non-specific, and automatic EOI. PIT channel 0 supports low/high byte programming in
modes 0, 2, 3, and 4. Each emulation step advances the virtual TSC by
one tick. For Multiboot the PIT advances at the same rate; for Linux one
PIT cycle takes 128 CPU ticks, leaving time for the guest to do work
between timer interrupts. This is a deterministic clock, not wall time.
PIT channel 2 supports mode-0 polling and the port `0x61` gate for Linux
calibration. PCI configuration mechanism 1 exposes a host bridge and
legacy virtio-net PCI function when the loopback backend is enabled.
The CMOS RTC clock starts at 2000-01-01 and advances with virtual ticks.
`--rtc-host` seeds the initial UTC epoch from the host once, while keeping
subsequent elapsed time tied to virtual ticks.
Calendar reads, BCD/binary mode, and CMOS storage are supported; clock
adjustment and RTC interrupts are not. VGA models text-console register
and palette access, not graphical rendering. The I/O APIC routes fixed
edge- and level-triggered IRQs to a physical local APIC ID, with level
redelivery on EOI if the device still asserts its line. The local APIC
models priority, pending/in-service vectors, and one-shot, periodic, and
TSC-deadline timers. x2APIC and logical destination mode are not implemented.
The CPU implements x87 initialization, stack operations, selected binary80
loads, stores and arithmetic, `FXSAVE`/`FXRSTOR`, MXCSR, and a subset of
SSE/SSE2 moves, packed integer operations, and scalar and packed
binary32/binary64 operations. SIMD arithmetic honors MXCSR rounding,
exception masks, denormals-are-zero and flush-to-zero; unmasked SIMD
exceptions reach `#XM` (or `#UD` with CR4.OSXMMEXCPT clear).
The decoder also supports SSE3 arithmetic and duplicate moves, XMM SSSE3
shuffle and horizontal operations, and SSE4.1/4.2 operations including
rounding, blending, dot products, packed string comparisons and CRC32C.
CPUID exposes SSE3 through SSE4.2, legacy XMM AES-NI and PCLMULQDQ,
the SHA-1/SHA-256 instruction extension, and the scalar BMI2 and ADX
extensions. Scalar BMI2 uses VEX encodings but does not require AVX
state. The CLI exposes RDRAND and RDSEED backed by the host OS random
source; the random bytes are not deterministic and there is no
deterministic fallback. Legacy MMX forms, XSAVE/AVX/AVX2 and full x87
exception semantics are not implemented.
Nested fault escalation, compatibility-mode `SYSRET` and firmware are not
implemented.
This is a development tool, not an isolation boundary for untrusted guests.

### Guest SMP

Pass `--cpus COUNT` to select 1 to 16 logical CPUs (default 1).
`--threads-per-core 2` presents two SMT siblings per core in CPUID and
requires an even CPU count; the default is one thread per core.
The Greenfield Multiboot kernel discovers the count through
fw_cfg, starts the secondary CPUs with xAPIC INIT/SIPI, and runs its
16-bit to 32-bit to 64-bit trampoline. Multiboot SMP gets a default
100-million-step machine budget; set `--max-steps` for longer workloads.
Linux SMP requires `--apic` to publish the processor IDs in the MADT and
gets a 12-billion-step default budget. For example:

```sh
build/macos/aarch64/release/emu build/kernel/x86_64/kernel.bin --cpus 16 --threads-per-core 2 --stdin
make emu-alpine-smp-check
```

`make emu-smp-check` verifies Greenfield's SMP self-check, topology reporting,
ring-3 `probe` jobs on all 15 secondary CPUs in the SMT configuration,
clean exit, and shell progress while a background CPU job runs.
The CPU unit tests separately verify a fixed IPI waking a halted peer
and page-table changes becoming visible after a peer store or DMA write.
`make emu-alpine-smp-check` verifies all four CPUs in the kernel log and
the guest's online CPU list, plus the interactive platform and S5 tests.

The vCPUs share RAM, devices and a deterministic clock. One host thread
rotates through runnable CPUs in slices of up to 256 guest steps and
checks device and APIC deadlines at boundaries. Each CPU has its own
registers, LAPIC and translation caches. Peer writes invalidate watched
page-table entries; REP strings use the scalar path in SMP mode. This
models stronger memory ordering than hardware and does not provide
general real-mode execution.

The virtual TSC is shared by every vCPU. Linux's generic CPU path does
not use the topology leaf for the custom `GreenfieldVM` vendor, so it can
classify the vCPUs as separate packages and distrust the TSC. The Linux
SMP checks and benchmark explicitly pass `tsc=reliable`; the emulator
does not rewrite the command line or claim to be a hardware vendor.

`make emu-smp-bench` boots the same Alpine kernel and runs a fixed-size
userspace workload with one worker pinned to each online guest CPU. It
checks the affinity and results for both register arithmetic and writes
to private tables. Boot and work timings are reported separately, with
three rotated samples by default (`EMU_SMP_RUNS` overrides the count).

#### Experimental host workers

On macOS ARM64, `--cpus 2 --host-workers` uses the existing `par_for`
executor to run independent, register-only ring-3 instruction sequences
concurrently. `WORKERS=2` limits the executor to two host threads,
including the machine owner. The owner still executes memory operations,
DMA, MMIO, syscalls, and privileged code serially. Workers fetch
instructions only from already-validated RAM pages. Both chunks finish
before the owner services devices or timers and accounts for their steps
in the shared virtual clock. This mode is off by default and is not a
general concurrent implementation of x86 shared memory.

Use `make emu-smp-bench EMU_SMP_HOST_WORKERS=1` to include the worker
configuration in the benchmark. The harness requires both verified
worker results and a nonzero count of host-worker steps.

In a three-round macOS ARM64 comparison, the fixed work took 1.27 s,
1.33 s, and 1.47 s with one, two, and four guest CPUs on one host thread.
With two guest CPUs, a separate three-pair run of the same release binary
measured 1.338 s without host workers and 0.961 s with them (28% less
time). Median host launch-to-result changed from 19.83 s to 19.32 s.
This is a synthetic workload, not a general speedup for boot or
memory-heavy applications.

### PIT and keyboard scripts

`--pit-wakes N` allows a halted CPU to advance its clock to the next
timer deadline until at least `N` timer IRQs have been delivered. Timers
also fire when due during guest execution. Without the option, idle
time for Multiboot guests is not advanced to deliver additional timer ticks.

`--ps2-input TEXT` sends US-layout set-1 make and break codes through
port `0x60` and IRQ1, one byte per idle wake. `--vga-text` dumps the final
80x25 text buffer. These are scripted facilities, not a live keyboard or
a VGA renderer. Live `--stdin` continues to go to COM1.

## Performance

`make emu-bench` reports median and p95 host launch-to-first-prompt for
Greenfield, a six-million-instruction paged integer and stack loop, and
an eight-million-instruction read/write loop cycling over four pages. It
also measures throughput for 256 MiB of combined `REP STOSQ` fills and
`REP MOVSQ` copies. These timings include host startup; the fastest REP
runs can be close to that overhead.
Set `EMU_BENCH_RUNS` to change the sample count (default 15).
Set `EMU_BASELINE` to an earlier emulator executable to alternate old
and new runs using the same images and require matching guest instruction
counts.

On Windows ARM64, run the same four workloads with:

```powershell
.\src\projects\emu\build-windows.ps1 -KernelImage .\build\kernel\x86_64\kernel.bin -BenchmarkRuns 15
```

An initial run on Windows 11 ARM64, using the native release build and 15
samples per workload, measured:

| Workload | Median | p95 |
| --- | ---: | ---: |
| Greenfield launch to prompt | 12.60 ms | 15.77 ms |
| Integer and stack loop | 124.27 ms | 133.67 ms |
| Four-page read/write loop | 167.93 ms | 195.12 ms |
| `REP` fill and copy, 256 MiB | 18.85 ms | 21.51 ms |

These are a baseline for that machine, not a Windows-vs-macOS comparison.

`make emu-alpine-bench` measures launch to the first `Linux version` text
from the same bzImage, including in-guest decompression. It separately
reports image loading/setup, guest execution through decompressed-kernel
entry, and kernel initialization from that entry to normal `ttyS0` setup.
The harness derives the entry from the embedded gzip-compressed ELF; it
does not substitute it for the original bzImage. Set `EMU_ALPINE_RUNS`
(default 3), `EMU_ALPINE_RAM`, or `EMU_BASELINE`. Alpine counts must be
deterministic within each binary but may differ across revisions if guest
timing or device behavior changed.

One paired macOS ARM64 run measured median Alpine banner latency at
13.19 s before this work and 10.51 s with the cached byte decoder. The
new phase medians were 3.64 ms loading/setup, 10.16 s to the decompressed
entry, and 2.76 s from there to normal `ttyS0` setup. Greenfield reached its
prompt in 4.70 ms versus 5.51 ms; the two sustained loops improved from
54.21 to 73.08 and 48.04 to 61.71 million guest instructions per second.
These are host measurements, not VM clock timings.

A later paired macOS ARM64 run with decoded instructions, REP batching,
and retained translations measured the following medians:

| Workload | Before | After |
| --- | ---: | ---: |
| Greenfield launch to prompt (15 runs) | 4.98 ms | 4.18 ms |
| Integer and stack loop (15 runs) | 70.07 M instructions/s | 83.05 M instructions/s |
| Four-page read/write loop (15 runs) | 59.80 M instructions/s | 73.41 M instructions/s |
| REP fill and copy, 256 MiB (15 runs) | 440.89 ms | 9.23 ms |
| Alpine launch to first banner (3 runs) | 10.36 s | 9.04 s |

The REP result is a hot RAM microbenchmark, not a typical guest workload.
It took exactly 33,783,988 virtual ticks before and after the changes.
The paired Alpine banner runs also retired the same number of guest
instructions. The new phase medians were 3.51 ms for loading/setup,
8.74 s to decompressed entry, and 2.65 s from entry to normal `ttyS0` setup.
In single stock-ISO login runs, host time went from 108.39 s to 104.85 s,
with identical guest retirement and disk-read counts.

Adding guest debug traps and APIC timers initially slowed the sustained
loops even when neither was active. Moving debug work off the fast path
and caching the next timer deadline restored pre-feature throughput. In
25 interleaved macOS ARM64 runs, the stack loop went from 80.02 to 70.26 ms
and the four-page loop from 120.79 to 108.86 ms, with matching guest
instruction counts. In a separate paired run against the pre-feature
build, the medians were within 1.2% on both loops. Alpine's first banner
went from 9.69 to 9.11 s in three paired boots.

The interpreter remembers one 4 KiB code translation and four direct-mapped
data translations per CPU. A code hit on a fully backed RAM page seeds
the decoder directly. Cached opcode, prefix and addressing bytes can be
read without the generic multi-byte decoder. Guest writes to the physical
ranges containing paging entries invalidate the affected translations,
even through a virtual alias. An aggregate range skips these checks on
unrelated stores.
Control-register, EFER, and privilege changes clear the translations.
Ordinary execution slices and ring-0-to-ring-0 events retain them. A
read-only data entry cannot authorize a write, and an access spanning
two pages still checks both. Host-side RAM changes after guest execution
starts must use `x86_dma_write`, including changes to page tables.

In 64-bit mode, a 256-entry cache reuses decoded opcode/prefix and ModRM/SIB
addressing information. A hit requires an exact match against eight bytes
in the current executable RAM page; writes through aliases or DMA cannot
leave stale decoded instructions. Effective addresses and remaining
immediate operands are still evaluated during execution.

Forward `REP MOVS` and `REP STOS` batch eligible runs within RAM pages
without changing virtual ticks or retirement counts. The fast path stops
at the step budget and next device deadline. Overlapping copies, MMIO,
watched page-table writes, and writes into the running instruction fall back to
scalar execution, preserving partial progress at faults and interrupts.
PIT and local APIC programming update one cached earliest deadline used
by instruction execution and REP batching. The individual deadlines
remain separate so a halted CPU can skip timers that cannot wake it.

On macOS ARM64, `make DIAGNOSTICS=1 emu` emits page-walk, warm-slice,
decode-cache, and REP step counts on stderr. Run the benchmark images
with that executable to inspect the workload; use a normal release build
for timing. In one instrumented stock Alpine run through the `/init`
announcement, the decode cache hit on 72% of its lookups and about
7.1 million of 15.5 million `REP MOVS`/`STOS` steps batched. Retaining
translations saved about 11,600 of 161.8 million page walks on this path;
it was not the main source of speedup.
Unaligned 1-, 2-, 4-, and 8-byte little-endian RAM accesses use fixed-width
host loads/stores when possible; odd-width fragments still use the
bytewise path.

## CPU comparison with QEMU

`make emu-differential-check` runs the same [guest probe](tests/differential.inc)
under both engines and compares its serial results. It covers scalar
arithmetic and atomic operations, timestamp AUX, SIMD operations and flags,
CRC32C, split accesses to non-contiguous pages, a cached instruction
modified through a writable alias, and `REP` resumption after a
page-boundary fault and a PIT interrupt. It also checks PIT interrupt
frames from rings 0 and 3, the `IRETQ`/`SYSCALL`/`SYSRETQ` paths, and
`#DE`, `#UD` on an IST stack, `#GP`, and `#PF` with its error code and
CR2. Debug resume (RF) is excluded from the halt/interrupt flag comparison.
`make emu-check` runs the probe against expected values without QEMU.
On Windows, pass `-Qemu PATH_TO_QEMU` to the build script to enable the
same optional comparison. QEMU is not a runtime dependency.

To compare two hosts, use the same `emu_differential_guest.bin` on both.
Pass `--record FILE` to the [runner](tests/check-differential.mjs) on
the first host, then `--compare FILE` on the second:

```text
node src/projects/emu/tests/check-differential.mjs EMU IMAGE --record result.json
node src/projects/emu/tests/check-differential.mjs EMU IMAGE --compare result.json
```

The runner checks repeatability on each host and compares the image SHA-256,
exit status, full serial output, and guest retired-instruction count
between hosts. QEMU is compared on serial output and guest exit only;
its instruction count is not comparable.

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
the guest's VGA text memory, and tests that `panic` invokes Tiny64OS's
own invalid-opcode handler.

| Candidate | Fit |
| --- | --- |
| [Tiny64OS](https://github.com/dmtomczyk/tiny64os) | The first external kernel checked here. It boots directly to its VGA shell and accepts PS/2 scripts. |
| [kvm-unit-tests](https://github.com/kvm-unit-tests/kvm-unit-tests) | Not an OS, but the best next external CPU tests. It builds individual `x86/*.flat` images for QEMU; port a small test and its startup requirements before trying the whole suite. |
| [ToaruOS](https://github.com/klange/toaruos/tree/master) | A real x86-64 OS with a [Multiboot bootstrap](https://github.com/klange/toaruos/blob/master/kernel/arch/x86_64/bootstrap.S). Its Multiboot 1 header requests graphics, and the full boot needs more than the current CPU and device models. |
| [BareMetal OS](https://github.com/ReturnInfinity/BareMetal-OS) | A small x86-64 assembly OS, but it uses Pure64 rather than the current flat Multiboot launch path. It would need a compatible loader or entry adapter and more device support. |
| [FreeDOS](https://github.com/FDOS/kernel) | Useful for testing 16-bit PC compatibility, not this long-mode implementation. It needs a real-mode BIOS and disk boot path. |
| [Alpine Linux](https://alpinelinux.org/) | The original Alpine virt kernel boots directly and runs a diskless Linux userspace with interactive serial I/O. |

### Loopback PCI networking

`--net-local PORT --net-peer PORT` attaches one legacy PCI virtio-net
device with separate transmit and receive split queues. The emulator
binds and connects only to `127.0.0.1`; each UDP datagram carries one
Ethernet frame without a footer or virtio header. The peer must bind its
port before the guest transmits. This is a link to an explicit host peer,
not TCP port forwarding, DHCP, NAT, or a connection to the LAN.

`make emu-net-check` boots the unmodified Greenfield kernel and uses its
guest `netprobe` to answer ARP and an HTTP request. Browsers need a
separate Ethernet-to-host networking backend; the UDP peer is not a
browser endpoint.

`make emu-churn-check` runs the kernel's
[isolated TCP fixture](../kernel/README.md#ramped-load-and-recovery)
against the same guest image used by QEMU. The host peer exchanges raw
Ethernet over UDP instead of QEMU's framed stream. The fixture enables
`--net-host-clock`, which sets the PIT/TSC ratio for a roughly 1 GHz
guest TSC and advances the clock against host monotonic time after the
first halt. This mode is for single-vCPU Multiboot network guests;
it lets guest retransmission and
expiry timers run while waiting for packets. Outside this mode the clock
remains deterministic. The cascaded PIC also supports the ELCR level
settings used by the guest's legacy PCI interrupt path.

### Alpine Linux

`make emu-alpine-check` extracts `boot/vmlinuz-virt` and
`boot/initramfs-virt` from the local `data/emu/alpine-virt-3.24.4-x86_64.iso`
with `bsdtar`. It skips GRUB and firmware. The emulator builds
`boot_params`, supplies an E820 memory map and initial identity mappings,
and enters the unmodified bzImage through the
[Linux 64-bit boot protocol](https://docs.kernel.org/arch/x86/boot.html#id1).
The guest decompresses itself, so there can be a pause before the kernel
opens its serial console. The check streams the guest output as it arrives
and verifies the serial banner, RAM disk discovery, SLUB and RCU, VGA
initialization, and handoff to the normal `ttyS0` console.

Override the ISO with `EMU_ALPINE_ISO` or the test RAM with `EMU_ALPINE_RAM`.
To work with extracted files directly:

```sh
build/macos/aarch64/release/emu vmlinuz-virt --initrd initramfs-virt \
    --ram-mib 256 --until-serial 'legacy console [ttyS0] enabled'
```

The CLI accepts 16 to 1,024 MiB in 2 MiB increments and up to 64 MiB each
for the kernel and initrd. Linux defaults to 256 MiB and a 1.5-billion-step
budget; Multiboot defaults remain 64 MiB and one million steps.
`--cmdline` overrides the Linux command line.

`--apic` adds minimal ACPI topology for the single local APIC and 24-pin
I/O APIC to a direct Linux boot. Without it, Linux uses the original
PIC/PIT profile. `make emu-alpine-apic-check` requires Linux to select
symmetric I/O mode, generate TSC-deadline interrupts, and answer a live
serial command. The ACPI tables also supply fixed PM registers and an
S5 power-off method; suspend, hotplug and full firmware are not modeled.
`make emu-alpine-platform-check` boots the stock ISO with stdin idle until
login, checks the host-seeded RTC, allocates a 2 MiB huge page from the
guest shell and powers off via ACPI. The original Alpine 3.24.4 ISO also reached
its stock serial login with `--apic`: the run read about 33 MB over
virtio and generated 28,826 TSC-deadline interrupts.

`make emu-alpine-userspace-check` boots the unmodified Alpine kernel with
a generated [minimal initramfs](tests/make-initramfs.mjs). It waits for
the freestanding ring-3 [/init fixture](tests/alpine-init.S) to prompt,
sends a command over COM1, then requires both a standalone reply and a
second prompt. `make emu-alpine-qemu-userspace-check` repeats the round
trip with the same kernel and fixture under QEMU TCG. Set `EMU_QEMU` to
override the QEMU executable.

`--disk FILE` attaches one read-only legacy virtio-mmio block device
(512-byte sectors, up to 128 MiB). Add
`virtio_mmio.device=4K@0xd0000000:5` to the Linux command line to discover
it; the emulator does not add that argument automatically. Stop
diagnostics include the request and byte counts. `make emu-alpine-login-check`
uses the stock kernel and initramfs, attaches the original ISO, and
requires package installation, nonzero disk reads, and the stock serial
login prompt. At 256 MiB on macOS ARM64, Alpine 3.24.4 reached
`localhost login:` in about 1 minute 48 seconds after 1,065 read requests
transferred about 33 MB. The check has a 240-second host timeout and a
9-billion-step guest budget; it stops at the prompt without signing in.

To compare stock media boot against QEMU TCG, use the original extracted
`vmlinuz-virt` and `initramfs-virt` and attach the same ISO as a CD-ROM:

```sh
timeout 45 qemu-system-x86_64 -machine pc,accel=tcg -m 256 \
    -kernel vmlinuz-virt -initrd initramfs-virt \
    -append 'console=ttyS0,115200 nokaslr' \
    -drive file=data/emu/alpine-virt-3.24.4-x86_64.iso,media=cdrom,format=raw,readonly=on \
    -nic none -display none -monitor none -serial stdio
```

The comparison point is the `localhost login:` serial prompt, not EFI
or GRUB startup. QEMU supplies the CD-ROM device, while the interpreter
uses a virtio block device.

Use `--trace-every STEPS` to sample RIP, CR3, virtual time and PIT/PIC
state. This helped distinguish the original post-console stall from a
dead timer: the old clock gave Linux about 1,193 emulation steps between
1 kHz interrupts. With the scaled clock, Alpine calibrates to roughly
152,700 steps per interval and proceeds into userspace. Use
`--time-handoff HEX_ADDRESS` with a serial checkpoint to report host
nanoseconds for image loading, guest execution to that address, and
execution from there to the checkpoint, without stopping at the address.
