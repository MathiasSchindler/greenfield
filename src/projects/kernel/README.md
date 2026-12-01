# Greenfield kernel

An experimental x86-64 kernel with Multiboot and UEFI boot paths.
QEMU defaults to one CPU; both boot paths can bring up to 16 logical CPUs
online. The kernel uses freestanding C11 and reuses
Greenfield's basic types without linking the userspace runtime.
This project is opt-in; it does not change the default runtime build.

From the repository root, with Clang, LLD, `llvm-objcopy`, `wasm-ld`, and
`xxd` on `PATH`:

```sh
make kernel          # build/kernel/x86_64/kernel.bin (boot) and kernel.elf (symbols)
make kernel-run      # boot into the interactive serial shell
make kernel-check    # verify shell interaction, exit, and shutdown
make kernel-net-check # fetch a test HTTP response through an emulated virtio NIC
make kernel-network-check # verify the network tools against an isolated fixture
make kernel-docs-check # check the real Docs server with two Chrome tabs
make kernel-minecraft-check # boot MineC and exercise its Java protocol over the NIC
make kernel-boot-bench # measure QEMU launch and guest boot phases
```

Running requires `qemu-system-x86_64`. The target uses QEMU's TCG emulation,
including on an ARM64 host, with no disk or network attached by default.
The experimental [in-tree emulator](../emu/README.md) boots the same
Multiboot image and can run shell commands from preloaded serial input or
host stdin. Hardware beyond the emulator's narrow serial-console model
still requires QEMU.
All interactive sessions use `make kernel-run`, with optional settings:

| Setting | Behavior |
| --- | --- |
| `QEMU_DISPLAY=none` (default) | Serial console in the current terminal |
| `QEMU_DISPLAY=curses` | Full-screen text console |
| `QEMU_DISPLAY=cocoa` | macOS QEMU window; select the serial console in **View** if needed |
| `KERNEL_NETWORK=off` (default) | No network device |
| `KERNEL_NETWORK=outbound` | QEMU user networking, with no forwarded ports |
| `KERNEL_NETWORK=docs` | Restricted networking; forward Docs on host loopback only |
| `KERNEL_NETWORK=minecraft` | With `KERNEL_MINECRAFT=1`, forward TCP 25565 to the guest on host loopback only |
| `KERNEL_BOOT=multiboot` (default) | QEMU direct boot with serial console and optional networking and SMP |
| `KERNEL_BOOT=uefi` | Experimental offline OVMF boot with a framebuffer console |
| `KERNEL_CPUS=1` (default) | QEMU logical CPU count (1 to 16), for either boot protocol |
| `KERNEL_THREADS=1` (default) | QEMU threads per core; use `2` with an even `KERNEL_CPUS` |

Display and networking options can be combined on Multiboot. UEFI requires
`KERNEL_NETWORK=off` and rejects `QEMU_DISPLAY=curses`. Use `cocoa` for the
GOP framebuffer on macOS, or `none` for serial in the current terminal.
No native graphics driver or terminal emulator runs inside the guest.
The GOP console displays printable ASCII in fixed 8x12 cells, including
distinct lowercase letters.

### UEFI bring-up

The [in-tree UEFI loader](../../system/uefi/loader.c) uses firmware protocols
directly. It needs no UEFI SDK, external bootloader, or runtime library.
Clang and `lld-link` build the loader; QEMU and OVMF are test tools only.

```sh
make kernel KERNEL_BOOT=uefi         # build/kernel/x86_64/uefi/esp/EFI/BOOT/BOOTX64.EFI
make kernel-check KERNEL_BOOT=uefi   # OVMF, ACPI, framebuffer, and USB keyboard
make kernel-check KERNEL_BOOT=uefi KERNEL_UEFI_FAULT=1  # verify a pre-paging diagnostic
make kernel-check KERNEL_BOOT=uefi KERNEL_UEFI_FAULT=trap  # verify a post-paging exception
make kernel-run KERNEL_BOOT=uefi QEMU_DISPLAY=cocoa  # macOS VGA console
```

Set `EFI_DIR` if `edk2-x86_64-code.fd` and `edk2-i386-vars.fd` are not in
QEMU's share directory. The unsigned `BOOTX64.EFI` is relocatable and
contains the kernel ELF, which still loads at a fixed 32 MiB. The loader
prefers GOP on the firmware console's output handle, then falls back to
the firmware's first GOP instance. It shows its progress on the framebuffer
and can report failures there even after firmware boot services are gone.
It passes the memory map, ACPI root, and graphics mode to the kernel.
The kernel starts its GOP console before checking the memory map and ACPI,
then keeps it when switching to its own page tables. The fault test builds
a separate image with an invalid handoff memory map and checks the rendered
diagnostic in QEMU. The trap test checks the exception vector, instruction
address, error code, and fault address on both the framebuffer and COM1.

The kernel reports GOP resolution and stride, the amount and bounds of
conventional RAM eligible for its allocator, and MADT CPU and I/O APIC
counts. The RAM bounds are an envelope, not a contiguous range or a
count of free pages. The loader rejects modes that exceed the 64 MiB
console aperture before leaving boot services. The kernel still needs
its fixed load range starting at 32 MiB to be available.

The kernel validates the ACPI root, MADT, and MCFG, maps one segment-zero
PCIe ECAM range, and lists discovered PCI functions on GOP and COM1.
Each line includes bus/device/function, vendor and device IDs, class
including the programming interface, and revision. Enumeration reads
configuration space only. The IVRS checksum diagnostic alone does not
establish AMD-Vi state. Separate xHCI initialization checks the firmware
BAR assignment, claims the controller, and validates DMA buffers before
enabling bus mastering. Those checks do **not** isolate the device
with an IOMMU.

The supported target is QEMU q35 with OVMF, VGA, and emulated xHCI. Focus
the VGA window (select VGA under **View** if needed), wait for the
`greenfield>` prompt, and type `echo usb`, then `shutdown`. QEMU routes
host keystrokes to the emulated keyboard; no USB passthrough is needed.
The guest scans connected USB 2 root ports and downstream hubs at boot
for one HID boot keyboard. It powers switchable hub ports, resets
connected ports, releases unused controller slots, and keeps the selected
keyboard's parent hubs configured. Scans are bounded to five downstream
hub tiers, 15 ports per hub, eight active slots, and 64 device probes.
It uses MSI to wake the halted shell and supports
US-layout ASCII, Shift, Caps Lock, Tab, arrows, Home, End, Delete, and
the shell's Ctrl shortcuts.
Serial input remains available.

The automated check compares the inventory against QEMU, including a NIC
and an NVMe controller behind PCIe bridges. It puts a mouse before the
keyboard on the USB root ports, verifies USB wake and typed input, and
checks serial input and an elapsed-time interval in userland.
`lspci` lists all discovered functions. Boot prints the ECAM summary, not
each device; set `KERNEL_BOOT_TRACE=1` on a UEFI build to also print the
per-device inventory and retain it in `dmesg`.
`KERNEL_UEFI_USB_HUB=1 make kernel-check KERNEL_BOOT=uefi` repeats
the check with a keyboard behind two emulated full-speed hubs; the value
`empty` checks that an empty hub doesn't prevent a later root-port
keyboard from being found. High-speed single-transaction-translator hubs
have a driver path but are not covered by QEMU's full-speed hub fixture.
The normal image does not enable physical xHCI. USB 3 hubs, multi-TT hubs,
hotplug, and other USB device classes are not supported. The kernel uses the
ACPI MADT for secondary CPU bring-up, not for legacy interrupt routing. The QEMU
UEFI profile provides 128 MiB of RAM. The allocator also uses eligible
conventional memory above the low identity-mapped area. The UEFI kernel
can track every descriptor in the loader's 64 KiB memory-map handoff,
even when the ranges are not adjacent.
After paging is active, GOP scrolling uses a text cache in RAM and only
writes pixels whose glyphs change. It does not read the framebuffer when
scrolling.

On UEFI, Greenfield measures the TSC against three roughly 10 ms PIT
channel 2 intervals, checks their agreement, and reports the median
frequency. Kernel software deadlines and guest `time_ns()` use the same
nanoseconds-per-tick conversion. The clock fails explicitly if calibration
is missing or unstable. Physical UEFI also requires an invariant TSC.
Multiboot retains the nominal 1 GHz QEMU TCG clock. This does not
calibrate the separate local APIC timer or verify clocks across
physical CPUs.

Use `make kernel KERNEL_PROFILE=lenovo` for the physical Lenovo keyboard,
RTL8168H, and boot DHCP. Use `make kernel KERNEL_PROFILE=lenovo-amdvi` for
the separate AMD-Vi and fast-boot test image. These presets retain the
existing image paths and individual build flags; the default build and
installed EFI images do not change.

For Ethernet latency experiments, add `KERNEL_RTL8168_MSI=1` to the Lenovo
profile and optionally `KERNEL_RTL8168_RX_BATCH=1`. These are separate,
opt-in images. See [the Ethernet benchmark](docs/network.md#native-rtl8168h-polling-msi-and-ingress-pressure)
for the cable workload and the limits of the VFIO measurements, or
[arm a bare-metal run](docs/network.md#armed-bare-metal-run) with a
separate `KERNEL_DOCS_BENCH=1` boot image and automatic peer-side logging.

`KERNEL_FAST_BOOT=1` builds a separate `fast-boot` image. It sends a
targeted INIT to each prepared secondary CPU, then waits 10 ms after the
last delivery instead of waiting 10 ms per CPU. INIT deassertion, SIPI,
and the online acknowledgement are still handled one CPU at a time,
so the startup trampoline can keep its single stack and CPU handoff.
There is no broadcast, and the same startup timeout and AP work checks
apply.

On QEMU UEFI with secondary CPUs, the boot CPU initializes the keyboard
during the shared INIT wait. If USB initialization returns early, it
waits out the rest of the 10 ms before sending SIPIs. USB reset and
recovery delays are unchanged, and the prompt still comes after both
USB setup (or a reported failure) and SMP verification. The physical UEFI
path does not overlap the two.
On UEFI, `dmesg` timestamps `kernel: first shell prompt ready` after the
prompt is drawn. Unlike `kernel: x86-64 booted`, this includes userland
startup and any boot DHCP, but neither includes firmware or GRUB time.
Initial DHCP includes approximately 600 ms of address-conflict probes
even when the server responds immediately.

On QEMU and the in-tree emulator, the fast image first tries three
roughly 2 ms PIT samples and accepts their median only if they are in
range and within a 1% spread. It retries the original three 10 ms samples
if the short measurement fails. Physical UEFI keeps the original
calibration even in the fast image. The fast image is opt-in; its AP
startup has not been validated on the physical Lenovo.

#### Physical UEFI validation

For a first physical smoke boot, copy the normal `BOOTX64.EFI` to
`EFI/BOOT/BOOTX64.EFI` on a removable FAT32 USB drive. Use the firmware's
one-time UEFI boot menu and an attached display. The loader is unsigned,
so this requires firmware configured to permit it. The expected milestone
is a visible inventory and `greenfield>` prompt, not a working USB
keyboard or network. Do not copy the image to the internal drive for
this test. If the USB entry is missing, check that the firmware sees it as
UEFI media; a USB drive with a FAT32 EFI System Partition is a useful
cross-check. If it is listed but `Greenfield: UEFI loader entered` never
appears, the firmware may not have started the image, or it may not be
showing its console on the attached display. If a line appears and boot
stops, record the last line and any EFI status shown. In particular,
`boot services exited; entering kernel` is the last loader stage, and
`kernel: kernel page tables active` confirms the kernel switched mappings
and could still write to the display. If physical COM1 is accessible,
it also carries the kernel log at 115200 baud, 8N1.
If an exception occurs, record the full `exception` line (including RIP
and error code) and the `page fault address` line if present.

`kernel: SMAP self-test passed: blocked an unguarded user read` means
a guarded read succeeded and a deliberately unguarded read of the same
user page trapped on the boot CPU. If the boot CPU does not support SMAP,
the SMAP-specific check and its message are skipped; the user-copy
page-fault fixup check still runs.

For the Milestones 0–3 capture, record the build revision and profile,
machine and firmware version, CPU topology, and the full boot log. At
the prompt capture `cpuinfo`, `lspci`, `lsusb`, `meminfo`, and `dmesg`,
including MADT/APIC IDs, LAPIC calibration, SMAP and IVRS or DMAR results
where exposed. Run `probe --quick` repeatedly on SMP, check that `uptime`
advances, and compare `MemFree` before and after the probes. For the Lenovo
device profiles also capture `netinfo` and any AMD-Vi diagnostics. Keep
network checks on an isolated LAN. Run NVMe validation only with an
identified, dedicated test namespace, never the system disk. Record any
differences from the OVMF checks before marking the physical milestone done.

#### Lenovo USB 2 keyboard and mouse

Use the same Lenovo profile whether the input devices are plugged directly
into the machine or into a USB 2 hub:

```sh
make kernel KERNEL_PROFILE=lenovo
```

Copy `build/kernel/x86_64/uefi/lenovo-xhci/rtl8168-net/esp/EFI/BOOT/BOOTX64.EFI`
to `EFI/BOOT/BOOTX64.EFI` on removable media. Keep the normal diagnostic
image available. At boot Greenfield searches the allowlisted chipset
controller (`01:00.0`, AMD `1022:43ef`) and both CPU controllers (`0b:00.3`
and `0b:00.4`, AMD `1022:1639` rev 00), all with Lenovo subsystem
`17aa:3728`. It can use a keyboard and mouse on different controllers.

The scan supports boot-protocol keyboards and mice behind full-speed
hubs and high-speed USB 2 hubs with single or multiple transaction
translators. The VIA VL813's USB 2 side (`2109:2813`) uses a single
translator for the attached low-speed input devices. QEMU checks typing
and mouse reports behind full-speed hubs, including across two controllers;
the physical hub and its split transactions still need a bare-metal boot.
The profile does not enumerate the hub's SuperSpeed side or USB Ethernet,
handle hotplug, or provide a mouse cursor or wheel input.

The experimental image verifies AMD-Vi state using IVRS and PCI
configuration, and leaves USB disabled if remapping is active or cannot
be verified. It does not change IOMMU settings. It also requires
firmware ownership handoff, a valid BAR0, MSI, 4 KiB controller pages,
and at most 32 scratchpads per controller. Look for `USB HID boot
keyboard ready` and `USB HID boot mouse ready`. Run `lsusb`, move the
mouse and hold a button, then run `lsusb` again. The report count and
signed cumulative `dx`/`dy` should change; the button mask is left=1,
right=2, middle=4. To check a different controller, move the keyboard
while powered off and boot the same image again.

With the same build flags, `KERNEL_UEFI_XHCI_AMDVI=inactive` runs
the UEFI test against inactive emulated AMD-Vi, and `active` verifies
that takeover is refused while the serial shell remains usable.
`KERNEL_UEFI_USB_HUB=1` checks both devices behind hubs, and `split`
places them on separate controllers with an empty controller between
them. Use `KERNEL_PROFILE=lenovo-amdvi`
for the separate, explicit per-requester AMD-Vi isolation profile.

The shell also has four built-in userland programs for inspecting the machine:

| Command | Reports |
| --- | --- |
| `lspci` | PCI address, vendor/device IDs, class, revision, and the Greenfield driver that claimed the function, if any. It uses ECAM on UEFI and Q35 Multiboot, with legacy configuration access on the in-tree emulator. |
| `rtl8168` | Read-only PCI and, on supported UEFI hardware, register diagnostics for the Realtek Ethernet controller. It does not claim or configure the device. |
| `lsusb` | PCI controller, root and hub ports, and descriptor IDs, speed, and interface codes for the configured boot keyboard and mouse. Also shows mouse report count, cumulative relative motion, and button mask. It does not list unconfigured devices or support hotplug. |
| `meminfo` | Total, free, and used physical memory tracked by Greenfield's allocator, and the tracked portion above 4 GiB. This is not the installed DIMM capacity. |
| `cpuinfo` | CPUID identity and address widths, CPUs brought online by Greenfield, and the firmware CPU count when available. |
| `ps [PID]` | A process snapshot, or details for one PID. Includes parent, job, CPU, state, memory, and exit status where applicable. |
| `top [SAMPLES [INTERVAL_MS]]` | Repeated process snapshots with recent boot-CPU scheduler usage. Defaults to three samples, 250 ms apart. |

These are read-only commands, not driver enablement or Linux-compatible
reimplementations. Their sources are in [`src/userland`](../../userland).

### Using the shell

Use `help` for the command overview and `help COMMAND` for syntax.
`clear` clears the framebuffer and sends a clear-screen sequence to serial.
`dmesg` shows the latest 64 completed kernel log lines with milliseconds since
kernel entry and three decimal places (e.g. `[15.237 ms]`). The display has
microsecond resolution; accuracy depends on the calibrated clock. If
calibration is unavailable, the timestamp reads `[clock unavailable]`.
The log does not capture user output, firmware/GRUB messages, or previous
boots. `uptime` reads the same clock in whole milliseconds, and
`time COMMAND [ARG ...]` reports elapsed whole milliseconds for a foreground
program (not a shell builtin).

`probe` checks ring-3 startup, virtual memory, and system calls. `probe -v`
reports each group, and `probe --quick -v` skips the 32 MiB VM exercise.
It prints the logical CPU ID and exits with status 7 on success, or prints
`probe: FAIL <stage>` and exits with status 1.
`probe fault` deliberately reads a decommitted page. The expected
result is `exit status 142` (128 + page-fault vector 14), followed by a
usable shell. Exiting the guest checks that no pages were leaked.
`exit` returns to init, which ends the guest. `shutdown` powers off a virtual
guest; physical ACPI power-off is not implemented. `reboot` writes the
validated 8-bit ACPI I/O reset register on UEFI, or uses the reset port on
QEMU-compatible guests. Unsupported reset methods report an error. The
in-tree emulator reports `system-reset` and stops instead of running firmware.

The shell supports arguments, single and double quotes, `>` to replace file
contents, and `>>` to append. Either operator creates a missing RAM file.
Pipelines, expansion, and input redirection are not supported.

On the USB keyboard or a serial terminal:

| Key or command | Action |
| --- | --- |
| Tab | Complete a command name, an unquoted RAM filename for `cat`, `touch`, `rm`, `cp`, or `edit`, or an unquoted `>`/`>>` target. A unique match adds a space; ambiguous matches extend the common prefix or list choices. |
| Up / Down | Recall older or newer commands. Down past the newest restores your unfinished line. |
| `history` | Show up to 32 recent commands, kept only for this shell session. |
| Ctrl+R | Search backward by substring. Press Ctrl+R again for an older match, Enter to run it, Right to edit it, or Ctrl+C to cancel. |
| Left / Right, Home / End | Move within the line. Ctrl+A and Ctrl+E also go to the beginning and end. |
| Backspace / Delete | Remove a character before or at the cursor. Ctrl+D deletes at the cursor or exits on an empty line. |
| Ctrl+C, Ctrl+U, Ctrl+K | Cancel the current input, erase before the cursor, or erase after the cursor, respectively. Ctrl+C also stops a foreground command running on the boot CPU (exit status 130), except commands that handle their own input. |

Ctrl+C does not stop background jobs or commands dispatched to secondary
CPUs. Ctrl+Alt+Del is not a reset shortcut; use `reboot` from the shell.
`netprobe` is a foreground test fixture, not a general-purpose background
server. Use Ctrl+C to stop it; use `netbench` to probe a LAN peer.

`kernel-check` also requires Node.js and `timeout`; `KERNEL_TIMEOUT` sets its
per-boot deadline (default 15 seconds). The interactive target has no
deadline by default; set `KERNEL_RUN_TIMEOUT` to bound them.

### Process diagnostics

```text
cpuburn 1500 &
ps
top 3 250
wait
```

`ps` lists the foreground chain, background jobs, and loaded query
workers. PIDs identify process instances and are separate from shell job
IDs. A completed background job stays visible, with its exit status,
until `wait` collects it. CPU identifies the assigned logical CPU, not
necessarily a CPU executing that process at the instant of the snapshot.
Idle query workers have no current CPU assignment.

`PRIVATE_KIB` counts backed user pages (including code, stack, and
arguments), not page tables or kernel buffers. `RESERVED_KIB` counts
virtual arena reservations, including their committed portions.
`SHARED_KIB` is mapped snapshot memory, not additional physical memory
owned by the worker. `RUN_MS` is approximate scheduled time on the
boot CPU, including syscall time. `BSP%` is the change in that time
between samples; the first sample, new processes, and secondary-CPU
processes show `-`. Measured rows are sorted by recent boot-CPU usage.
This is not a hardware-cycle or system-load meter.

`READY_MS` and `MAX_READY_MS` are cumulative and longest waits in the
boot CPU's runnable queue, respectively. `BLOCK_MS` is time waiting for
an event such as console input, network I/O, a child, a job, a query, or a
timer. All three include any applicable wait still in progress. Direct
AP dispatch does not use this queue; if a job is promoted, only its time
in the boot CPU queue is counted.

`AP_TICKS` records completed secondary-CPU work for a process, including
completed calls by a persistent query worker. `cpuinfo` reports cumulative
completed busy ticks and backwards-clock samples per AP. The start and end
of each slice are read on the same logical CPU. These are raw guest TSC
ticks, not calibrated milliseconds, hardware busy cycles, or live
utilization. An in-progress slice is not included.

The `Jobs:` line reports occupied slots, capacity, the high-water mark,
and launches rejected because the table was full. Completed jobs consume
a slot until collected. `meminfo` additionally reports peak allocator
usage (including permanent allocator-backed pages), failed physical-page
allocations, and pages quarantined rather than reused after an unconfirmed
NIC reset. Reading these totals does not scan physical pages. Failed
virtual-address reservations are not physical allocation failures.

`top` takes 1 to 20 samples at intervals of 50 to 5,000 ms and sleeps
between samples. It prints each sample rather than clearing the serial
screen. For the emulator's default deterministic clock, use `ps` or
`top 1`; use QEMU for timer-driven refreshes.

## Boot timing

`make kernel-boot-bench` uses Node.js to measure 20 sequential QEMU
Multiboot boots by default. It selects Multiboot even if `KERNEL_BOOT=uefi`
is set.
Set `KERNEL_BOOT_RUNS` to change the sample count and `KERNEL_BOOT_RESULTS`
to a new absolute CSV filename to save the raw data. The benchmark builds
a separate instrumented image; ordinary boots do not print timing data.

Host wall time starts before launching QEMU and ends when the shell prompt
arrives on the serial pipe. It includes QEMU startup and firmware; the guest
markers begin later, at Multiboot entry. The final guest marker is the
shell's first request for console input. The kernel prints the buffered
markers only after taking that last timestamp. Guest TSC ticks under TCG
are virtual elapsed time, not physical CPU cycles or instruction counts.
Compare like QEMU, machine, CPU, and host configurations across runs.
The benchmark reports PIT calibration and AP startup separately. Run it
with and without `KERNEL_FAST_BOOT=1` at the same `KERNEL_CPUS` to compare.
UEFI images built with `BOOT_TIMING=1` emit the same markers, starting
at the UEFI kernel entry rather than the Multiboot entry.
They also emit `boot-uefi:` with PCI start/end, USB start, USB controller
and root-port power ready, cumulative root-port reset/recovery ticks,
and keyboard ready (report armed). All fields but the cumulative count
are guest TSC timestamps; zero means a phase was not reached. The
remaining interval after controller readiness, minus root-port reset
ticks, includes device enumeration, downstream hubs, and keyboard
configuration. With overlap, the AP startup interval includes the USB
work it overlaps; don't add those two intervals. Keyboard readiness to
userland can be checked by sending a QMP `send-key` at the first prompt
and waiting for the character echo.

## Kernel payload compression

The boot images are currently uncompressed. To measure kernel code and
initialized data without the embedded userspace programs, extract a
measurement-only flat image from the default UEFI ELF:

```sh
llvm-objcopy -O binary --remove-section=.boot_images \
    build/kernel/x86_64/uefi/kernel-uefi.elf kernel-only.bin
llvm-objcopy -O binary --only-section=.text \
    build/kernel/x86_64/uefi/kernel-uefi.elf text.bin
```

These are not boot images. They exclude zero-fill memory and the EFI loader.
On the `5fa35e2` build, the byte counts were:

| Input | Raw | XZ | XZ with x86 BCJ | Zstd `-19` |
| --- | ---: | ---: | ---: | ---: |
| Kernel without `.boot_images` | 164,056 | 68,728 | 66,852 | 72,758 |
| `.text` only | 132,971 | 64,624 | 62,676 | 68,396 |

Both XZ runs used `-T1 --check=crc32 --lzma2=preset=9,dict=256KiB`;
the BCJ run added `--x86` before `--lzma2`. All decoded samples matched
their inputs byte for byte. BCJ saved 2.7% on the compressed kernel-only
image; it is worth testing on code separately, not assuming it improves a
bundle of code and user assets. Compare the final EFI size including the
decoder, and measure physical cold-boot latency, before choosing a codec.

## RAM filesystem

The guest starts with an empty, flat RAM filesystem. It never writes host
files and all guest files disappear on shutdown. It holds up to 16 files
of 1 KiB each. Names use ASCII letters, digits, `.`, `_` and `-`; there
are no directories or `.`/`..` entries. `touch` creates a missing file or
leaves an existing file unchanged (there are no timestamps yet).

Try this in the guest shell:

```text
touch note
echo "hello from Greenfield" > note
ls
cat note
rm note
ls
```

Use `ls -l` for byte counts and `cat -n FILE` for numbered lines.
`cp SRC DST` copies a file, replacing the destination if it exists.
`rm -i FILE ...` asks before removing each file; only `y` or `Y` confirms.
Use `--` with `cat` or `rm` to pass filenames that would otherwise be options.
`edit FILE` loads an existing file or starts an empty buffer. Enter lines to
append them, then type `.save` to write and exit or `.quit` to discard changes.
Use `.print` to review, `.undo` to remove the last line, and `.clear` to start
over. Double a leading dot to enter literal text such as `..save`.

The file utilities are separate ELF programs under
[`src/userland`](../../userland/), not shell builtins.

## Source layout

- [kernel.c](kernel.c) handles boot, x86-64 CPU and interrupt setup, console
  I/O, and top-level syscall dispatch. [entry.S](entry.S) and [cpu.h](cpu.h)
  define the entry paths and saved CPU frame layout.
- [uefi_platform.c](uefi_platform.c) maps GOP and PCI MMIO and handles
  UEFI USB, NIC, and DMA-remapping bring-up.
- [vm.c](vm.c) owns physical pages, page tables, and validation of user
  mappings. [process.c](process.c) owns program launch, exit, and teardown;
  it releases network references before destroying an address space.
- [scheduler.c](scheduler.c) contains the boot CPU's runnable queue and
  per-task wait state.
- [net.c](net.c) owns network syscalls, receive routing, and endpoint
  queues. [drivers/](drivers/) contains device-specific code, including
  [virtio-net](drivers/virtio_net.c), [virtio-blk](drivers/virtio_blk.c),
  [xHCI](drivers/xhci.c), and [RTL8168 diagnostics](drivers/rtl8168.c).
  The selected NIC supplies [typed device operations](net.h) for common
  receive, readiness, transmit and optional queue pinning. Selection is
  made during bring-up, not per packet. Batch TX, DMA loans and some
  interrupt handling still have device-specific paths. TCP remains in
  guest userspace.

### Realtek Ethernet bring-up

Boot the UEFI image on the Lenovo (use the usual
`KERNEL_UEFI_LENOVO_XHCI=1` build option for its USB keyboard), then run
`lspci` and `rtl8168`. The Linux inventory for this machine identifies
`10ec:8168` revision `15`, subsystem `17aa:3728`, and chip XID `541`.

The command reports PCI command/status, the subsystem, power state, raw
BAR dwords, and MSI/MSI-X/PCIe capability offsets (`00` means absent or
not found). On UEFI it adds a live read of `TxConfig` from the assigned
64-bit memory BAR2 if the layout matches, memory decode is already on,
the function is confirmed in D0, and BAR2 is a page-aligned address below
4 GiB that does not overlap tracked RAM or PCI ECAM. Only XID `541`
allows the additional MAC, `ChipCmd`, and `PHYstatus` reads. The link
report shows negotiated speed and duplex when the PHY reports an
unambiguous speed. An all-ones PHY read reports unknown, not link up.
A down link does not prove a fault because the diagnostic does not bring
up the PHY. Compare cable-in and cable-out reports with Linux `ethtool`.

The plain `rtl8168` command does not claim the device and maps its registers read-only.
A PCI-only report or a skipped-register reason is useful bring-up data.
The register offsets and XID encoding can be cross-checked against the
[Linux r8169 driver](https://github.com/torvalds/linux/blob/master/drivers/net/ethernet/realtek/r8169_main.c).

#### Experimental VFIO packet test

Build a separate image with `make kernel KERNEL_BOOT=uefi KERNEL_UEFI_RTL8168_TEST=1`.
Keep the **host** IOMMU enabled, and do not add a **guest** IOMMU. The
active test is disabled on bare metal, in the default build, and if the
guest sees an IOMMU. QEMU's RTL8139 model is not a substitute for this NIC.

On the Lenovo, `0000:08:00.0` shares IOMMU group 7 with Wi-Fi, SATA,
and a USB controller. Unbinding just `r8169` does not make the group
viable. Before changing bindings, confirm that no storage, network route,
or console input depends on the affected devices, that the NIC's bus
reset is contained, and that the original drivers can be restored. Assign
only the NIC to the guest. After the guest exits, restore the original
drivers and check that the host devices and interfaces are back.

For this Lenovo's cabling, `bash tests/rtl8168-vfio-lenovo.sh --check`
from the kernel directory runs a read-only host preflight. Run the same
command without `--check` in a local terminal for the temporary handoff
and KVM launch. Invoking it with `sh` also works; it switches to Bash.
The helper uses interactive sudo for the PCI changes and, if needed, to
raise the locked-memory limit to 256 MiB for the launcher and its children
only. QEMU runs as your user. The helper times out after two minutes and
restores the original drivers on exit. It expects QEMU, `prlimit`,
`setfacl`, and the ordinary Ubuntu OVMF 4 MiB firmware pair, or the
firmware pair under `EFI_DIR`.
Use `--probe` to run the guest diagnostics and packet test automatically.
It starts the Linux USB peer as soon as the guest is ready, prints both
transcripts, and returns success only if both sides confirm the exchange.
For a manual run, start the Linux peer below in a second terminal after
the guest reaches the shell.

Run `sh src/projects/kernel/tests/rtl8168-vfio-lenovo.sh --load` from the
repository root to exchange 4096 full-size Ethernet
frames (1514 bytes before FCS) in bursts of up to four. The load waits
for a short readiness echo and checks one full-size frame before sending
bursts. Greenfield checks the nonce and payload of each echo, reports TX
completions and matched RX replies, and limits the data phase to 15
seconds. TX completion alone does not prove a frame was delivered. The
reported rate is for one direction of the verified echo traffic; it
includes the Linux USB peer and QEMU overhead and is not the NIC's line rate.

Once an administrator has made the group viable and granted the VM
process access to KVM and VFIO, start the guest from the repository root.
Set `EFI_DIR` to the firmware directory described above. On Ubuntu, if
the files are named `OVMF_CODE_4M.fd` and `OVMF_VARS_4M.fd`, use a local
directory with symlinks to that matching pair under the launcher names.

```sh
sh src/projects/kernel/uefi-qemu.sh "$EFI_DIR" \
    build/kernel/x86_64/uefi/rtl8168-test/esp qemu-system-x86_64 \
    -machine q35,accel=kvm -cpu host -m 128M -nodefaults -nic none \
    -display none -serial stdio -monitor none -no-reboot -device VGA \
    -device isa-debug-exit,iobase=0xf4,iosize=4 \
    -device pcie-root-port,id=rtl-port,chassis=1,slot=1 \
    -device vfio-pci,host=0000:08:00.0,bus=rtl-port
```

On Linux, use the USB NIC on the isolated cable as the peer, not the
Internet uplink. No IP addresses are needed for the packet test. For
example, with the Lenovo's current peer interface:

```sh
sudo python3 src/projects/kernel/tests/rtl8168-peer.py enx3c18a09d527d
```

In the Greenfield shell run `rtl8168 test`. The driver checks the PCI
variant, XID and MAC, masks interrupts, and polls one TX and one matching
RX frame. It stops DMA before returning. If teardown cannot be confirmed,
power off the VM before retrying. If link is down, the test wakes the PHY,
restarts autonegotiation, and waits up to five seconds for carrier. It
does not load Realtek firmware or perform full cold PHY initialization.
This isolated test profile does not attach the device to the IP stack.

On the Lenovo IdeaCentre 5 14ARE05, the onboard RTL8168H (XID `0x541`)
recovered carrier after VFIO reset and completed a physical Ethernet
round trip with a directly connected USB RTL8153 peer. Linux reclaimed
the onboard NIC after the guest exited. The same setup also matched all
4096 full-size replies in one load run (267 ms, 185.4 Mb/s per direction).

`make kernel-rtl8168-check` exercises register diagnostics, DMA ownership,
the request/reply exchange, the polled Ethernet rings, and fail-closed
teardown with a software fixture. The fixture does not verify physical hardware.

#### Experimental Lenovo networking at boot

```sh
make -C src/projects/kernel kernel KERNEL_BOOT=uefi \
    KERNEL_UEFI_LENOVO_XHCI=1 KERNEL_UEFI_RTL8168_NET=1
```

The EFI image is written to
`build/kernel/x86_64/uefi/lenovo-xhci/rtl8168-net/esp/EFI/BOOT/BOOTX64.EFI`.
The Lenovo's existing `Greenfield (Lenovo, UEFI)` GRUB entry chainloads
`EFI/greenfield/BOOTX64.EFI` on the internal ESP. Updating that one file
does not require changing GRUB or the default boot entry. Keep the
previous EFI file available for rollback.

This profile retains the Lenovo USB keyboard and attaches the allowlisted
RTL8168H to the IPv4 stack if PCI identity, BAR2, power, and the DMA
preflight pass. It will not disable active IOMMU translation. The NIC
polls kernel-owned DMA rings and can receive unicast and broadcast frames.
The receive ring is padded away from driver state, and a write into its
guard descriptor stops the NIC and is reported on the console.
The polled TX path re-kicks after a completion if descriptors remain, and
retries a missed doorbell once before timing out. A persistent stall logs
the descriptor and NIC status; with AMD-Vi enabled it also reports pending
IOMMU events. After a confirmed DMA stop, `dhcp` can restart the controller.
A ring fault or unconfirmed DMA stop cannot be retried this way.
It starts without a static IPv4 address. The console reports driver and
link state, then runs `dhcp` before the shell prompt. A failed or timed-out
attempt does not prevent use of the shell. Check `netinfo` for TX completions,
received and rejected frames, and RX ring faults, and check `rtl8168`
or run `dhcp` again once carrier is up. Connect the onboard Ethernet port
to a DHCP-enabled LAN; the direct cable to the Linux USB peer does not
provide DHCP when Linux is not running. No Realtek firmware is loaded;
carrier and lease acquisition after a full cold power cycle need separate
validation on the Lenovo.

With OVMF, `make kernel-check KERNEL_BOOT=uefi KERNEL_UEFI_LENOVO_XHCI=1
KERNEL_UEFI_RTL8168_NET=1` checks the startup DHCP path using QEMU virtio-net.
Set `KERNEL_BOOT_DHCP_NO_SERVER=1` in the environment to test the timeout.
These checks do not replace a physical RTL8168H test.

### Experimental RTL8152 and RTL8153 USB cable test

The RTL8152 and RTL8153 are development transports for the
[browser-Wasm emulator](../emu/README.md). WebUSB passes USB transfers to a
dedicated physical NIC (WinUSB via Zadig on Windows), giving the guest raw
Ethernet instead of browser HTTP APIs. This is separate from the bare-metal
multi-queue PCIe NIC work.

`make kernel KERNEL_BOOT=uefi KERNEL_UEFI_RTL815X_TEST=1` builds a separate
QEMU UEFI image under `build/kernel/x86_64/uefi/rtl815x-test/esp`.
Connect the two adapters directly with an Ethernet cable and pass **both**
into one guest. From the repository root, with `EFI_DIR` pointing at the
OVMF firmware directory:

```sh
sh src/projects/kernel/uefi-qemu.sh "$EFI_DIR" \
    build/kernel/x86_64/uefi/rtl815x-test/esp qemu-system-x86_64 \
    -machine q35,accel=tcg -cpu qemu64,+rdrand -m 128M -nodefaults -nic none \
    -display none -serial stdio -monitor none -no-reboot -device VGA \
    -device isa-debug-exit,iobase=0xf4,iosize=4 \
    -device qemu-xhci,id=xhci,msi=on,msix=off \
    -device usb-kbd,bus=xhci.0,port=2 \
    -device usb-host,bus=xhci.0,vendorid=0x0bda,productid=0x8152 \
    -device usb-host,bus=xhci.0,vendorid=0x0bda,productid=0x8153
```

Both adapters must be attached at boot. No host echo program, bridge,
DHCP, or IP addresses are needed. Do not assign an adapter the host depends
on for networking. On Windows, the QEMU build must support `usb-host` and
be able to claim each adapter. WinUSB cannot reset the physical device; if
QEMU disconnects it on reset or rejects configuration 1, use a Linux QEMU
host instead. If SuperSpeed passthrough is unavailable, connect the RTL8153
through a USB 2.0 port or hub to make it enumerate at USB High Speed.

The [RTL8152](drivers/rtl8152.c) and [RTL8153](drivers/rtl8153.c) paths
select Realtek's vendor configuration 1, check the silicon XID, and set
up their MAC and FIFOs separately. Greenfield sends 256 frames in each
direction separately, then 256 more per direction in paired batches (both
transmit before either receives). Each USB burst holds four Ethernet frames,
with 16 sizes from 60 through 1514 bytes. Receivers verify the session nonce,
sequence, addresses, length, and every payload byte. Success reports
**512 frames and 294688 Ethernet bytes per direction** (excluding FCS) and
`bidirectional traffic verified`. A failure reports the direction, the
number of validated frames, and the reason. The traffic phase is bounded
to 45 seconds. This is a cable integrity test, not a full-duplex throughput
benchmark. Both xHCI slots are disabled before the boot keyboard is armed.

With only one adapter attached, the existing 60-byte echo test still runs
instead. Leave the other adapter on the host and run
`sudo python3 src/projects/kernel/tests/rtl8168-peer.py IFACE` on Linux
before booting Greenfield. The success message is `matched Ethernet reply`.
Neither test supports IPv4, hotplug, USB 3 hubs, or loading PHY firmware.

`make kernel-rtl815x-check` exercises single- and dual-NIC traffic, including
split RX aggregates and corrupted, duplicate, reordered, and lost frames,
with a software fixture. It does not verify physical QEMU USB passthrough.
The [Linux r8152 driver](https://github.com/torvalds/linux/blob/master/drivers/net/usb/r8152.c)
is a reference for the vendor register and packet formats.

### Experimental AMD-Vi isolation

Append `KERNEL_UEFI_AMDVI=1` to the Lenovo network build to put the RTL8168H
and xHCI in separate DMA domains. This writes
`build/kernel/x86_64/uefi/lenovo-xhci/rtl8168-net/amdvi/esp/EFI/BOOT/BOOTX64.EFI`;
it does not replace the regular build or install anything onto the ESP.
Keep the known-good GRUB image when trying this profile.

The domains use 4 KiB identity-addressed mappings only for dedicated driver
DMA pages. The NIC can read but not write its TX payload pages; its rings and
RX buffers are read/write. Driver state, application memory, and IOMMU tables
are not mapped into either domain. Unclaimed requester IDs reaching the unit
use a blocking page table. VirtIO has no domain in this profile and is not
started. This does not isolate peer-to-peer paths that bypass the IOMMU or
configure interrupt remapping. Dynamic IOVA mapping and unmapping are not
supported; the static domain pages remain reserved until platform reset.

The profile requires one inactive AMD-Vi unit with a verified IVRS and PCI
identity, supported requester scopes, and no IVMD reserved-memory rules.
It rejects aliases involving the target requesters, active firmware remapping,
and active ATS or phantom functions on the target devices. It does not start
the managed drivers with unrestricted DMA if preflight fails. On success it
keeps AMD-Vi and its reserved tables in place until platform reset. Boot prints
the result; `dmesg` drains and reports pending IOMMU events.

Run the same OVMF `kernel-check` with `KERNEL_UEFI_AMDVI=1` to test an emulated
AMD-Vi unit. It verifies that an unclaimed PCI device receives a blocking
translation, that xHCI keyboard transfers work, and that an xHCI write
outside its domain faults without changing guest memory. Use the non-AMD-Vi
profile for QEMU VirtIO DHCP and HTTP checks. QEMU does not emulate the
Lenovo RTL8168H; bare-metal firmware policy and NIC operation still need
verification on the Lenovo.

UEFI also validates Intel DMAR remapping-unit descriptors and reports the
firmware's interrupt-remapping flag, without configuring VT-d. Verify
discovery in OVMF with `KERNEL_UEFI_DMAR=1 make kernel-check KERNEL_BOOT=uefi`.

In identity-DMA profiles, VirtIO block allocates its queue rings, command
metadata, and read buffers through the kernel DMA API. The kernel reclaims
device-visible pages only after a confirmed reset; otherwise it quarantines
them until platform reset. GND snapshots and Docs TLS credentials still
require read-only media. GND uses the synchronous read interface; Docs TLS
reads certificate and key data through async `Io` completion. Synchronous
reads use the same submit and collect paths. They release the big kernel lock
between polls without accessing queue state or user memory while unlocked.
An outstanding token reserves the queue until collection or teardown.

`make kernel-block-check KERNEL_TIMEOUT=45` builds the separate
`KERNEL_BLOCK_TEST=1` profile and uses a disposable raw disk. The test
submits reads and writes to two queues, checks that flush waits for both
queues and holds later requests, verifies a completed backend flush, and
restarts QEMU to check data and neighboring sectors. It also checks that a
failed user copy retires its token, and that a detached write and flush do not
strand a queue. With `KERNEL_CPUS=4`, a throttled-device trial checks that another
CPU keeps making syscalls during synchronous reads. Async writes must be
sector-aligned; overlapping operations need caller ordering. The test does
not exercise physical power loss or make the Docs journal durable.

### Experimental NVMe and persistent Docs

```sh
make kernel-block-check KERNEL_BLOCK_TEST=nvme KERNEL_BOOT=uefi KERNEL_CPUS=4 KERNEL_TIMEOUT=60
```

The QEMU fixture checks one dedicated namespace with 512-byte and 4 KiB
logical blocks, async submission and completion, MSI-X-routed queues,
flush, and raw readback after restart. Docs additionally verifies WebSocket
edit replay after QEMU is killed and recovery from a corrupted newer bank.
NVMe uses up to 32 entries per I/O ring (31 outstanding tokens), limited
by the controller. DMA buffers and PRP lists are allocated on demand.
The fixture fills the rings and collects data in reverse token order, in
addition to verifying flush barriers. This is not a physical power-loss test.

`make kernel KERNEL_BOOT=uefi KERNEL_DOCS_NVME=1` enables the journal
backend without including the raw block test program. This profile requires
one NVMe controller and one namespace. With `KERNEL_PROFILE=lenovo-amdvi`,
NVMe and modern VirtIO-net can use verified, separate requester domains
for their low-memory DMA buffers. In that profile VirtIO-net copies user
TX tails instead of loaning user pages. Other advertised IOMMUs without
a configured domain still cause NVMe to refuse startup. Run
`make kernel-block-check KERNEL_BLOCK_TEST=nvme KERNEL_PROFILE=lenovo-amdvi KERNEL_CPUS=4 KERNEL_TIMEOUT=75`
to verify block I/O and Docs over VirtIO-net under QEMU AMD-Vi. The driver
does not add namespaces or change their format. Create a **new disposable
image file** with:

```sh
node src/projects/kernel/tests/docs-nvme-image.mjs NEW_RAW_IMAGE
```

Expose that image as the dedicated NVMe namespace. Docs refuses an
unformatted namespace or one of a different size and takes exclusive
ownership of the block device while running. Each commit updates the
inactive bank, flushes it, then writes and flushes its generation and hash.
The previously committed bank is left intact. The default Docs profile
still uses a RAM journal, and GND still uses synchronous reads.

## Boot and program loading

The Multiboot path starts in 32-bit protected mode and temporarily maps
the first 4 MiB to switch to long mode; the UEFI loader hands off in long
mode. Both paths use the firmware memory map to populate the allocator
from usable physical addresses below 64 GiB. Memory above 64 MiB uses
a supervisor-only direct map; holes in the firmware map are not mapped
as RAM. Multiboot allocates after the loaded image;
UEFI uses conventional-memory descriptors starting at or above 2 MiB.
The final supervisor map uses 2 MiB pages for fully usable, aligned RAM and 4 KiB
pages elsewhere. A locked pool supplies per-CPU caches of 4 KiB pages.
Allocation zeroes pages before publishing them. Each program can reserve
up to 4,096 ranges in the 124 TiB heap window from 4 TiB to the end of
the lower canonical half, and commit, decommit, or release them
in 64 KiB units. Aligned commits use 2 MiB pages when contiguous physical
memory is available; partial unmaps and protection changes split them
into 4 KiB mappings as needed. Reserved space does not require physical
backing until commit. The smoke probe
commits 32 MiB, checks that recommitted memory is zero, and releases it.

The first ring-3 program, [init](../../system/init/init.c), launches the
[shell](../../userland/shell/shell.c). Both are built separately from the
kernel and embedded as ELF images alongside the [probe](tests/probe.S)
and [shutdown](../../userland/shutdown/shutdown.c).
Parents wait for foreground children; the shell also supports
[restricted background jobs](#experimental-multicore). Programs have
separate page tables and private, NX stacks with unmapped guard pages.
The Multiboot shell test runs the probe repeatedly to verify fresh stacks
and writable data, CPU placement, exit status, and reclamation.
If physical memory runs out while loading a command, the kernel reclaims
the partially built address space and returns an error to the shell
without changing the output redirection target. The shell check exercises
this path in a low-memory guest.
Ordinary user-mode exceptions end the process with status `128 + vector`
and use the same resource cleanup as normal exit. Kernel faults and
fatal hardware exceptions still stop the guest; a failed init is fatal.

### Isolated query workers

The boot ABI lets a catalog-authorized process seal a committed snapshot
and send bounded query descriptors (including up to 1,536 request bytes)
to up to three secondary CPUs. Workers return a scalar or up to 256 bytes.
Each worker has a separate address space and maps the same snapshot
pages read-only and non-executable. Normal requests reuse the worker's
address space; faults and watchdog timeouts discard it. Closing the pool,
including on owner exit or fault, waits for in-flight workers to detach
before releasing their mappings and unsealing the snapshot.

`make kernel-memory-check KERNEL_TIMEOUT=45` boots a four-vCPU guest with
5 GiB RAM and at most 256 MiB below the 4 GiB physical boundary. It
commits and touches over 1 GiB, tests sparse mappings and decommit, and
exercises a built-in byte-counting worker on the high-memory portion of
a 320 MiB shared snapshot, including byte replies, fault recovery, and owner teardown.
This is kernel plumbing, not an AGRIS query engine. It
does not add SSD I/O, a public listener, or a reverse proxy.

The [boot ABI](../../shared/kernel_boot.h) is deliberately temporary. `rax`
selects the operation; `rdi` and `rsi` carry arguments. Console write accepts
at most 256 mapped user bytes. While the shell waits for a byte, it lets a
runnable local background job run or halts until an input interrupt.
COM1 works on both boot paths in QEMU; the UEFI profile also accepts USB
keyboard input through xHCI. Returning to the shell stops the periodic
network wait timer until the next network program opens the NIC.
Foreground launch looks up the command in the embedded boot
catalog, gives the child a read-only argument block, and synchronously
returns its exit status. Output goes to the console or the requested RAM
file; diagnostics still go to the console. Negative results report
rejected operations. Exit reclaims the current program's pages; init's
exit ends the guest. The catalog restricts guest power-off and reset to
the platform-control images, and direct console input to the shell and
authorized foreground tools. Shutdown reclaims all active address spaces
before exiting QEMU.

[`programs.inc`](programs.inc) is the boot catalog: the build and image
embedding both read it, and the kernel looks up the resulting entries.
To add an ordinary command, put its source in
`src/userland/NAME/NAME.c` and add
`PROGRAM(NAME, tool, 0, "NAME [ARGS]")` to the catalog.
Use `net` for programs that need the networking runtime at link time;
privileges still require explicit catalog flags.

The [loader](elf.c) accepts a bounded subset of static x86-64 ELF64:
page-aligned, nonoverlapping `PT_LOAD` segments within a 1 MiB user image
window. It validates file and memory ranges and the executable entry point,
zero-fills segment tails (including BSS), and rejects writable code pages
in the user mapping. There is no executable loading from the RAM
filesystem, dynamic linking, relocation, or thread-local storage. FP/SIMD is
disabled by default; the Docs AES and Minecraft profiles save and restore
user x87/XMM/MXCSR state. Kernel stack canaries are not yet initialized;
this is not intended for untrusted workloads.

## Networking and Docs

The QEMU network profiles and checks in this section require Multiboot.
The client tools also work with the experimental Lenovo UEFI network profile.

For the Minecraft server, run `make kernel-minecraft-run` or build a
separate Ethernet-enabled image with `KERNEL_MINECRAFT=1`. See the
[Minecraft project](../minecraft/README.md) for addresses and the Lenovo
UEFI build.

### Network tools

Run `make kernel-run KERNEL_NETWORK=outbound`, then acquire an IPv4 lease
at the guest prompt:

```text
dhcp
dhcp show
dhcp renew
dhcp static 10.0.2.15 255.255.255.0 10.0.2.2 10.0.2.3
ping 10.0.2.2
dig example.com
traceroute example.com 6
netcat HOST PORT [TEXT]
tcpcheck HOST PORT
curl [-I] http://HOST[:PORT][/PATH]
nettraffic [SECONDS]
netbench HOST [COUNT [ICMP_BYTES]]
```

`dhcp` obtains the address, subnet mask, default gateway, and DNS server.
`dhcp renew` renews an active lease with the original server or broadcasts
a rebinding request once T2 has passed. Renewal is explicit: there is no
background DHCP client. Run `dhcp` again after expiry. `dhcp static`
installs a static IPv4 configuration; use `0.0.0.0` to omit the gateway
or DNS server. Both initial lease acquisition and static configuration
check for address conflicts before installing the address.

On virtio devices that report link status, a link loss stops the running
network command. Reacquire a DHCP lease after link changes; a static
configuration is retained. A same-address renewal installed before the
old deadline preserves existing TCP connections. At actual lease expiry,
the listener closes IPv4 connections and pauses IPv4 admission until a
valid configuration appears; IPv6 continues. `dig` resolves IPv4 A records
using the configured DNS server and retries a matching truncated UDP reply
over TCP. `ping`, `traceroute`, and `netcat` accept IPv4 addresses or hostnames. `ping` sends
one probe by default or accepts a count up to 8. `traceroute` uses ICMP
with a default of 8 hops (maximum 16); QEMU user-mode networking and other
routers may hide hops or not respond. `netcat` is a bounded TCP client:
it optionally sends one text argument, closes the write side, and prints
the reply. It does not listen or stream terminal input. `tcpcheck` times
a TCP connection without sending application data. `curl` fetches a
plain HTTP response body, or its headers with `-I`, and supports shell
redirection (for example `curl http://10.0.2.2:8080/file > file`).
It supports IPv4 literals and DNS names, Content-Length and
connection-close framing, and a 30-second transfer deadline. It does not
support HTTPS, redirects, or chunked bodies. A failed transfer can leave
partial output.

The outbound profile uses QEMU's user-mode network, so DHCP configures the
guest's **virtual** network, not the physical LAN or the host. Normal
shell boots remain offline, and `KERNEL_NETWORK=docs` retains restricted,
loopback-only forwarding.

`netinfo` reports whether a PCI NIC is absent, unsupported, or handled
by virtio-net or RTL8168H. It shows link state when known, IPv4 configuration, and
counters for interrupts, dropped endpoint packets, full TX queues, and TX
resets. It does not acquire a lease or initialize the NIC.

`nettraffic` shows cumulative frame and byte counts since boot. Use
`nettraffic 10 &`, run traffic in the shell, then use `wait` to see the
ten-second sample. Sampling needs link but not an IPv4 lease. The monitor
does not bind a port, enable promiscuous mode, or capture payloads.
RX counts frames taken from the NIC before endpoint delivery; TX counts
frames accepted for transmission, not completions or proof of delivery.
Bytes are the lengths at the driver boundary, without FCS or link overhead.
Protocol rows are exclusive (DHCPv4 and DNSv4 are inferred from ports);
destination MAC rows are a separate unicast/multicast/broadcast breakdown.
The counters cannot see packets filtered or dropped by the NIC, or the
experimental raw RTL8168H diagnostic path.

For a polling baseline, run `nettraffic 10` on a quiet link, then repeat
`nettraffic 10 &` with a nearby ICMP peer. Run `netbench PEER 60 8` and
`netbench PEER 60 1472` in separate samples; use `wait` after each. `netbench`
attempts one probe at a time and reports unanswered attempts and
min/mean/p95/max round-trip times. It measures latency, not line-rate
throughput. For a sustained load
comparison, use the same fixed-size HTTP download and peer for each sample.
If a workload can exceed the sample, lengthen the sample or record whether it
finished inside the window.

Record the elapsed sample time, RX polls with no ready descriptor, drain
budget hits with more work pending, and scheduler network-service time. The
latter is time spent in the instrumented service/drain paths, not total
network or system CPU time. LAPIC timer waits count arms; timer wakes count
actual timer wakes while a network task was waiting, and polling wakes are the
subset with no NIC interrupt route. The sampler itself keeps the network wait
path active even on a quiet link. Check `netinfo` before and after for NIC
completions, rejects and ring faults; an RX budget hit is not a dropped frame.
Keep the peer, frame sizes, test duration, and traffic sampler configuration
the same when comparing a future MSI build.
For automated coverage, `make kernel-network-check` exercises sampled
traffic and ICMP loss; add `KERNEL_NETWORK_POLL_FIXTURE=1` to exercise the
same checks without a NIC interrupt route.

### Experimental SSH diagnostic shell

SSH is not in the default image and does not start at boot. An SSH build
accepts one RSA public key for the `greenfield` user. Start it with `sshd`
at the local prompt after IPv4 is configured (default port 2222). Use
local Ctrl+C to stop the listener. It uses the kernel's random source and
Curve25519/SHA-256, RSA/SHA-256 and AES-128-GCM. It accepts one session at
a time, allows 10 seconds for login, and limits established sessions to
two minutes idle and 15 minutes total. It does not rekey. Use only on a
trusted test network, not an Internet-facing interface.

Generate a **client** key with `ssh-keygen -t rsa -b 3072 -f ~/.ssh/greenfield`
on the client. Copy only `greenfield.pub` to the build host. On the build
host, provision a dedicated **host** key once, in a directory outside the
repository (replace `/path/to/greenfield.pub` with the copied file):

```sh
umask 077
sshdir="$HOME/.local/share/greenfield/ssh-lenovo"
install -d -m 0700 "$sshdir"
openssl genrsa -traditional -out "$sshdir/host.pem" 2048
openssl rsa -in "$sshdir/host.pem" -traditional -outform DER -out "$sshdir/host.der"
openssl pkey -in "$sshdir/host.pem" -pubout -out "$sshdir/host-public.pem"
ssh-keygen -i -m PKCS8 -f "$sshdir/host-public.pem" > "$sshdir/host.pub"
awk '{print $2}' "$sshdir/host.pub" | base64 -d > "$sshdir/host.blob"
awk '{print $2}' /path/to/greenfield.pub | base64 -d > "$sshdir/authorized.blob"
```

Keep the same host key for subsequent builds. The private key **is
embedded in the resulting binaries**; keep the directory and any copy
of the image private. Do not commit or distribute them. If untrusted
users can read the EFI partition, do not install this build there.
Build a separate Lenovo test image from the repository root:

```sh
make -C src/projects/kernel KERNEL_PROFILE=lenovo-amdvi KERNEL_SSH_DIR="$sshdir" kernel
```

The resulting `BOOTX64.EFI` is under
`$sshdir/x86_64/uefi/lenovo-xhci/rtl8168-net/amdvi/fast-boot/ssh/esp/EFI/BOOT/`.
Do not overwrite a known-good EFI image. Copy `host.pub` to the client
over a trusted path, then pin it before connecting (`IP` is the address
shown by `netinfo`):

```sh
printf 'greenfield-lenovo %s\n' "$(cat host.pub)" > ~/.ssh/greenfield_known_hosts
ssh -T -p 2222 -i ~/.ssh/greenfield -o IdentitiesOnly=yes \
  -o HostKeyAlias=greenfield-lenovo -o UserKnownHostsFile=~/.ssh/greenfield_known_hosts \
  -o StrictHostKeyChecking=yes greenfield@IP
```

Type `help` to list the allowed commands, or append `netinfo` to the
`ssh` command for one-shot execution. This is a line-oriented diagnostic
shell with captured command output, not the local console: it has no PTY,
job control, redirection, password authentication, or forwarding. An
authorized client can read RAM files using `cat`. On the build host,
`make kernel-ssh-check KERNEL_TIMEOUT=45` exercises this service in
loopback-only QEMU using disposable keys and an OpenSSH client.

### Docs

`make kernel-net-check` attaches a QEMU virtio-net PCI device using the
transitional I/O transport and split queues. The NIC is absent on normal
boots. The test binds a forwarded TCP port to host loopback only, then
checks that the ring-3 `netprobe` answers ARP and returns the expected HTTP
response from the guest. The test probe polls and supports one controlled
exchange. The kernel receives Ethernet frames once and routes TCP and UDP
by local port, ICMP replies by Echo identifier, and quoted ICMP errors to
the corresponding endpoint. Built-in network programs still construct
outbound frames; only the DHCP command can set interface configuration.

`make kernel-run KERNEL_NETWORK=docs` attaches the same NIC. At the guest
prompt, type `docs`, then open `http://127.0.0.1:18443/` on the host. For another port, set
`KERNEL_DOCS_PORT` when starting QEMU and type `docs PORT` in the guest
with the same value. Use `Ctrl+C` in the host terminal to stop QEMU.
`make kernel-docs-check` uses Chrome (override with `DOCS_CHROME`) and a
temporary browser profile; it tests edit propagation both ways and replay
into a new browser context.

Use `docs &` to keep the guest shell available for network diagnostics.
There are up to 12 receive endpoints, each with a queue of up to eight
frames. When a queue fills, new frames for that endpoint are dropped
without consuming another endpoint's queue. The kernel reclaims that
storage on process exit. The isolated check drives Docs alongside `dig`
and `ping` and verifies that Docs serves traffic while another endpoint
is full. `KERNEL_DOCS_SHARED=1 make kernel-docs-check` verifies browser
edits while a foreground diagnostic is pending.

The actual [Docs server](../docs/) runs in ring 3 against the
[guest I/O backend](../../system/greenfield/io_greenfield.c) and an
[in-tree TCP implementation](../../system/greenfield/tcp_greenfield.c). It listens on
the configured guest address; if no address has been set, the built-in
QEMU Docs profile uses `10.0.2.15`. The QEMU forwarding and HTTP origin
remain host-loopback-only. QEMU attaches a modern-only virtio NIC
(`disable-legacy=on,mq=on,vectors=6`). The driver discovers it through ECAM,
maps the PCI BARs as uncached and non-executable, and assigns separate
MSI-X entries to configuration, RX, and TX. It enables up to two queue
pairs when the backend exposes them; QEMU user-mode networking exposes one.
The receive and transmit vectors can target different CPUs, which wake the
boot CPU for processing. The in-tree emulator and the explicit polling
fixture still use legacy virtio PCI. The 8259 PIC stays masked.
The driver batches up to eight packets per syscall, publishes each
descriptor batch once, and honors
the device's notification thresholds (`EVENT_IDX` when offered, split-ring
flags otherwise). The driver arms interrupts before checking for work
and sleeping; TX interrupts are needed only when waiting for space or a
DMA completion. The I/O loop waits without arming a timer when there is
no deadline. It uses the local APIC timer for deadlines and falls back to
millisecond polling if an interrupt is unavailable.
TCP uses a SipHash-keyed flow table with 48 connection records, eight
payload buffers, and a separate bounded TIME-WAIT cache. It uses keyed
initial sequences and stateless cookies beyond eight pending handshakes.
The receive path bounds out-of-order ranges and bytes. It negotiates
window scaling, timestamps/PAWS and SACK, and uses NewReno-style
recovery with RTT-based burst pacing. Link or NIC failure closes
affected flows and retries the listener without restarting Docs.
Inbound IPv6 TCP can use a SLAAC address; `tcpcheck` can open outbound
TCP connections to numeric IPv6 addresses directly or through an advertised
router. Other network tools still use IPv4. TCP lowers its segment size on matching
ICMPv4 Fragmentation Needed and ICMPv6 Packet Too Big messages. It does
not reassemble IP fragments, process IPv6 extension headers, or probe
back up to a larger MTU. The active listener (or a
diagnostic if there is no listener) can answer unicast ICMP Echo Requests,
rate-limited to one reply per 250 ms.

Run `make kernel-tcp-host-check kernel-tcp-fuzz` for ASan/UBSan protocol
checks and bounded in-process fuzzing. The host check also requires fast
retransmit and at least 80% of lossless goodput on a simulated 1 Mbit/s,
100 ms RTT path with 1% deterministic data loss, and at least 5 Mbit/s
with copy sends and 2.5 Mbit/s with loaned sends on a lossless 10 Mbit/s
path at the same RTT. Each of the 16 payload slots
has a 128 KiB copy-send buffer and TCP also caps the congestion window at
128 KiB.
For guests that need higher connection counts, `KERNEL_TCP_LARGE_POOLS=1`
enables 512 connection records, 256 payload slots, and 1,024 TIME_WAIT
entries. It uses 256 MiB in the standard QEMU profile. The payload pool
reserves about 68 MiB but commits pages only as slots are first used.
`make kernel-churn-check KERNEL_TCP_LARGE_POOLS=1 KERNEL_TIMEOUT=60`
checks 224 concurrent retained response payloads over isolated Ethernet.
`KERNEL_TCP_FUZZ_TIME`, `KERNEL_TCP_FUZZ_RUNS`, and `KERNEL_TCP_FUZZ_SEED`
control the time budget in seconds, input budget, and seed, respectively.
`make kernel-tcp-ipv6-check`
verifies IPv6-only HTTP, SLAAC renewal and expiry, and link-local and
routed outbound TCP on isolated QEMU Ethernet. These are development
checks, not a public-deployment certification.

Docs sends static assets and committed journal records from their original
buffers. The guest borrows large payloads for TCP retransmission until ACK
or cancellation and builds scatter/gather virtio descriptors for those
payloads. Batch submission returns without waiting for the device; a
loaned send completes only once neither TCP nor the NIC needs its buffer.
Keep that buffer unchanged until completion: another thread can still
write it. The VM rejects decommit and release while the NIC holds the loan.
On a TX timeout, the driver resets the device and the network command
exits with an error. Pages are not recycled if reset cannot be confirmed.
`make kernel-docs-check KERNEL_NET_TX_FAULT=1` exercises reset and reopen.
`make kernel-net-check KERNEL_NET_TX_FAULT=1 KERNEL_CPUS=4` checks unmap
rejection on another CPU and page reuse after reset.
Small sends and receive buffers still copy; loans do not imply the QEMU
host backend avoids copies.

`make kernel-network-check` uses an isolated Ethernet fixture. Its TCP
exchange drops the first SYN and first zero-window probe response, partially
acknowledges a segment, delivers reordered and duplicate data, and drops
a data segment to test fast retransmission. It also checks that a
damaged segment is discarded and that a valid reordered segment carrying
an older ACK still delivers its data without changing the send window.
The test checks the exact bytes received by both peers. TCP clamps MSS offers
and path-MTU fallback to a base floor of 536 bytes for IPv4 and 1220 for
IPv6, less the bytes occupied by TCP options. It backs off retransmissions,
probes a closed receive window when data is pending, and lets an unconfirmed
passive handshake expire after two seconds.
Duplicate SYNs do not accelerate the SYN-ACK retry timer. Docs and GND are
client-first: a confirmed connection consumes no payload buffer or application
slot until request data arrives. Inbound connections not accepted by the
application expire five seconds after handshake completion. If all records
are occupied, admission may replace the oldest confirmed connection that
has not sent data, after trying the closed-record policy below. The server
sends a reset when replacing an idle peer and attempts to notify idle peers
when their deadline expires. `awaiting_data`, `reclaimed_idle`,
`handshake_timeouts`, and `idle_timeouts` are exposed in Docs `/net-load`
and as corresponding `tcp*` fields in GND `/health`.
This is not a LAN-readiness or full TCP conformance test.
Once the application closes, TCP releases the payload buffer as soon as the
response has been acknowledged. It normally retains the connection record
for up to three seconds for peer teardown. If all records are occupied, a
valid new connection can replace the oldest inbound close that has no
pending data or ACK and whose local FIN was already acknowledged. It may
therefore no longer answer that old peer's late FIN. Established clients
and closes with unacknowledged data or a pending local FIN are not reclaimed
by this policy. `/net-load` (Docs) and `/health` (GND) count these reclaims
separately from admission refusals. The handshake and payload pools remain
finite; this is not protection against saturation of the NIC or those pools.
The same fixture verifies a non-default Docs address, DHCP renewal and
lease expiry, static-address conflict detection, DNS TCP fallback, ICMP
Echo, and MTU recovery with and without ICMP feedback.
Run `KERNEL_NET_LINK_CHECK=1 make kernel-docs-check` for the separate
QEMU link-down and link-up test.

To compare two guest images with mixed asset fetches, edits, a paused
reader, and journal replay:

```sh
node src/projects/kernel/tests/docs-network-bench.mjs BASELINE.bin CANDIDATE.bin 5
```

`KERNEL_NETWORK_BENCH_SCALE` increases the number of asset requests and
edits per boot. Setting `KERNEL_NETWORK_ADVERSE=1` adds QEMU link
buffering (4 ms flush interval) and four concurrent asset readers
alongside the editors and the paused reader. The test checks exact
asset and edit bytes and reports connection resets separately for that
profile. It is not a bandwidth-cap or flood test. Results include
mixed-load throughput, edit-to-peer p99, replay time, and guest DMA/interrupt
counters when available. The guest-only `/net-health` endpoint also reports
TCP connection and payload pool occupancy, capacity and high-water marks,
loss recovery, timer arms, queue publications, and device kicks.
`/net-load` separates connection-record exhaustion (`connection_full`) and
payload exhaustion (`payload_full`); `backlog_full` counts rejected inbound
SYNs at either the handshake limit or the record limit. Successful reclaims
are not refusals. GND exposes equivalent `tcp*` fields on `/health`.
Set `KERNEL_NET_EVENT_IDX=0` when running the benchmark or
`make kernel-docs-check` to exercise the flags-only fallback. The
benchmark measures CPU time with two quiet subscribers, uses a short
probe interval to account for the health checks' own TCP timer activity,
then verifies that the subscribers still exchange edits. Run with
guest-appropriate timeouts on an otherwise quiet host.

Set `KERNEL_NETWORK_TURNOVER=1` to exercise HTTP keep-alive turnover
without editors. It makes a single readiness request before timing and
reports graceful closes and the request stage of each connection reset.
For one trial per image, `KERNEL_NETWORK_TRACE`
can name a file prefix for guest NIC packet captures. These captures
cover the guest side of QEMU forwarding, not the host socket.

#### Ramped load and recovery

The host-side load check boots disposable, loopback-only QEMU guests. From
the repository root:

```sh
make kernel
node src/projects/kernel/tests/network-load-check.mjs docs build/kernel/x86_64/kernel.bin
make kernel KERNEL_GND=1
KERNEL_LOAD_GND_RAM=1 node src/projects/kernel/tests/network-load-check.mjs \
  gnd build/kernel/x86_64/gnd/kernel.bin build/gnd/gnd-compact.gnd
```

The GND profile expects the full compact snapshot, stages it read-only,
and disables the response cache. Omit `KERNEL_LOAD_GND_RAM=1` to load only
the index into RAM. Each connection mode gets a fresh guest, but all ramp
and recovery steps for that mode run without restarting it.

- Set `KERNEL_LOAD_MODE=keepalive|close|both`, `KERNEL_LOAD_RATES` (default
  `250,1000,3000,6000,10000` requests/s), and `KERNEL_LOAD_STAGE_MS`
  (default `1000`). The host caps in-flight requests and reports offers
  it did not send separately from socket errors. Latency starts at the
  scheduled offer; `serviceP99Ms` starts at actual submission.
- A separate healthy keep-alive client runs during each ramp step and
  during the fixed fault mix: a paused reader, an incomplete header, a
  complete request sent slowly, a truncated request, and invalid HTTP
  version/header cases. Docs also verifies exact edit delivery and replay.
  A paused host reader is not evidence that the guest saw a zero window.
- Set `KERNEL_LOAD_P99_MS` (default `20`) to choose the latency budget.
  Recovery requires all low-rate requests to succeed within that budget
  and TCP slot and payload-buffer occupancy to return near their initial
  counts. An overload plateau that misses the budget is an observation,
  not itself a test failure. A baseline miss, incorrect successful
  responses, fault-isolation failures, and failure to recover are test
  failures. Set `KERNEL_LOAD_RESULTS` to a new absolute JSON filename to
  retain the samples even when a check fails.

These are short host/QEMU user-network runs, not TCP conformance or
native NIC capacity tests. Use the isolated Ethernet fixture above to
attribute failures to the guest TCP path rather than QEMU forwarding.
In particular, libslirp 4.9.7's host-forward listener uses a backlog of
one, so a client reset with no matching SYN in the guest capture is
not evidence that the guest reset the connection.

`make kernel-churn-check KERNEL_TIMEOUT=45` runs a smaller Docs experiment
directly on the private Ethernet fixture, without QEMU's TCP proxy.
It samples live guest TCP occupancy from an established connection,
measures when payload buffers and connection records become available
after close, then compares rates of 25, 100, and 250 connections/s with
normal closes, response ACKs held for 150 ms, and server FINs acknowledged
without sending a peer FIN. It counts refusals, validates responses, and
checks that the same established probe keeps replying and the guest
returns to baseline occupancy after each run. Teardown times are upper
bounds at the next successful gauge sample, not kernel trace timestamps.
It fills the record table with confirmed peers that send no request and
verifies that they leave payload storage available, that a new request and
an existing idle connection can both get served, and that idle records
expire. It also checks the retry and expiration of an unconfirmed handshake.
Under record pressure it checks that a new well-behaved client gets a
response, and that a connection whose local FIN is unacknowledged can
still close normally.
It also runs the forwarded Docs test's three-asset mix at 250 new
connections/s for a comparison with larger responses.
`KERNEL_CHURN_LOAD=1 make kernel-churn-check KERNEL_TIMEOUT=45` runs only
the direct Ethernet load gate: it requires all 1,800 new connections
offered at 600/s to complete with byte-matched responses and a healthy
client p99 of at most 20 ms.
`make emu-churn-check` runs the same correctness scenarios via the
[emulator's UDP backend](../emu/README.md#loopback-pci-networking)
at 25 and 100 connections/s, with the asset mix at 100. The emulator
uses an opt-in host-paced clock to exercise guest timers during idle
waits. Timings and saturation points are diagnostic, not comparable
capacity figures between engines.
Set `KERNEL_CHURN_RESULTS` to a new absolute JSON filename to retain the
results.

For an A/B admission test, run the same check with
`KERNEL_TCP_CLOSE_RESERVE=1`. This opt-in build adds eight TX-only
buffers of 1,460 bytes each (about 12 KiB). Only when the full payload
pool would reject an incoming connection does it move a small,
copied response tail from a connection the application has already closed.
It preserves retransmission, ACK and deadline state and does not move
live connections, tails larger than one MSS, or DMA loans. It makes no
assumptions about client IPs. The check holds seven closing responses
open while trying twelve fast asset requests from the same IP, verifies
the exact retransmitted tail after a partial ACK, and checks reclamation.
It also fills the reserve and verifies that a fresh client gets through
again after one retained close finishes.
`/net-load` (Docs) and `/health` (GND) report the size, total moves and
current occupancy. The reserve is bounded; a full reserve, slow live
connections, larger unacknowledged responses, or a full connection table can still
prevent admission. The default build retains the original policy.

**Use disposable documents only.** Guest Docs defaults to HTTP/WS, has no
authentication, and sync only orders writes to a process-local RAM journal.
Edits do not survive a server exit or guest restart. Do not expose this port
to other hosts. Use a fresh browser profile or port after restarting if an
old tab still has an offline outbox for the same origin.

#### Experimental guest HTTPS/WSS

The opt-in Multiboot Docs profile terminates TLS 1.3 inside the guest using
the same in-tree TLS code as native Docs. QEMU forwards TCP on host
loopback; no HTTPS proxy is involved. Run the test with disposable
credentials and a locally trusted certificate:

```sh
make kernel-docs-tls-check KERNEL_TIMEOUT=45
```

For an interactive run, follow the
[Docs certificate format and generation instructions](../docs/todo.md#try-https-locally)
and store the resulting raw image in a private directory outside the
repository. From the repository root, substituting your private paths:

```sh
node src/projects/kernel/tests/docs-tls-disk.mjs CHAIN.der KEY.der /private/path/docs-tls.raw
make kernel-run KERNEL_DOCS_TLS=1 KERNEL_NETWORK=docs \
  KERNEL_DOCS_CREDENTIALS=/private/path/docs-tls.raw
```

Run `docs --tls &` in the guest, or `docs PORT --tls &` if you changed the
forwarded port. Use a client that trusts the certificate and verifies
`127.0.0.1`. The credential image contains a plaintext private key, is
created with owner-only permissions, and is attached as a read-only
virtio-blk device. It is not embedded in the kernel. TLS startup fails
without readable credentials or access to kernel randomness; there is
no plaintext fallback for `docs --tls`. QEMU is part of the trust boundary.

This profile does not add authentication, durable guest storage, or a
physical NIC driver. It is a QEMU loopback development profile, not a
public deployment configuration. Treat snapshots and dumps of the
running guest as sensitive too.

Run `make kernel-docs-https-bench` to measure the HTTPS rate ramp with a
temporary, locally trusted certificate. It compares a prewarmed
keep-alive pool (four sockets by default, configurable via
`KERNEL_LOAD_WARM_SOCKETS`) with a full handshake per request. A separate
warmed probe measures how load affects an established connection.
The benchmark disables client TLS session caching and verifies response
bytes. It reports client handshake latency separately from the guest's
mean server-flight and certificate-signing time. `KERNEL_LOAD_DOCS_EMPTY=1`
substitutes an empty 404 response for the normal HTML/JS/Wasm mix;
use `KERNEL_LOAD_RAMP_ONLY=1` for the corresponding plaintext control.
The usual `KERNEL_LOAD_RATES`, `KERNEL_LOAD_LOW_RATE`,
`KERNEL_LOAD_STAGE_MS`, `KERNEL_LOAD_P99_MS`, and `KERNEL_LOAD_RESULTS`
options apply. Baseline or recovery misses are reported even when the
benchmark is intentionally run beyond its latency budget.

Add `KERNEL_DOCS_AES=1` to the guest TLS check or benchmark for an
opt-in AES-128-GCM build using AES-NI for AES rounds and PCLMULQDQ
for GHASH. It also requires SSSE3, SSE2 and FXSAVE. The kernel saves
and restores the guest's x87/XMM/MXCSR state per address space on
switches, starts new address spaces with clean state, and still does
not use SIMD in kernel code. The AES build does not enable AVX or
change RSA signing or TCP. The TLS check also exercises XMM state
while a second task runs.

## Read-only GND guest

`make kernel-gnd-run` builds a separate Multiboot image with GND in place
of Docs and forwards GND only on host loopback. This profile optimizes
the shell for size and strips symbols from the embedded GND executable.
The profile includes a modern-only QEMU virtio block device configured
with two request queues, each with its own MSI-X completion. Requests
remain synchronous and read-only; the driver waits for both the used
descriptor and its interrupt. It exposes bounded 64-bit offset reads only to
the GND program. DMA targets belong to the kernel; failed transfers stop
the driver and leave those buffers reserved. This is a QEMU path, not
an NVMe or physical SSD driver. The optional `gnd PORT --ap` mode uses
native shared-address-space executor threads for batched index searches;
the boot CPU handles HTTP, disk
I/O, and response rendering. The compact GND snapshot also supports
`gnd PORT --ram`, which loads all record bodies before listening and
serves without request-time block I/O.

See the [GND guest instructions](../gnd/README.md#run-in-greenfield) for
launch commands, sample and full-snapshot checks, and benchmark limits.

## Experimental multicore

Greenfield can bring up to 16 logical CPUs online in xAPIC or x2APIC mode.
It uses x2APIC when advertised by the processor or already enabled by firmware.
The Multiboot VM path gets the count from fw_cfg and assumes consecutive APIC IDs.
UEFI takes enabled APIC IDs from the ACPI MADT and reserves a low-memory page
for startup before leaving boot services. If no suitable page is available,
the kernel logs the reason and continues on the boot CPU. Legacy I/O APIC and
MSI routes still require a destination APIC ID below 255; high APIC IDs can
receive IPIs and timer interrupts, but unrestricted device routing requires
interrupt remapping. MADT entries marked only Online Capable are not started;
Greenfield does not implement CPU hotplug.

Device vectors are allocated per CPU from `0x30..0xef`. The shared PCI
interrupt code validates and maps MSI-X tables and pending-bit arrays,
masks routes on teardown, and supports MSI-only devices such as older xHCI
controllers. QEMU xHCI uses MSI-X by default; `KERNEL_XHCI_MSIX=off` tests
the MSI fallback. Device interrupt targets still require APIC IDs below
255 until interrupt remapping is available.

`make kernel-run KERNEL_CPUS=16 KERNEL_THREADS=2` models eight cores with two
threads each; add `KERNEL_BOOT=uefi` to use OVMF. The default remains one logical
CPU. Use the same options with `make kernel-check` to verify startup and shell
operation. The kernel reports success after every online secondary CPU boots
on its own guarded stacks and completes two interrupt-driven kernel jobs.
Each CPU has its own GDT, TSS, IDT, and GS-based CPU state. Secondary CPUs
halt between jobs. `cpuinfo` reports online CPUs, physical cores and threads
per core when CPUID describes the topology, and online hardware APIC IDs.
It also reports cumulative big kernel lock acquisitions, contended acquisitions,
spin iterations and elapsed guest TSC wait ticks per CPU. Waiters use shared
reads while the lock is held and retry the atomic acquisition when it looks
free; they still service pending TLB invalidations. Wait ticks start at the
first failed acquisition and include interrupt and scheduling delays, not
lock hold time. `cpuinfo` also counts mismatched futex waits, empty-bucket
wakes, wake calls that made a worker runnable, and AP parks without the BKL.
AP `renewals` count continued execution
of the same worker, `switches` count local preemptions that selected a
different worker, and `stops` count interrupt-driven teardown stops. Compare
counter deltas around the workload; spin counts are not directly comparable
to builds that issued a locked atomic operation per spin.
The UEFI `kernel-check` verifies the advertised CR4 protections on each QEMU CPU.

Native workers share their process's page tables and have independent
8 MiB stacks with unmapped guard space. Stacks are committed when a
worker starts; each process has at most `BOOT_MAX_CPUS` (16) worker slots.
`BOOT_THREAD_START` accepts a
specific logical CPU or lets the kernel choose. Per-CPU FIFO queues, LAPIC
quanta, and IPIs schedule these workers. `BOOT_WAIT32`, `BOOT_WAKE_ONE`,
and `BOOT_WAKE_ALL` use a futex table keyed by address space and address.
Exit detaches every worker before freeing its pages. Active CPUs reload CR3
on shootdown and acknowledge before decommitted pages can be reused.
Native worker reservations take the address space's reservation lock
without the big kernel lock. Valid native-worker CPU-ID and clock-scale
queries also bypass it. On fixed ELF, initial-stack and argument mappings,
`BOOT_WAIT32` with a mismatched word and `BOOT_WAKE_ONE`/`BOOT_WAKE_ALL`
that don't need to wake legacy scheduler tasks can avoid the big kernel
lock. Native workers on APs can also park on fixed mappings and resume
directly from their AP runqueue using the per-bucket and per-CPU locks.
Native heap commit, decommit and release can also bypass the BKL in
processes without network, block or shared-query capabilities. Guarded
copies take the same address-space mapping lock, and TLB acknowledgement
tickets prevent an earlier flush from satisfying a later request. The
comparison switch is `KERNEL_VM_BKL=1`.
On an AP without pending legacy dispatch, local network service or process
teardown, native preemption uses only that CPU's runqueue lock. With no
other runnable worker it just renews the quantum; otherwise it switches
workers in FIFO order. CPU 0 scheduling, those AP slow paths, legacy
futex wakes, and futexes on mutable mappings still use the coarse lock.
When the process is stopping, an AP can detach its current worker from
the VM and acknowledge the stop without taking the BKL. Process-level
cleanup still takes the BKL.

An application with network access can claim an available modern virtio
RX/TX pair with `BOOT_NET_QUEUE` from a pinned thread. The queue's MSI-X
vectors move to that CPU, its TX submissions select that pair, and frames
for endpoints it binds are delivered to that event loop. AP-local queue
interrupts service pinned waiters without a boot-CPU IPI. RX dispatch also
makes a remote AP waiter runnable before sending it an IPI, even if that
worker does not own a hardware queue. If an AP receive poll leaves RX
descriptors pending, it rearms interrupts and schedules another bounded
poll immediately instead of waiting for the 50 ms link/config fallback.
`make kernel-net-ap-check` exercises three pinned endpoints on a single
VirtIO RX queue over an isolated Ethernet stream. It reports reply
latency, direct handoffs, and immediate repolls.
An AP receiving an RX wake can let one newly ready thread go ahead of
the FIFO. Another ordinary dispatch must run before the queue grants
another preference. `cpuinfo` reports receive wake sample counts, total
and maximum wait ticks. Use `KERNEL_NET_AP_COMPETE=1` with
`kernel-net-ap-check` and `KERNEL_NET_WAKE_FIFO=1` for the FIFO comparison.

`BOOT_NET_BIND_SHARED` lets a pinned thread join a TCP listener at a port
with a fixed CPU mask. All workers must be in the same process, at most
one per CPU, and use the same mask. The port is reserved on the first join
but TCP ingress starts only when the full group has joined. The kernel
hashes the IPv4 or IPv6 flow tuple, including the original tuple from
quoted ICMP errors, to route each packet to exactly one worker. A worker
can rejoin idempotently; removing or resizing the group requires process
teardown. This is software steering under the BKL, not hardware RSS.
`make kernel-net-flow-check` tests one, two and four HTTP fixture workers
on the same port. GND can opt in with `--loops=N`; Docs and the shell
retain their boot-CPU network loops.

`make kernel-smp-check KERNEL_TIMEOUT=60` runs the guest `bench_parallel`
and `bench_stream` binaries, a faulting worker, and the shared VM/TLB stress
probe on one and four vCPUs. It measures mismatched waits and empty wakes
separately from futex round trips between pairs of secondary CPUs. These
results are in guest TSC ticks, not application throughput. It also checks
that lone AP workers renew their quanta and competing workers alternate
on the same AP with no BKL acquisitions during the probe. The four-vCPU
run repeatedly exits a process while workers are running on the other
three CPUs. On a Linux host
with KVM access, add `KERNEL_SMP_ACCEL=kvm KERNEL_CPUS=16 KERNEL_THREADS=2`
to include eight single-threaded cores and eight cores with two threads each.

On SMP guests the suite also runs `smpprobe stress` and
`smpprobe stress fault`. These combine a hot futex, spurious wakes, workers
competing on the same AP, and TLB shootdowns during decommit/recommit.
The first exits with live workers; the second faults a worker and expects
an isolated user exception. The host checks both outcomes and that all pages
are reclaimed. `KERNEL_SMP_STRESS=24` runs 24 pairs per SMP topology;
the default is one pair, `0` disables the mixed cases, and `64` is the maximum.
`KERNEL_MEMORY_ABOVE_16G=1 make
kernel-memory-check` checks the larger physical limit with 17 GiB of guest
RAM.

The PIT is used only to calibrate the TSC at boot. Each CPU uses a TSC-deadline
timer when available, otherwise calibrates its local APIC one-shot timer against
the TSC. Runtime idle deadlines, scheduling quanta, and AP query watchdogs share
this timer interface. Multiboot retains its nominal 1 GHz virtual TSC scale for
scheduling; UEFI uses the measured scale. Each CPU enables SMEP, SMAP, and UMIP
when supported; syscalls copy through fault-checked kernel buffers instead of
operating on user pointers directly.

All boot profiles require usable entropy at boot. The kernel seeds its ChaCha20
generator from RDSEED (falling back to RDRAND) and mixes in the UEFI RNG protocol's
output when available. It stops booting if neither source succeeds. Userland
gets random bytes through `BOOT_RANDOM`; it runs under the big kernel lock
and rekeys the shared ChaCha20 state on every block without reseeding from
hardware at runtime. Boot rejects equal-word entropy samples and any
all-ones RDRAND word. The default QEMU CPU enables RDRAND and exposes SMEP,
SMAP, and UMIP.

`probe` and the AP-enabled file tools can run on a secondary CPU while
the boot CPU waits without servicing jobs. This gives the command exclusive
access to the allocator, console, and RAM files. If a local background job is
live or no AP is idle, the foreground command runs on the boot CPU instead.
Compute-only AP jobs and native threads can run concurrently; background
network jobs cannot access RAM files.
`probe` prints a Greenfield logical CPU ID, not a hardware APIC ID. Running it
repeatedly shows the placement. Init, the shell, the default network loops, and
shutdown stay on the boot CPU. The catalog's `IMAGE_AP` flag opts a command
into secondary placement. With one CPU, all commands run locally.

The shell keeps one synchronous foreground command and up to eight
background jobs. `cpuburn 3000 &` or `docs &` starts a job and prints its
ID. `jobs` lists outstanding jobs in launch order. `wait` collects the
oldest; `wait ID` collects a particular job. Completed jobs release
their address spaces but keep a record until collected. `cpuburn` takes
milliseconds on the guest TSC (up to 5000) and exits with `10 + CPU ID`.

The shell still uses a boot-CPU FIFO for foreground commands and local
background jobs. A one-shot local
timer rotates runnable userspace tasks and checks blocked tasks while
another task is running. Console, network, and job waits block only
the caller. When no task is runnable, the kernel waits for an interrupt
or the next deadline. Kernel code is not preempted.

When an AP is available, `cpuburn` can run pinned there; otherwise it
shares the boot CPU. Its syscalls are restricted to CPU ID and exit.
An exiting AP switches to the kernel page tables before publishing
completion, and waiting for an AP does not stop runnable tasks on the
boot CPU. Docs and network diagnostics stay on the boot CPU. There is
no migration, general AP run queue, or shared-address-space scheduling.

`make kernel-docs-check KERNEL_DOCS_LOAD=1` also exercises two browser
edits while a background load runs. Run it with `KERNEL_CPUS=1` to exercise
preemption and with `KERNEL_CPUS=2` to exercise pinned concurrency.
Combine `KERNEL_DOCS_SHARED=1` with `KERNEL_DOCS_LOAD=1` to run background
Docs alongside two CPU jobs and a foreground ping.

### Measuring scheduler policies

`make kernel-schedbench` builds the normal Multiboot kernel and a separate
`KERNEL_AP_READY=1` candidate. The candidate lets an idle AP take the oldest
AP-eligible background job in the boot CPU's runnable queue before that
job starts. The boot CPU remains free to start it locally; live tasks
never migrate. The normal build retains its launch-time placement policy.

The harness runs eight checksum-verified `schedbench` jobs with equal or
uneven sizes, as well as an uneven wave with foreground CPU work and
short interactive shell probes. Each wave does the same total background
work. It alternates policies on each engine at 1, 2, 4 and 8 vCPUs and at
8 vCPUs with two virtual threads per core. This tests the eight available
background slots; virtual SMT topology does not reproduce physical SMT.
The interactive command can also be tried by hand:

```text
schedbench part 8000000 42 &
wait 1
schedbench result 1
```

Use the job ID printed by the shell. Results contain logical CPU,
whether the job moved before starting, queued/assigned/start/end guest
TSC timestamps, and a checksum. The last eight sample slots are indexed
by job ID modulo eight; these are diagnostics, not a persistent job log.

Set `SCHEDBENCH_RUNS` (default 3 QEMU pairs per cell), `SCHEDBENCH_WORK` (iterations
per equal-sized job), `SCHEDBENCH_ENGINE=emu|qemu|both`, or
`SCHEDBENCH_RESULTS=/absolute/new-file.json` for raw data. QEMU defaults
to multi-threaded TCG; set `SCHEDBENCH_ACCEL=kvm` on a suitable x86-64
Linux host. QEMU reports host wave throughput from the first submission
through the final wait, including shell submission overhead. Interactive
wall timings cover only probes that started while background work was
outstanding. The serially scheduled emulator runs one deterministic pair
per cell plus a targeted AP handoff check. Its virtual ticks are useful
for placement comparisons, not host multicore speedup.
Queue latency starts after ELF loading. Estimated idle/queued time uses
benchmark dispatch and worker-end timestamps; it does not sample hardware
idle residency or include kernel exit time. Each job placed on an AP
implies one dispatch IPI and one completion IPI; the report excludes
other interrupts. Use more repetitions before treating the tail estimates
as stable.
