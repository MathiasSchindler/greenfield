# Greenfield kernel bare-metal roadmap

> **Security notice:** Greenfield's kernel and network stack are experimental systems research. Until Milestone 6 passes—and `SECURITY.md` says otherwise—treat this as: *"Whatever you plan, just don't. This is not for you."* Do not expose a Greenfield guest directly to the public Internet or store irreplaceable data in it.

## Goal and philosophy

Greenfield started with [memory.md](./memory.md) and [threading.md](./threading.md): exploring what modern, zero-dependency software looks like when it stops carrying 40 years of POSIX, libc, and legacy OS assumptions.

This roadmap defines the path to running Greenfield's x86-64 kernel ([src/projects/kernel/](../src/projects/kernel/)) as a **bare-metal, multicore, hardened server platform** for workloads like collaborative Markdown editing ([Docs](../src/projects/docs/)), authority-file search ([GND](../src/projects/gnd/)), and bibliographic indexes (AGRIS).

- **Primary target:** bare-metal x86-64 UEFI systems. QEMU (and [src/projects/emu/](../src/projects/emu/)) are development, determinism, and CI harnesses—not the architectural target.
- **Core alignment:** instead of growing a mini-POSIX process/job ABI, align the kernel directly with Layer 0 of [memory.md](./memory.md) (`VM_GRANULE` virtual memory, explicit ownership) and [threading.md](./threading.md) (`thread_start`, `wait32`, `wake_one`, `wake_all`, completion-based `Io`).
- **Deferred beyond this roadmap:** hosting guest VMs inside Greenfield (Intel VT-x / AMD-V, EPT/NPT, and multi-tenant Spectre/Meltdown isolation are a separate track after bare-metal SMP, IOMMU, and storage are solid).

## Dependency order

Milestones are ordered to avoid building on interfaces that immediately get replaced:

1. **Milestone 0** supplies hardware entropy, per-CPU timers, and safe kernel/user memory copies—prerequisites for SMP, MSI-X, TCP security, and ASLR.
2. **Milestone 1** replaces legacy PIC/IRQ routing with ECAM + MSI-X and switches QEMU dev builds to virtio 1.0 modern so QEMU exercises the bare-metal path.
3. **Milestone 2** delivers true symmetric multiprocessing (SMP) directly implementing [threading.md](./threading.md) Layer 0.
4. **Milestone 3** adds IOMMU-isolated DMA (AMD-Vi / Intel VT-d) and real bare-metal multi-queue NIC + NVMe drivers.
5. **Milestone 4** hardens the TCP/IP stack to survive adversarial public-Internet traffic.
6. **Milestone 5** layers defense-in-depth mitigations (canaries, PIE/ASLR, KASLR, read-only post-init, capability lockdown).
7. **Milestone 6** gates any real-world network exposure behind soak testing, fuzzing, and review.

---

## Milestone 0: Kernel foundations (CSPRNG, timers, safe user boundary)

Before enabling shared-address-space SMP threads, ASLR, or public TCP, remove the legacy 1980s timer/PIC assumptions and close direct user-pointer dereferences.

- [x] **Implement a kernel CSPRNG.** Boot seeds ChaCha20 from `RDSEED`/`RDRAND` and mixes in UEFI RNG output when available. Boot fails if no source succeeds. [The Greenfield runtime](../src/system/greenfield/os_greenfield.c) uses `BOOT_RANDOM` in every build profile.
- [x] **Calibrate per-CPU LAPIC timers and retire runtime PIT/PIC.** Each CPU uses a TSC-deadline timer or a calibrated one-shot timer. The PIT is used only for boot clock calibration. The 8259 PIC stays masked; the console and legacy virtio use the I/O APIC where routable.
- [x] **Support x2APIC mode.** [The kernel](../src/projects/kernel/kernel.c) supports MSR-based x2APIC and 32-bit local APIC IDs. Legacy external interrupts retain their 8-bit destination limit until interrupt remapping.
- [x] **Add `copy_from_user` / `copy_to_user` with exception fixup.** Syscalls snapshot and validate user input, and copy output through the guarded boundary. The boot self-test exercises the actual page-fault fixup. Shared-address-space VM and DMA lifetime synchronization remains a later milestone.
- [x] **Enable SMEP, SMAP, and UMIP.** Each CPU enables the protections advertised by CPUID. Only guarded user copies open an SMAP access window.

**Done when:** QEMU (Multiboot and UEFI) and a bare-metal UEFI smoke boot run with the 8259 PIC masked, per-CPU LAPIC timers driving wakeups, `CR4.SMEP`/`CR4.SMAP`/`CR4.UMIP` active, a kernel test confirming an unguarded user read traps under SMAP while `copy_from_user` returns `BOOT_INVALID` on an unmapped address, and userland reading cryptographic random bytes via syscall on every build profile.

**Remaining acceptance check:** boot the UEFI image on physical x86-64 hardware.

---

## Milestone 1: PCIe infrastructure, MSI-X, and virtio 1.0 modern parity

Make MSI-X the single interrupt architecture for both bare metal and QEMU development.

- [ ] **Generalize PCIe BAR and capability handling in [pci.c](../src/projects/kernel/pci.c).** Lift capability-list walking (`PM`, `MSI`, `MSI-X`, `PCIe`) out of [rtl8168.c](../src/projects/kernel/drivers/rtl8168.c) and [xhci.c](../src/projects/kernel/drivers/xhci.c) into [pci.c](../src/projects/kernel/pci.c). Support reading, sizing, validating, and MMIO-mapping any 32-bit or 64-bit BAR (`BAR0`–`BAR5`) into kernel virtual space with uncached (`PTE_UNCACHED | PTE_NX`) mappings.
- [ ] **Build a per-CPU IDT vector allocator and IRQ dispatch table.** Replace the static IRQ 9–12 and fixed device vector entries in [kernel.c](../src/projects/kernel/kernel.c) and [entry.S](../src/projects/kernel/entry.S) with a per-CPU allocator over vectors `0x30..0xef` and a per-CPU `(handler, context)` dispatch table.
- [ ] **Implement an MSI-X subsystem.** Parse the PCIe MSI-X capability (`0x11`), map the MSI-X Table and Pending Bit Array (PBA) BARs, support per-vector masking/unmasking, target individual MSI-X entries to specific `(lapic_id, vector)` pairs, and guarantee clean disable/masking on driver teardown or device fault.
- [ ] **Upgrade QEMU dev drivers to virtio 1.0 modern + MSI-X.** Replace legacy PCI I/O `virtio-net` and `virtio-blk` (`disable-modern=on`) with virtio 1.0 modern MMIO transport, MSI-X per-queue interrupts, and multiqueue support (`mq=on`). Verify that QEMU development runs use the exact same ECAM + MMIO BAR + MSI-X path as bare metal.

**Done when:** `virtio-net` and `virtio-blk` run in QEMU with `disable-legacy=on`, delivering RX/TX and block completions over MSI-X to targeted CPUs without touching the 8259 PIC, and `xhci` uses the shared MSI/MSI-X allocator on UEFI.

---

## Milestone 2: Proper SMP aligned with `memory.md` and `threading.md`

Move from asymmetric multiprocessing (BSP does all I/O and allocation; APs run stateless batch jobs) to true symmetric multiprocessing implementing [threading.md](./threading.md) Layer 0.

- [ ] **Make the physical page allocator SMP-safe and remove tight memory ceilings.** Redesign [vm.c](../src/projects/kernel/vm.c) with per-CPU page caches (`VM_GRANULE` / 4 KiB) backed by a spinlocked global pool, eliminating both the single-CPU assumption and full-bitmap linear scans. Raise `PHYS_LIMIT` above 16 GiB and `USER_HEAP_LIMIT` above 8 GiB, and support 2 MiB huge pages for large aligned arena/snapshot commits.
- [ ] **Implement cross-core TLB shootdowns.** Track which CPUs currently hold a `VmSpace` active in `CR3`. On `vm_decommit`, `vm_release`, `vm_seal`, and address-space teardown, send TLB-invalidation IPIs and wait for acknowledgement from all affected CPUs before returning physical pages to the allocator.
- [ ] **Implement [threading.md](./threading.md) Layer 0 in the kernel ABI.**
  - `BOOT_THREAD_START`: spawn a kernel-scheduled thread inside the caller's `VmSpace` with a fresh stack and unmapped guard granule (no TLS register required; per-thread state lives in `Ctx *`).
  - `BOOT_WAIT32`, `BOOT_WAKE_ONE`, `BOOT_WAKE_ALL`: atomic address wait/wake (futex table keyed by `(VmSpace, address)`), obeying the spurious-wakeup semantics in [threading.md](./threading.md#wait-and-wake).
- [ ] **Implement per-CPU runqueues and symmetric scheduling.** Replace the single BSP `tasks[]` queue in [scheduler.c](../src/projects/kernel/scheduler.c) with per-CPU runqueues, per-CPU LAPIC timer preemption, and clean idle sleep/IPI wakeup across all online cores. Allow any core to service syscalls safely.
- [ ] **Run the shared `src/shared` executor natively on Greenfield.** Connect [os_greenfield.c](../src/system/greenfield/os_greenfield.c) to `BOOT_THREAD_START` / `BOOT_WAIT32` / `BOOT_WAKE_*` so `par_for` and `par_stream` execute symmetrically across cores. Retire or replace the BSP-only `query.c` / 3-worker RPC workaround once `gnd` runs real shared-memory worker threads.
- [ ] **Support shared-nothing per-core I/O pinning.** Allow a server to pin one thread per CPU core to match 1:1 with MSI-X NIC/NVMe queues (one event loop + local arenas per core, sharing immutable datasets read-only).

**Done when:** `bench_parallel`, `bench_stream`, and multi-threaded `vm_commit`/`vm_decommit` stress tests pass on 4+ CPUs with zero page leaks and zero TLB-shootdown races, and multi-core `gnd` search scales *up* with core count instead of regressing behind single-core boot-CPU execution.

---

## Milestone 3: DMA isolation, IOMMU (AMD-Vi & Intel VT-d), and bare-metal drivers

Make bare-metal device I/O both hardware-isolated and fast enough for real server workloads.

- [ ] **Build a unified kernel DMA mapping layer.** Separate CPU physical addresses from device DMA/IOVA addresses (`dma_alloc`, `dma_map`, `dma_unmap` with explicit `TO_DEVICE` / `FROM_DEVICE` / `BIDIRECTIONAL` directions and strict lifetime tracking). Keep page-quarantine semantics if a device reset cannot be confirmed.
- [ ] **Implement AMD-Vi (IOMMU) DMA remapping.** Build on the existing ACPI IVRS parser in [acpi.c](../src/projects/kernel/acpi.c): initialize the Device Table, Command Buffer, and Event Log; build per-PCIe-device I/O page tables; enforce default-deny for unclaimed PCIe functions; and issue IOTLB invalidations before freeing unmapped DMA pages.
- [ ] **Implement Intel VT-d (DMAR) DMA and Interrupt Remapping.** Parse ACPI `DMAR` tables on Intel hosts, configure Root/Context tables and second-level I/O page tables for strict per-device DMA isolation, and add Interrupt Remapping (IR) support for x2APIC MSI-X routing.
- [ ] **Write a bare-metal multi-queue NIC driver.** Target a server/prosumer NIC with open datasheets, hardware RSS, and multi-queue MSI-X (e.g., Intel `I210`/`I225`/`I226` or Intel `82599`/`X550` `ixgbe`), rather than consumer single-queue Realtek silicon. Bind RX/TX queue *k* to CPU *k* via MSI-X, enable hardware IP/TCP checksum offload, and handle link up/down events cleanly without killing the server process.
- [ ] **Write an async bare-metal NVMe driver (and upgrade `virtio-blk` to async writable).** Implement PCIe NVMe with MSI-X and per-CPU Submission/Completion queues supporting asynchronous reads, writable blocks, and durable flush (`FLUSH` / FUA). Expose async block completions through Greenfield's `Io` interface so Docs has real crash-safe persistence on bare metal and cold GND/AGRIS reads do not stall the event loop.

**Done when:** on a bare-metal x86-64 host with IOMMU enabled, an unmapped DMA test is blocked and logged by AMD-Vi/VT-d, multi-queue NIC traffic scales across multiple CPUs via RSS + MSI-X, and Docs replays a durably persisted NVMe journal across a hard power cycle.

---

## Milestone 4: Internet-hardened TCP/IP stack

Harden [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) and [net_greenfield.c](../src/system/greenfield/net_greenfield.c) from a loopback/fixture implementation into a transport stack that survives hostile Internet traffic.

- [ ] **Implement RFC 6528 cryptographic ISNs.** Replace `sequence += 65537` ([tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c)) with `coarse_clock + SipHash-2-4(boot_secret, src_ip, src_port, dst_ip, dst_port)` (or keyed HMAC-SHA256) so initial sequence numbers are unpredictable across connections and monotonic per 4-tuple.
- [ ] **Implement stateless SYN cookies.** Encode negotiated MSS/window-scale class and a time-bucketed keyed MAC into the SYN-ACK ISN. Allocate zero connection memory on incoming SYNs (or switch automatically when handshake slots fill), validating the cookie on the returning ACK before creating connection state.
- [ ] **Replace fixed small arrays with a SipHash-keyed connection table.** Replace `CONNECTIONS = 24` / `BUFFERS = 8` linear scans with a SipHash-keyed open-addressed hash table (immune to algorithmic complexity DoS) sized from a [memory.md](./memory.md) pool—sharded per CPU core when paired with NIC RSS.
- [ ] **Separate lightweight `TIME_WAIT` stubs from active connection buffers.** Store `TIME_WAIT` entries in compact (~32–64 byte) stubs with bounded recycling so high connection churn cannot starve active payload buffers.
- [ ] **Implement RFC 5961 blind in-window attack defenses.** Enforce strict `RST`, `SYN`, and `ACK` sequence checks in `ESTABLISHED` state with globally and per-connection rate-limited Challenge ACKs.
- [ ] **Implement RFC 7323 Window Scaling and Timestamps / PAWS.** Negotiate TCP Window Scaling so high-BDP WAN links are not throttled to an 8 KiB receive window, and implement TCP Timestamps + PAWS to protect against wrapped sequence numbers at multi-gigabit speeds and improve RTT estimation.
- [ ] **Implement RFC 2018 SACK and loss-tolerant congestion control.** Support Selective Acknowledgements for both sender and receiver, pair with NewReno or CUBIC + burst pacing, and verify clean recovery under multi-packet WAN loss.
- [ ] **Add adversarial resource limits and non-fatal error handling.** Cap out-of-order segment counts and reassembly memory per connection and globally (preventing SegmentSmack CPU DoS), enforce slowloris / minimum-progress and zero-window stall deadlines, and eliminate every `die()` call triggered by network, link, or NIC errors.
- [ ] **Root-cause and fix existing `ECONNRESET`s under concurrent load.** Diagnose and eliminate the intermittent connection resets observed in local guest capacity and AP comparison benchmarks (`docs-guest-http-capacity` and `greenfield-ap-comparison`).
- [ ] **Add dual-stack IPv6 + NDP (gate for public deployment).** Generalize L3 framing, checksums, 4-tuple hashing, and PMTUD to support IPv6 alongside IPv4, with minimal ICMPv6 Neighbor Discovery and Router Solicitation.
- [ ] **Run continuous adversarial fuzzing and conformance tests.** Build a host harness wrapping the freestanding TCP/IP state machine with **libFuzzer + ASan/UBSan** (targeting malformed headers, option floods, reordering, fragmentation, and state-transition edge cases) and a **packetdrill** suite covering RFC 6528, SYN cookies, RFC 5961, RFC 7323, and SACK.

**Done when:** the fuzzing harness sustains 100M+ adversarial packet iterations with zero crashes/leaks/UB, packetdrill suites pass, SYN-flood and slowloris simulations against a live server keep healthy client p99 latency within budget with zero `ECONNRESET`s, and a WAN-emulated (100 ms RTT, 1% loss) client saturates expected bandwidth.

---

## Milestone 5: Defense in depth and attack-surface reduction

Reduce exploitability and blast radius when parsing untrusted network input.

- [ ] **Enable stack canaries (`-fstack-protector-strong`).** Build both kernel and userland with stack-smashing protection, seeding `__stack_chk_guard` from the kernel CSPRNG (per-CPU / per-process) and halting cleanly on violation.
- [ ] **Implement static PIE userland and user ASLR.** Compile userland ELF binaries as static PIE (`-fPIE -pie`), process `R_X86_64_RELATIVE` relocations in [elf.c](../src/projects/kernel/elf.c), and randomize `USER_IMAGE`, `USER_STACK`, `USER_ARGS`, and `USER_HEAP` base addresses from the CSPRNG on every process launch.
- [ ] **Implement KASLR in the UEFI boot path.** Build `kernel-uefi.elf` as relocatable PIE (removing the hardcoded `0x2000000` load address in [Makefile](../src/projects/kernel/Makefile) and [kernel.ld](../src/projects/kernel/kernel.ld)), randomize the kernel load slide in [src/system/uefi/loader.c](../src/system/uefi/loader.c), and randomize the `DIRECT_BASE` direct-map offset.
- [ ] **Enforce read-only post-init (`__ro_after_init`).** Remap GDT, IDT, syscall tables, IRQ dispatch tables, and boot configuration read-only (`~PTE_WRITE`) once initialization finishes.
- [ ] **Add process capability lockdown (pledge-like syscall sealing).** Add a one-way syscall allowing a server process to permanently revoke capabilities after startup—for example, locking out block reads, VM reservations, and network reconfiguration once a read-only snapshot and TLS credentials are loaded.
- [ ] **Add bare-metal diagnostics and TLS credential lifecycle.** Support persistent or serial-shipped crash dumps (beyond the 64-line RAM `dmesg` ring) and a clean credential-rotation path so TLS certificates do not require baking static raw `GFDOCST1` disk images.
- [ ] **Document deferred CPU side-channel mitigations.** Keep KPTI (Meltdown) and full Spectre mitigations (`IBRS`/`STIBP`/retpoline) explicitly deferred while the kernel runs only first-party audited server binaries; mark them as mandatory prerequisites before hosting untrusted third-party code or VMs.

**Done when:** two consecutive boots show distinct randomized kernel and userland code/stack/heap addresses, deliberate stack-overflow and write-to-ro-after-init test triggers fault cleanly, and a server process running after capability lockdown receives `BOOT_INVALID` on revoked syscalls.

---

## Milestone 6: Bare-metal soak, audit, and public-exposure gate

Nothing above justifies exposing a Greenfield kernel host to the open Internet without sustained real-world verification.

- [ ] **Publish `SECURITY.md`.** State the current threat model, non-production status, and the exact milestones required before the warning can be lifted.
- [ ] **Run a 72-hour bare-metal soak test.** Serve Docs and GND/AGRIS on physical hardware with IOMMU active, mixed healthy clients, connection churn, simulated WAN loss/reordering, and synthetic SYN/slowloris/malformed-packet floods. Require zero panics, zero page leaks, zero quarantined-memory drift, and bounded p99 latency.
- [ ] **Audit the external attack surface.** Complete an independent review of the three public-facing parsers/boundaries: the freestanding TLS 1.3 implementation ([src/shared/tls/](../src/shared/tls/), [src/shared/crypto/](../src/shared/crypto/)), the TCP/IP stack, and the kernel syscall / `copy_from_user` boundary.

**Done when:** the 72-hour bare-metal soak passes with zero regressions, all automated fuzz/conformance suites pass in CI, and the audit findings for TLS, TCP, and the syscall boundary are closed.
