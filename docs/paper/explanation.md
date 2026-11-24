# Greenfield: kernel, runtime, IPv4 stack, and Docs

This document describes the Greenfield implementation and recorded measurements
as of 19 November 2026. A design rule, an implementation, and a measured
result are different things: a feature described in a specification is not
necessarily available on every target, and a result from a QEMU guest does not
establish performance on physical x86-64 hardware. KiB, MiB, and GiB use
powers of 1024. File sizes, address-space reservations, committed memory, and
resident memory are reported separately where the data allow it.
See [Failure modes and recovery](#9-failure-modes-and-recovery) for the
failure behavior across the kernel, network stack, and Docs.

## 1. System structure

Greenfield includes an application runtime, a kernel, a guest network stack,
and a collaborative Markdown application named Docs. They are separate
components rather than parts of one executable:

| Component | Where it runs | Responsibility |
| --- | --- | --- |
| [Greenfield kernel](../../src/projects/kernel/) | Privileged x86-64 mode in the tested QEMU configurations | Boot, page allocation and mapping, isolated user address spaces, system calls, interrupts, restricted scheduling, and device access. |
| [Shared runtime](../../src/shared/) | In the address space of each application that uses it | Allocation by lifetime, fork/join and streaming computation on supported hosts, and a completion-based I/O interface. |
| [Guest IPv4 implementation](../../src/system/greenfield/net_greenfield.c) and [TCP implementation](../../src/system/greenfield/tcp_greenfield.c) | In the guest user process that uses the network | Packet parsing, routing through a local subnet or default gateway, and transport state. The kernel supplies bounded access to Ethernet frames. |
| [Docs](../../src/projects/docs/) | One native server process plus code in each browser tab | Serve the editor, validate and distribute edits, and maintain an operation journal. |

Most native application and runtime code is freestanding C11. Startup code,
register saves, memory primitives, and hardware entry points also use
assembly and compiler extensions. The build supplies its own entry points and
does not link the conventional C runtime into the kernel or guest applications.
That is not a claim that the system needs no external software: the build
needs compiler and linker tools, the emulated system uses QEMU and firmware,
and Docs requires a browser. On macOS, the native builds use `dyld`; having no
explicit dynamic-library imports does not mean that no system libraries are
mapped into the process.

The same Docs server can be built for macOS, Linux, and the Greenfield guest.
It uses different platform I/O backends in those builds. A native Linux
executable is not a Greenfield guest executable: the operating systems expose
different startup and syscall interfaces. The runtime's parallel executor is
also distinct from the kernel scheduler. Docs uses one event loop, not that
executor and not one thread per connection.

## 2. Kernel and guest userland

### Boot and hardware boundary

The [kernel build](../../src/projects/kernel/Makefile) has two x86-64 boot
paths. The default **Multiboot** profile uses QEMU direct boot. A short
[assembly entry](../../src/projects/kernel/entry.S) starts in 32-bit protected
mode, installs a temporary identity mapping, and enters 64-bit long mode.
The kernel reads the Multiboot memory map and installs its own page tables.
This is the profile used for the network, multicore, and boot timing tests.
The default test machine is QEMU `q35` with TCG emulation, 64 MiB of guest
RAM, and one vCPU; up to four vCPUs can be requested.

The **UEFI** profile uses a separate, in-tree
[EFI application](../../src/system/uefi/loader.c). Clang and `lld-link`
build an unsigned x64 `BOOTX64.EFI` containing the kernel ELF. The loader
validates its loadable segments, requests memory at a fixed 32 MiB physical
address, loads the image, and transfers control after `ExitBootServices`.
It passes the firmware memory map, ACPI root pointer, and Graphics Output
Protocol (GOP) framebuffer description. The profile uses 128 MiB of guest
RAM, but the kernel allocator still draws from conventional memory below
64 MiB. The fixed kernel load address and bounded framebuffer aperture are
limits of this implementation.

The [framebuffer console](../../src/projects/kernel/framebuffer.c) draws
text in the already configured GOP mode. It is not a GPU driver and does
not perform mode setting or acceleration. Its small bitmap font uses the
same shapes for upper- and lowercase letters; that does not change the
input bytes or shell command matching. The console starts before the kernel
validates the handed-off memory map and ACPI tables. Once GOP is usable,
the EFI loader can also draw handoff errors without calling firmware
console services. A QEMU test captures the rendered output of an injected
memory-map failure.

The [ACPI parser](../../src/projects/kernel/acpi.c) validates the root,
processor and interrupt-controller descriptions (MADT), and a PCIe
configuration-space range (MCFG). The kernel maps one segment-zero PCIe
ECAM range and uses [PCI configuration access](../../src/projects/kernel/pci.c)
to find xHCI. Before enabling the tested controller's bus mastering, it
checks the device's memory BAR and the alignment and extent of its static
DMA buffers. This is not IOMMU isolation. The [USB driver](../../src/projects/kernel/drivers/xhci.c)
supports the QEMU xHCI controller and one directly attached HID boot
keyboard. A completion interrupt wakes a shell waiting for input; COM1
serial input is also available in QEMU. The UEFI profile reports ACPI
topology but currently runs only the boot CPU and is launched offline.
Physical xHCI controllers are not enabled, and there is no validated
physical NIC or SSD path.

### Address spaces and the syscall boundary

The [kernel](../../src/projects/kernel/kernel.c) keeps physical-page state
and clears a page before handing it to a new owner. Its supervisor map uses
2 MiB pages for fully usable, aligned RAM ranges and 4 KiB pages where finer
permissions or holes are required. The Multiboot allocator starts after the
loaded image; the UEFI allocator uses eligible firmware memory at or above
2 MiB. Both are bounded to the low 64 MiB. RAM ranges marked reserved by the
firmware are not ordinary allocator input.

Each user program has its own page tables, private non-executable stack,
and unmapped guard pages. The [guest ELF loader](../../src/projects/kernel/elf.c)
accepts a bounded subset of static x86-64 ELF64: page-aligned,
nonoverlapping load segments, a file-backed executable entry point, and
no segment that is both writable and executable. It copies file-backed bytes into
freshly allocated pages and leaves the remaining segment bytes zero.
The user image occupies a window of at most 1 MiB starting at virtual
address 1 GiB. The implemented user stack is 64 KiB. There is a separate
64 MiB virtual-memory window for reservations, with up to eight
reservations per address space. Reserving a range does not allocate all
its physical backing: explicit commit, decommit, and release operations
act on 64 KiB units; the kernel implements backing with 4 KiB pages.

Ring 3 is the unprivileged x86-64 execution level. A user program enters
ring 0 with `SYSCALL`. The assembly entry selects a CPU-local stack, saves
the user context needed by the syscall path, and returns with `IRETQ`.
The [boot ABI](../../src/shared/kernel_boot.h) is project-specific and
experimental; it is not the Linux syscall ABI or a POSIX compatibility
layer. Kernel paths validate ranges in user mappings before reading or
writing user buffers. Programs receive a read-only argument block, and
boot-catalog entries designate which images can use particular facilities,
such as raw Ethernet or shutdown.

The first user program is [init](../../src/system/init/init.c), which starts
the [shell](../../src/userland/shell/shell.c). Commands such as
`ls`, `echo`, `cat`, `touch`, and `rm` are separate ELF images registered in
the [boot catalog](../../src/projects/kernel/programs.inc). The shell
supports bounded arguments, quoting, and `>` output redirection. The
[guest RAM filesystem](../../src/projects/kernel/ramfs.c) is flat and
volatile, with 16 file slots and a 1 KiB payload limit per slot. The kernel
does not load programs from it. It is separate from Docs' larger RAM journal.

### Scheduling and idle

In Multiboot, the boot CPU discovers the configured CPU count from QEMU,
starts secondary CPUs with local APIC startup interrupts, and verifies
interrupt delivery with test work. Each online CPU has separate kernel
entry and exception stacks, descriptor state, and a CPU-local pointer.
The shell normally waits for a foreground command to exit. Commands
authorized by the catalog, including the file tools and `probe`, can be
dispatched to a secondary CPU. A returning secondary leaves the child's
address space before publishing completion; the parent can then reclaim
the pages.

There is one background slot, currently restricted to a CPU-load probe
with a minimal syscall set. With only one online CPU, a one-shot local
timer rotates runnable foreground and background user contexts. If the
foreground waits on input, network work, or the background job itself,
the background can run in its place. With a secondary available, the
background job can be pinned there. Init, the shell, networking, and
shutdown are boot-CPU work. Kernel code is not preempted by this scheduler.
There is no general shared-address-space thread scheduler, migration,
or general multi-job run queue. Unhandled CPU exceptions terminate the
test guest rather than being handled by a general process-fault service.

An idle shell does not repeatedly read the UART. It halts until an input
interrupt, or allows a runnable local background job to execute. The
network path can wake on device interrupts and a one-shot deadline timer.
Unlike the native runtime builds, the kernel build does not provide
initialized stack canaries. Ring separation and buffer checks are
implemented mechanisms, not a claim of production isolation.

## 3. Memory model

The [memory specification](../memory.md) organizes allocation around
ownership and lifetime. Instead of asking a global allocator for a
pointer that any caller can free, a caller supplies the allocator and
states, through the choice of allocator, when the allocation can be
reclaimed. In the [C interface](../../src/shared/memory.h), the three
general allocation mechanisms are:

| Allocator | Reclamation rule | Main metadata |
| --- | --- | --- |
| Arena | Rewind to a mark, reset a group, or destroy the arena. There is no individual arena free. | A 64-byte arena header contains the allocation cursor, committed and reserved extents, limit, peak information, and an optional recovery context. |
| Pool | Release a fixed-size slot with its index and generation. | A separate generation array validates a handle. The generation changes when a slot is reused; slots that would exhaust the usable generation range are retired. |
| Heap | Release or resize an individual block with its exact requested size. | Small size classes have separate allocation records; large blocks have a separate address-and-size registry. |

An arena reserves a contiguous virtual range with an uncommitted guard
granule at the end. Allocation aligns the current cursor, checks size
arithmetic and the arena limit, and commits more pages when necessary.
The runtime granule is 64 KiB; the current growth policy can use 2 MiB
steps after the initially small committed region. `new` and `new_array`
request zeroed storage; the raw allocation interface does not promise to
clear reused arena bytes. Marks and resets reclaim regions by convention:
old pointers into the reclaimed part must not be used. The runtime may
retain committed memory based on recent peak use rather than decommitting
on every reset. Thus a logical reset is not necessarily a change in
resident memory.

On the supported host backends, an arena reservation can be much larger
than its committed extent. A thread context (`Ctx`) has up to two lazily
created scratch arenas, each configured to reserve 16 GiB where the
backend can supply it. A temporary allocation is rewound at the end of
its scope. The second scratch arena lets a function avoid rewinding
the same arena in which its caller wants to keep the result. These are
virtual-address reservations, not per-thread 16 GiB RAM allocations.
The native heap similarly reserves large address ranges: for example,
the minimum class-span setting reserves 52 times 4 GiB, or 208 GiB,
for size-class payload ranges, plus metadata and guards. The small-block
cutoff is 256 KiB. Small block validation uses a 16-bit code per created
slot; reserved metadata and committed metadata are different quantities.

These reservation sizes are not a promise of availability on every
backend. The guest has a much smaller VM window and cannot run a routine
that assumes it can reserve a full host-sized scratch arena or heap.
Guest Docs uses an explicitly sized arena within that window rather than
the full native allocation profile.

Allocator operations have one owning thread at a time; the allocators
do not make concurrent mutation safe. The threading design uses
read-only inputs, exclusively owned outputs, or an explicit transfer
between stages. A checked handle or sized free helps detect some
incorrect releases. It does not prevent arbitrary access through an
invalidated C pointer, a buffer overrun within mapped memory, or a race
caused by violating the ownership rules.

The [allocation failure path](../memory.md#failure) also distinguishes
creation failure from allocation inside an existing allocator. For
example, `arena_create` can return null on failure to obtain its mapping.
An allocation exceeding the arena's configured budget then stops the
operation through an installed recovery point, or terminates the
process if none is installed. Recovery is an explicit nonlocal transfer:
assembly saves and restores a defined set of machine registers, and the
owning scope is responsible for restoring scratch marks and handling
resources other than arena memory. It does not unwind arbitrary C frames
or make host overcommit failures recoverable.

## 4. Threading and the completion interface

The [threading model](../threading.md) separates compute concurrency
from I/O concurrency. Compute work is expressed as finite parallel
regions; an I/O owner submits bounded operations and collects completions.
Neither mechanism implies that a server needs to spawn threads for its
connections.

### Compute parallelism

The [host executor](../../src/shared/threading.c) starts OS workers when
needed. Width is the total number of participants, including the caller;
the shared runtime limit is 256, not the kernel's four-vCPU test limit.
Workers scan a 64-slot board of published jobs. The publisher marks a
slot as draining before reusing it and waits for helper references to
leave; this is what lets a job descriptor be local to a synchronous
call without leaving a pointer that outlives that call. Idle workers
spin briefly, then use an epoch word and OS wait/wake primitives. The
Linux backends use `clone3` and private futexes. The macOS AArch64 backend
uses private Darwin thread and wait interfaces, so operation on a tested OS
version is not a compatibility guarantee across macOS releases.

`par_for` divides an index interval into ranges. Workers claim ranges
with an atomic counter and the caller also helps. An explicit grain
sets the nominal range length; automatic grain is approximately the item
count divided by eight times the width, with a minimum of one. A small
workload, one participant, or no available board slot can take a serial
path. The call waits before releasing its descriptor. If a body reports
failure, already claimed work may finish, so callers cannot assume the
pattern of side effects on a failing run is the same at different widths.

`par_stream` is a bounded ordered pipeline. A caller-owned source
produces items, a map stage can process them in parallel, and the sink
consumes completed items in input order. The window limits how many items
can be in flight; it defaults to four times the effective width and is
capped at 1,024. Each slot has an item arena and a completion flag. The
worker publishes completion with a release store; the sink uses an
acquire load before reading the result. A slow item at the head can delay
delivery of later completed items. Cleanup runs before a slot arena is
reset, including when a result must be discarded during shutdown of the
stream. Window one maps inline rather than handing the item to a helper.
The bound on item count does not itself specify the total number of bytes:
item-arena limits and other caller-held resources also matter.

These APIs are implemented on the native host runtime. The current guest
Docs build does not use this executor; the kernel's CPUs and scheduling
features should not be read as a guest implementation of the full host
thread API.

### I/O ownership

An [I/O operation](../../src/shared/io.h) carries a handle, buffer, length,
operation kind, result, and status. An `Io` instance has one owner.
Submission can fail when its queue is full; a pending operation and its
buffer cannot be reused until completion is delivered. A successful
read or send may transfer less than requested. Cancellation has its own
reserved slot; after cancelling a target, the caller retains the target
storage until both completions are delivered. A timed wait uses an
absolute monotonic deadline. A completion need not mean that a remote
application received data or that a durable device flushed it; those
guarantees depend on the operation and backend.

The native Docs backends use `epoll` on Linux and `kqueue` on macOS to
drive nonblocking sockets. Positional regular-file operations can
execute synchronously in those backends even though the application
receives a completion. In the guest, the
[I/O backend](../../src/system/greenfield/io_greenfield.c) advances an internal queue
with the userspace TCP implementation and provides a volatile file-like
backend for the journal. There is no implied equivalence between a guest
`IO_SYNC` and a physical disk flush.

## 5. IPv4, TCP, and packet ownership

### Network configuration and packet path

The tested network device is a QEMU transitional virtio-net PCI NIC,
with split virtqueues. The [kernel driver](../../src/projects/kernel/drivers/virtio_net.c)
owns descriptors, notification registers, and memory used directly by the
device. Guest programs authorized by the boot catalog can send and
receive Ethernet frames, not program PCI registers or supply device
descriptors. The outbound network-tools profile uses QEMU user-mode
networking without port forwarding. The Docs profile uses restricted
QEMU networking and a host-loopback TCP forward to the guest address
`10.0.2.15`; the browser is on the host. A physical Ethernet switch or
WAN is not part of this test setup.

The network-tools runtime uses ARP to resolve the local next hop.
It accepts a subnet and a default gateway from DHCP and can send
datagrams, ICMP echo requests, and TCP traffic. The
[DHCP client](../../src/userland/dhcp/dhcp.c) requests and installs an
IPv4 lease, subnet mask, router, and DNS server when provided. It is a
client only, with no background renewal. The
[DNS client](../../src/system/greenfield/dns_greenfield.c) resolves IPv4 A records
over UDP and follows bounded alias chains; it is not a general resolver
with TCP fallback, DNSSEC, or IPv6 support. `ping`, `traceroute`, and
`netcat` are bounded diagnostic programs, not POSIX clones. The Docs
listener uses the QEMU profile's fixed address rather than acquiring a
lease.

The stack validates frame and packet lengths before parsing, checks the
IPv4 header and TCP checksums, and bounds its queues and connection
tables. The TCP receive path handles unfragmented IPv4 with the basic
20-byte IP header. A later out-of-order segment does not advance the
receive cursor; data sent ahead of a gap need to be retransmitted rather
than held in a general reassembly queue. Duplicate data do not extend
the delivered byte stream. These checks do not constitute parser-fuzzing
coverage or IPv4/TCP conformance.

### Transport state and queue bounds

The [TCP implementation](../../src/system/greenfield/tcp_greenfield.c) supports
passive open on one listener and the active-open path used by `netcat`.
It tracks sequence numbers, cumulative and partial acknowledgements,
receive windows, peer maximum segment size (MSS), retransmission
deadlines, and close state. A sender can queue more than one segment
and send more before an acknowledgement arrives. Its usable flight size
is constrained by queued bytes, the peer's advertised window, and a
congestion window. The implementation uses bounded RTT estimation and
timeout backoff, probes a zero receive window when bytes are pending,
and expires connections that have not been accepted by the application.
This is not a production congestion-control or loss-recovery
implementation; there is no claim of general path MTU handling or WAN
interoperability.

| Resource | Current bound or allocation |
| --- | ---: |
| Virtio split-ring descriptor entries | 256 per queue |
| Backing packet buffers | 16 receive and 16 transmit |
| Ethernet frame bytes accepted by the guest interface | Up to 1,514, excluding the virtio header |
| Ethernet batch | Up to 8 frames in one guest syscall |
| TCP connection-table entries | 24 per process using this TCP implementation |
| TCP receive storage | 8,192 bytes per entry |
| TCP transmit storage | 23,360 bytes per entry (`16 × 1,460`) |
| Apparent size of the full `connections` object in the measured guest Docs ELF | 762,240 bytes of `.bss`, including state and padding |
| Application sockets handled by one Docs server | 8 |

The driver can notify the device once for a batch instead of once for
each queued descriptor. The guest I/O loop can sleep until a routable
PCI interrupt or a one-shot timer reaches the next application or
transport deadline. Where a device interrupt is not available, it can
use a millisecond polling fallback. Queue entries, physical buffers, and
application connections are different limits; 256 virtio descriptors do
not mean 256 simultaneous Docs sockets.

### Copy avoidance and lifetime

For plain HTTP and WebSocket traffic, Docs can assemble a short header
and send it alongside a reference to a static asset or immutable,
committed journal record. The original bytes remain in their original
buffers. The Linux backend can use `sendmsg` and the macOS backend
`writev` for the two spans; this removes a copy *within Docs*, not
necessarily a copy in either host kernel. Short guest sends still use
copying rather than borrowing memory.

For an eligible large guest send, TCP retains a reference to a bounded
payload slice for retransmission. The virtio driver copies the packet
header but can describe the payload in separate scatter/gather
descriptors. The kernel validates the user range and obtains a physical
span, or two spans if the payload crosses a page boundary. It waits for the
device to release borrowed memory before returning from the batch
syscall. TCP separately retains its reference until acknowledgement or
abort, so that another attempt can use the same bytes. This relies on
the tested guest's execution and buffer-lifetime restrictions. It is not a
general facility for DMA from arbitrary, concurrently mutable process
memory. Small sends, fallback transfers, and receive buffers still copy.
The QEMU host networking backend can also copy payloads, so this is not
end-to-end zero copy.

## 6. Docs server and browser

### Representation, transport, and client behavior

Docs serves one shared document per process. The
[native server](../../src/projects/docs/server/server.c) implements a
bounded HTTP/1.1 endpoint for embedded HTML, JavaScript, and WebAssembly
assets, a health endpoint, and the `/sync` WebSocket upgrade. It checks
the expected Host header and the browser origin where applicable. These
checks do not authenticate a user or authorize editing. Rendering and
Markdown formatting are browser functions; the server stores text
operations rather than rendered HTML. There is no database, package
restore, or external asset service required to run the application.

The [document core](../../src/projects/docs/core/doc.c) implements a
Replicated Growable Array, a conflict-free replicated data type. Each
inserted Unicode scalar has an identifier derived from a logical clock
tick, a replica identifier, and its position in that operation. An
insertion attaches a chain of scalars to a predecessor. Branches after a
predecessor have a deterministic identifier order. Deletion adds
tombstones rather than removing identifiers, so subsequent insertions
can still refer to positions in the history. Open-addressed tables
provide atom and operation lookup; rendering follows the linked
structure and omits deleted scalars.

The same C core is compiled to [WebAssembly for the browser](../../src/projects/docs/client/doc_wasm.c).
Each tab has a local replica. The
[browser client](../../src/projects/docs/client/app.js) handles source
and visual editing, maintains a WebSocket connection, and stores pending
edits in IndexedDB. A reconnect requests records after a known journal
cursor, applies the replay, and can resend pending operations. The
cursor orders transfers from the journal, not the data type's concurrent
insertion branches. The WebSocket protocol uses binary messages for
resume, submit, record delivery, replay completion, retry
acknowledgement, error, and optional presence. Presence counts joined
tabs, not authenticated users. The
[wire-format description](../../src/projects/docs/todo.md#v1-format-and-limits)
provides field-level details. Raw HTML in Markdown preview is displayed
as text rather than inserted as executable markup.

The core limits are 16,384 inserted Unicode scalars, including
tombstones; 32,768 operations; and a 16 MiB journal. Deleting content does
not recover those history slots. Per-client receive and transmit
buffers are 327,743 bytes each in the measured build, derived from the
maximum operation size, not the maximum length of an HTTP header. Eight
clients' buffer pairs account for 5,243,888 bytes before client metadata;
the copy-avoidance send path does not shrink those arrays. The server
creates a 32 MiB arena and allocates a 16 MiB in-memory journal image
inside it. In the guest, the journal backend also commits a separate
16 MiB volatile storage region. That backing store is not one of the
small shell RAM filesystem slots. These figures are storage limits or
allocation sizes, not a resident-memory measurement.

### Journal and acknowledgement

The server validates operations before publishing their results.
Journal records contain `DCR1`, a payload length, a 32-bit FNV-1a
checksum, and the operation bytes. The checksum is for error
detection, not authentication. An exact retry is deduplicated and a
reused operation identifier with different bytes is rejected. On
startup the native server replays the journal and can discard an
incomplete tail. Invalid complete records are not treated as an
incomplete tail.

On macOS and Linux, the server writes the record and waits for successful
sync before acknowledging or distributing it. The respective backends use
`F_FULLFSYNC` and `fsync`; the intended storage guarantee depends on the
filesystem and storage device. The default is one sync per edit.
Optional group commit can collect up to eight edits or about 64 KiB
for up to about 1 ms; a larger single record is committed alone.
An operation whose acknowledgement was lost may already be present
after restart. A storage error disables further journal writes rather
than reporting unsynced operations as committed.

The guest follows the same write/sync/publication sequence, but its
sync is an ordering point for RAM, not persistence. A fresh browser
context can replay the running guest journal, but server exit or guest
restart loses all its records. Latency from the guest benchmark must
not be interpreted as latency for durable storage.

### TLS and the deployment boundary

Native builds offer optional inbound TLS 1.3 with an in-tree
implementation adapted from newos. The currently documented profile is
X25519 key agreement, RSA-PSS/SHA-256 authentication, and AES-128-GCM
records; it does not offer a general outbound HTTPS client. The
[record writer](../../src/shared/tls/tls13_record.c) encrypts from
plaintext into the outgoing record buffer rather than first copying the
plaintext into that buffer. It still reads plaintext, writes
ciphertext, and authenticates a distinct record for each connection.
Native interoperability and record-vector checks are not a TLS
implementation audit.

Guest Docs is HTTP and unencrypted WebSocket only. Neither mode provides
user sign-in or document permissions. The test deployment is limited
to host loopback and disposable data; the network stack and application
have not been validated for public exposure.

## 7. Measured sizes and performance

### Binary sizes and static memory

The following byte counts were read from built artifacts in the
repository on 19 November 2026. Kernel and UEFI loader builds use
Clang `-O2` without link-time or profile-guided optimization. The default
native Docs artifacts shown here are separate executables, not
alternative names for the embedded guest Docs image.

| File | Bytes |
| --- | ---: |
| Multiboot `kernel.bin`, including embedded user programs and padding | 389,320 |
| Multiboot `kernel.elf`, including ELF and symbol metadata | 404,872 |
| UEFI `kernel-uefi.elf` before embedding in the EFI application | 428,280 |
| UEFI `BOOTX64.EFI`, including loader and embedded kernel | 435,712 |
| Guest `docs.user.elf`, embedded in both kernel images | 211,848 |
| Native macOS AArch64 `docs_server` | 213,580 |
| Native Linux x86-64 `docs_server` | 210,672 |

Section sizes were read with `llvm-size -A`. The linker symbols
`__image_start` and `__image_end` give the physical span of the
linked image, including BSS, kernel stacks, and guard gaps. Padding
and metadata mean a section sum is not the ELF file size.

| Section or extent | Multiboot bytes | UEFI kernel ELF bytes |
| --- | ---: | ---: |
| Boot entry and bootstrap data (`.boot`) | 156 | 251 |
| Kernel code (`.text`) | 25,496 | 44,091 |
| Read-only data (`.rodata`) | 2,525 | 4,444 |
| Initialized writable data (`.data`) | 56 | 60 |
| Embedded program images (`.boot_images`) | 348,360 | 348,360 |
| Zero-fill data (`.bss`) | 310,996 | 412,179 |
| Boot CPU kernel and trap stack sections combined | 32,768 | 32,768 |
| Secondary stack region, including its internal guard gaps | 122,880 | 122,880 |
| Total linked physical image span | 868,352 | 991,232 |

The embedded program set accounts for about 89% of the Multiboot boot
file. Of the 389,320 file bytes, 28,233 are the four kernel sections
listed above, 348,360 are embedded ELFs, and 12,727 are between-section
padding. The embedded Docs ELF in turn contains 105,393 bytes of browser
assets: 9,497 HTML bytes, 16,143 bytes of application JavaScript,
39,019 bytes for the Markdown module, 37,266 bytes for the visual
editor module, and 3,468 bytes of WebAssembly.

Zero-fill tables and buffers are not stored at their expanded size in
the Multiboot file. For example, the kernel's low-memory page-table
array accounts for 131,072 BSS bytes; the physical-page state array
accounts for 16,384. The two virtio ring objects occupy 12,288 bytes
each and the RX and TX packet buffer arrays occupy 24,384 bytes each.
The physical span includes space not mapped as usable stacks and
does not include later user-process allocation. None of these figures
is the host QEMU resident set or the total resident memory of a Docs
session. The measurements do not include a directly measured peak RSS.

### Native runtime microbenchmarks

The [native comparison](../workzone/comparison.md#refreshed-comparison-with-full-lto)
records a 17 November 2026 run on an Apple M4 Max with Darwin 27.2 and
Clang 23.1.5, using the ARMv8.1-A baseline. It used three interleaved
process rounds and five samples per process. The Greenfield full-LTO
lane in this table is the native runtime, **not** the kernel or a
guest executable. Representative medians:

| Workload | Greenfield full LTO | Hosted reference |
| --- | ---: | ---: |
| Warm arena bump allocation | 1.502 ns/item | No equivalent general allocator operation |
| 32-byte pool allocation, handle lookup, and first-word write | 2.640 ns/item | `malloc` and write: 6.765 ns/item |
| Warm 32 MiB copy | 472.5 us | libc: 468.3 us |
| Eight-participant compute, 131,072 items, grain 64 | 2.544 ms | Dynamic pthread pool: 2.544 ms |
| Eight-participant claim-only loop, grain 1 | 4.805 ms | Dynamic pthread pool: 4.762 ms |
| Eight-participant claim-only loop, automatic grain | 15.6 us | Dynamic pthread pool: 37.1 us |
| Warm dispatch at width eight | 2.153 us/job | Dynamic pthread pool: 18.670 us/job |

The allocator contracts differ: the pool validates a generation handle;
the native heap is thread-confined; the hosted allocator supports
general concurrent calls. The hosted pool has a different completion
barrier. These are comparisons of particular implementations and harnesses,
not isolated costs of linking libc or pthreads. The same comparison
observed substantially higher costs for trivial dynamic claims at fine
grain and faster libc copying at some medium sizes. Small differences
on this host do not establish a general ordering of the implementations.

### QEMU boot timing

An [earlier 30-boot Multiboot sample](../../build/kernel/boot-baseline-20261119.csv)
recorded 53.82 ms median and 61.51 ms p95 from host launch to the
serial prompt. Guest entry to the shell's first input request took a
median of 1,330,000 and a p95 of 1,879,000 virtual TSC ticks. Host wall
time includes QEMU process and firmware startup. TSC ticks in TCG are
not counts of physical CPU cycles. This is a historical baseline, not
a measurement of the UEFI path or of the exact images in the size
table. `make kernel-boot-bench` generates a new Multiboot timing series.

### QEMU Docs workload

The [network benchmark](../../src/projects/kernel/tests/docs-network-bench.mjs)
compared a before-change guest image with the guest incorporating the
TCP window, packet batching, interrupt wakeups, and transmit copy
avoidance. QEMU used TCG, one x86-64 vCPU, 64 MiB of guest RAM and
restricted host-loopback forwarding. The browser protocol workload was
driven by Node.js clients, not by rendering pages in a browser. Each
standard trial fetched 32 checked assets while two WebSocket peers
exchanged and verified 96 edits. A separate TCP socket requested
responses and paused reads on the host side. The trial then verified
the full document record stream with a new connection. Host and QEMU
buffers can absorb some unread data, so this does not establish that the
guest experienced continuous backpressure.

The [five paired trials](../../build/kernel/docs-network-benchmark-20261119.txt)
alternated execution order. Each table entry is the median across the
five trials; the p99 row gives the median of the five
*per-trial* p99 edit latencies, not a pooled percentile.

| Metric | Baseline | Windowed, batched and copy-avoiding guest |
| --- | ---: | ---: |
| Mixed workload elapsed time | 1,289.76 ms | 124.15 ms |
| Verified HTTP asset bytes per second of mixed workload | 0.57 MiB/s | 5.89 MiB/s |
| Edit-to-peer p99 | 6.49 ms | 2.58 ms |
| Open a new connection and replay journal records | 129.62 ms | 4.98 ms |

The candidate's median guest counters were 1,779,315 DMA-referenced
payload bytes and 231 NIC interrupts. They include traffic outside the
timed mixed region and count what the guest submitted, not unique
application bytes transmitted on physical media. The baseline image did
not expose those counters; a reported zero is not a measurement of the
baseline's underlying device activity. A separate
[extended run](../../build/kernel/docs-network-soak-20261119.txt), one
trial per image, verified 256 assets and 768 edits per guest. Its mixed
phase took 7,145.99 ms and 946.88 ms, respectively. Neither experiment
isolates the effect of any one optimization, and neither measures
durable journaling, loaded WAN links, or physical-NIC latency.

For comparison, a separate
[historical native macOS workload](../../src/projects/docs/todo.md#macos-performance-and-operating-notes)
checked 256 one-character edits per trial with disk sync. With one
editor, the per-edit sync and group-commit configurations reached
238 and 177 edits/s respectively, at p95 acknowledgement latencies of
4.34 and 6.50 ms. With eight editors they reached 247 and 1,611 edits/s,
at p95 acknowledgement latencies of 34.23 and 5.83 ms. In that case,
group commit averaged 7.93 edits per sync, with a mean sync time of
3.90 ms. This is a different server build, workload, and persistence
contract from the guest measurements; the table above is not a
comparison between the two environments.

On the native host, the
[TLS record microbenchmark](../../build/kernel/tls-record-benchmark-20261119.csv)
measured the staging-copy and direct-output paths separately. Average
record times were 64,890 ns versus 64,123 ns at 1,460 plaintext bytes,
and 686,832 ns versus 692,679 ns at 16,384 bytes. The change removes the
staging copy; these measurements do not show a clear general speedup
for encryption. This benchmark did not include HTTP, TCP, or the guest.

The files under `build/` are local build outputs and may be absent from
a fresh checkout. The values above record the observed runs; the
[kernel test instructions](../../src/projects/kernel/README.md) and
[native benchmark descriptions](../workzone/benchmarks.md) identify
the test programs and commands for new measurements.

## 8. What the checks establish

The kernel checks cover the shell, multicore bring-up and restricted
scheduling, and the OVMF framebuffer and USB-keyboard path. The
[isolated network fixture](../../src/projects/kernel/tests/network-tools-check.mjs)
exercises DHCP, DNS, ICMP, and an outbound TCP data exchange with loss,
reordering, partial acknowledgement, and a zero receive window. It also
checks that the guest can put more than one TCP segment in flight.
Separate [guest browser tests](../../src/projects/kernel/tests/docs-check.mjs)
exercise edit propagation in both directions and replay into a new
browser context. The native Docs tests also cover the disk journal and
TLS interoperability. Each check establishes behavior for its configured
case; taken together they do not establish general hardware support,
Internet TCP conformance, distributed durability, production security,
or performance on a physical x86-64 machine.

## 9. Failure modes and recovery

The failure boundary depends on where a condition is detected. A rejected
system call can leave a process running; a rejected edit can leave the
server running; an unhandled CPU exception can stop the entire guest.
The cases below describe the current implementation rather than recovery
guarantees for a future system.

### Exhaustion of physical pages

The guest's physical page pool is drawn from eligible memory below
64 MiB. Running out of virtual reservation space or reservation slots is
a separate condition: a reserve request can fail without allocating any
physical pages. The [kernel VM path](../../src/projects/kernel/kernel.c)
handles physical exhaustion differently depending on the caller:

- **Explicit user VM commit:** If allocation fails partway through the
  request, the kernel removes the mappings installed by that request,
  frees their pages and any now-empty page tables, and returns
  `BOOT_NO_SPACE`. The reservation remains in place. Previously committed
  memory outside the request is unaffected. The caller can release
  other memory and try again.
- **Program construction or boot:** Allocation of pages for a new user
  image, stack, or argument block uses the kernel's fatal allocator.
  Exhaustion here stops the guest rather than returning a launch error
  to the shell. There is no swap or OOM victim selection.

The [guest runtime](../../src/system/greenfield/os_greenfield.c) translates a failed
commit to a failed `vm_commit`. The [arena](../../src/shared/memory.c)
then follows its own failure contract: arena creation can return null;
growth can transfer control to an installed recovery point or terminate
the process through its exit path. That is distinct from a CPU fault
caused by accessing an uncommitted page.

### User process crash versus normal exit

A normal `BOOT_EXIT`, including a nonzero command exit status, reclaims
the process's pages and returns the status to its waiting parent where
applicable. On a secondary CPU, the child switches away from its address
space before the parent reclaims it. A user-mode page fault or illegal
instruction goes through the [exception handler](../../src/projects/kernel/kernel.c)
instead. The handler emits a diagnostic and stops the entire test guest.
It does not kill only the faulting process, resume the shell, or restart a
service. This describes the Greenfield guest, not how macOS or Linux
handles a crash in a native Docs process.

### Corrupt TCP packets and retry exhaustion

The [guest TCP receive path](../../src/system/greenfield/tcp_greenfield.c)
rejects invalid lengths, unsupported IPv4 headers or fragments, and
packets with a bad IPv4 or TCP checksum before delivering stream bytes.
A checksum failure does not itself close the connection or acknowledge
the data; the packet is treated as lost. A peer can retransmit the
missing bytes. For guest-originated data, lack of acknowledgement
causes the guest sender to retransmit with backoff; when its retry
budget is exhausted, it closes the affected connection and releases
its reference to any borrowed transmit payload. Other connections
are not closed by that event. A checksum detects accidental corruption;
it does not authenticate a peer.

### Incomplete or invalid WebSocket input

The [Docs frame parser](../../src/projects/docs/server/server.c)
distinguishes a frame split across TCP reads from a fragmented
WebSocket message. For a split frame it retains the bytes in the
client's bounded receive buffer and waits for the rest of the
header, mask, or payload. It does not apply or journal an edit before
the frame is complete. If the socket reaches EOF or reports an I/O
error, the server closes that connection and discards the incomplete
input. A rejected frame format, such as an unmasked client frame,
unsupported WebSocket fragmentation, or an oversized declared
payload, also stops the connection.

The five-second input deadline after upgrade covers receipt of the
initial resume message. Once the client subscribes, the server clears
that deadline. There is currently no separate receive deadline for an
incomplete frame after subscription. A client that stops sending
mid-frame without disconnecting can therefore retain its connection
slot, even though its receive memory is bounded.

### Invalid CRDT operation or dependency graph

For a complete edit request, the [document core](../../src/projects/docs/core/doc.c)
checks the operation key, sizes, UTF-8, and dependencies before
mutating the replica. Non-root predecessors and deletion targets must
refer to older ticks and existing atoms. A malformed dependency yields
`DOC_BAD`; an otherwise valid reference to an unknown atom yields
`DOC_MISSING`. These checks reject cycles through the insertion
predecessors and do not buffer an operation until its missing
dependencies arrive. The server returns a protocol error and does not
append or broadcast the rejected edit. An exact retry is treated
separately: an already committed operation is acknowledged again,
whereas reuse of its identifier with different bytes is rejected.
The [browser client](../../src/projects/docs/client/app.js) treats a
server rejection as an editing error. An invalid complete record at
startup is different from a rejected live request: journal replay
fails and the server does not begin listening.

### Journal capacity versus storage I/O failure

**Capacity exhaustion** is a normal rejection at the Docs protocol
boundary. The server checks whether the new record, including its
header, fits in the 16 MiB journal after accounting for both committed
and staged bytes. If not, it returns `DOC_LIMIT` before applying the
edit. The CRDT's operation and atom count limits can return the same
status even if journal space remains. The existing journal remains
available for replay and smaller records can still fit if the other
limits allow them. Deleting document content does not reclaim the
journal space or atom slots.

**Storage I/O failure** is different. If a journal write reports an
error or makes no progress, or if sync fails, the server marks storage
failed and stops accepting new edits. It does not advance its committed
cursor or publish the staged records. The staged operations may already
have changed the server's in-memory replica: the failure path does not
roll back that replica, and clients still receive records only up to the
committed cursor. The server can continue serving those records. A
native restart rebuilds the replica from the journal, not from the
failed process's memory.

### Process termination during group commit

Group commit shares a sync across multiple records; it does not add
an on-disk transaction marker that makes the group all-or-nothing on
restart. For the native disk-backed server, the
[write and replay paths](../../src/projects/docs/server/server.c)
have the following boundaries:

| Point at which the server is terminated | What the next startup can observe |
| --- | --- |
| The group is staged only in process memory | Those records have not been written to the journal. None of the group's edits has been acknowledged. |
| The append was interrupted | Replay can recover a prefix of complete, valid records and truncate an incomplete final record. A corrupt complete record or an invalid full header causes startup to fail, not silent truncation. |
| The append finished but successful sync was not observed | Clients have no acknowledgement for that group. Complete, valid records that are present at restart are replayed; startup syncs the recovered journal before serving. |
| Sync succeeded but a client did not receive its acknowledgement | The edit can already be in the journal. An exact retry of a recovered operation is acknowledged without appending it again. |

A process termination is not a power-loss test. What is readable after
restart depends on the filesystem and storage device; an unacknowledged
edit is not proof that its bytes were lost. The guest RAM journal
survives neither server exit nor guest restart, even if a client
already received an acknowledgement.

The [native recovery tests](../../src/projects/docs/tests/check_recovery.mjs)
include simulated disk-full, sync-error, and partial-write termination
cases in the debug profile. They check that a failed write or sync
does not publish an edit, that a complete unacknowledged record can be
replayed, and that an incomplete tail is truncated. They do not prove
every possible interruption point in a multi-record group or the
behavior of physical storage under power loss.
