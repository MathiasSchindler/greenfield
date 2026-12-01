# Greenfield kernel bare-metal roadmap

> **Security notice:** Greenfield's kernel and network stack are experimental systems research. Until Milestone 6 passes—and `SECURITY.md` says otherwise—treat this as: *"Whatever you plan, just don't. This is not for you."* Do not expose a Greenfield guest directly to the public Internet or store irreplaceable data in it.

## Goal and philosophy

Greenfield started with [memory.md](./memory.md) and [threading.md](./threading.md): exploring what modern, zero-dependency software looks like when it stops carrying 40 years of POSIX, libc, and legacy OS assumptions.

This roadmap defines the path to running Greenfield's x86-64 kernel ([src/projects/kernel/](../src/projects/kernel/)) as a **bare-metal, multicore, hardened server platform** for workloads like collaborative Markdown editing ([Docs](../src/projects/docs/)), authority-file search ([GND](../src/projects/gnd/)), and bibliographic indexes (AGRIS).

- **Primary target:** bare-metal x86-64 UEFI systems, currently focusing on servers with up to 16 hardware threads (`BOOT_MAX_CPUS = 16`). QEMU (and [src/projects/emu/](../src/projects/emu/)) are development, determinism, and CI harnesses—not the architectural target.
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
- [ ] **Separate exception IST stacks and harden `#NMI`/`#DF`/`#MC` entry.** Move ordinary synchronous exceptions (`#PF`, `#GP`, `#UD`, etc.) from shared `ist = 1` (`trap_stack`) to `ist = 0` (`tss.rsp[0]`), assign separate dedicated IST stacks to `#DF`, `#NMI`, and `#MC`, and audit the `#NMI`-in-`SWAPGS` window in [entry.S](../src/projects/kernel/entry.S) ([cleanup.md](./cleanup.md#c22-separate-exception-ist-stacks-and-harden-nmidfmc-entry), C22).

**Done when:** QEMU (Multiboot and UEFI) and a bare-metal UEFI smoke boot run with the 8259 PIC masked, per-CPU LAPIC timers driving wakeups, `CR4.SMEP`/`CR4.SMAP`/`CR4.UMIP` active, a kernel test confirming an unguarded user read traps under SMAP while `copy_from_user` returns `BOOT_INVALID` on an unmapped address, and userland reading cryptographic random bytes via syscall on every build profile.

**Remaining acceptance check:** boot the UEFI image on physical x86-64 hardware.

---

## Milestone 1: PCIe infrastructure, MSI-X, and virtio 1.0 modern parity

Make MSI-X the single interrupt architecture for both bare metal and QEMU development.

- [x] **Generalize PCIe BAR and capability handling.** [The shared PCI code](../src/projects/kernel/pci.c) handles ECAM on Q35 and UEFI, validates and sizes 32-bit and 64-bit BARs, and maps the requested ranges uncached and non-executable. [Capability walking](../src/projects/kernel/pci_caps.c) is shared by the device drivers.
- [x] **Build a per-CPU IDT vector allocator and IRQ dispatch table.** Device interrupts use dynamically allocated vectors `0x30..0xef` and per-CPU `(handler, context)` entries.
- [x] **Implement an MSI-X subsystem.** [The shared PCI IRQ code](../src/projects/kernel/pci_irq.c) maps tables and pending-bit arrays, routes and masks individual entries, and disables MSI-X on teardown or fault. Legacy external interrupts retain their 8-bit APIC destination limit.
- [x] **Upgrade QEMU dev drivers to virtio 1.0 modern + MSI-X.** Modern-only virtio net and block use the shared ECAM and BAR path. Net supports up to two RX/TX queue pairs; block supports two read-only request queues. Legacy PCI virtio remains for the in-tree emulator and polling fixture.

**Done when:** `virtio-net` and `virtio-blk` run in QEMU with `disable-legacy=on`, delivering RX/TX and block completions over MSI-X to targeted CPUs without touching the 8259 PIC, and `xhci` uses the shared MSI/MSI-X allocator on UEFI.

**Verification:** QEMU exercised separate RX and TX interrupt destinations, two block queues, and both xHCI MSI-X and MSI. End-to-end testing with a two-queue virtio-net backend and physical UEFI hardware remains outstanding.

---

## Milestone 2: Proper SMP aligned with `memory.md` and `threading.md`

Move from asymmetric multiprocessing (BSP does all I/O and allocation; APs run stateless batch jobs) to true symmetric multiprocessing implementing [threading.md](./threading.md) Layer 0.

- [x] **Make the physical page allocator SMP-safe and remove tight memory ceilings.** [The VM allocator](../src/projects/kernel/vm.c) uses per-CPU 4 KiB caches backed by a locked free-run pool. Physical memory is capped at 64 GiB. The user heap window spans 124 TiB and supports up to 4,096 reservations. Aligned commits can use 2 MiB pages.
- [x] **Implement cross-core TLB shootdowns.** Track active `VmSpace` roots, wait for TLB acknowledgements before reusing unmapped pages, and detach all CPUs before destroying an address space.
- [x] **Implement [threading.md](./threading.md) Layer 0 in the kernel ABI.**
  - `BOOT_THREAD_START`: spawn a kernel-scheduled thread inside the caller's `VmSpace` with a fresh stack and unmapped guard granule (no TLS register required; per-thread state lives in `Ctx *`).
  - `BOOT_WAIT32`, `BOOT_WAKE_ONE`, `BOOT_WAKE_ALL`: atomic address wait/wake (futex table keyed by `(VmSpace, address)`), obeying the spurious-wakeup semantics in [threading.md](./threading.md#wait-and-wake).
- [x] **Implement per-CPU runqueues and symmetric scheduling.** [Native threads](../src/projects/kernel/thread.c) use per-CPU queues, LAPIC preemption and IPI wakeups. The shell's legacy process/job interface retains its boot-CPU queue; shared kernel operations are serialized by a coarse lock.
- [x] **Run the shared executor natively on Greenfield.** [The guest runtime](../src/system/greenfield/os_greenfield.c) runs `par_for` and `par_stream` across CPUs. GND no longer uses the AP RPC path; that path remains in the legacy query test fixture.
- [x] **Support per-core receive endpoints and I/O pinning.** A pinned thread can claim and steer a modern virtio-net MSI-X queue pair. Software receive dispatch can wake pinned endpoint owners on other CPUs directly, including workers that share one physical RX queue. Fixed same-process TCP listener groups can share a port with stable IPv4/IPv6 flow affinity. Hardware RSS, a BKL-free I/O path, and production per-loop TCP instances remain open.

**Done when:** `bench_parallel`, `bench_stream`, and multi-threaded `vm_commit`/`vm_decommit` stress tests pass on 4+ CPUs with zero page leaks and zero TLB-shootdown races, and multi-core `gnd` search scales *up* with core count instead of regressing behind single-core boot-CPU execution.

**Verification:** QEMU passed executor and VM stress checks through 16 vCPUs, a 17 GiB memory check, and HTTP from a pinned virtio thread. The full-snapshot search-only benchmark produced identical checksums on one, two and four vCPUs and completed faster on four. This does not extend to mixed HTTP: response rendering and block I/O are still serial, and the 1/2/4-vCPU Docs direct-Ethernet baseline showed no BKL contention because the workload stayed on CPU 0. Follow-up for concurrent I/O and per-core servers is tracked in [cleanup.md](./cleanup.md#c8-decompose-big_kernel_lock-into-fine-grained-subsystem-locks) (C8 and C18).

---

## Milestone 3: DMA isolation, IOMMU (AMD-Vi & Intel VT-d), and bare-metal drivers

Make bare-metal device I/O both hardware-isolated and fast enough for real server workloads.

- [ ] **Remove desktop/QEMU UEFI boot assumptions for bare-metal servers.** Allow headless UEFI boot when GOP is absent (falling back to serial/network diagnostics), add non-PIT TSC calibration fallbacks (CPUID `0x15`/`0x16`, ACPI PM Timer, or HPET), and relax the fixed `32 MiB` physical load address (`UEFI_KERNEL_BASE`) and `3 MiB` image ceiling alongside KASLR in Milestone 5 ([cleanup.md](./cleanup.md#c23-remove-bare-metal-uefifirmware-boot-assumptions), C23).
- [ ] **Build a unified kernel DMA mapping layer.** Separate CPU physical addresses from device DMA/IOVA addresses (`dma_alloc`, `dma_map`, `dma_unmap` with explicit `TO_DEVICE` / `FROM_DEVICE` / `BIDIRECTIONAL` directions and strict lifetime tracking). Keep page-quarantine semantics if a device reset cannot be confirmed.
  - [VirtIO block](../src/projects/kernel/drivers/virtio_blk.c) uses the [DMA buffer API](../src/projects/kernel/dma.h) in identity-DMA profiles and reclaims pages only after reset is confirmed. Other drivers and dynamic IOMMU-backed mappings still need migration.
- [ ] **Implement AMD-Vi (IOMMU) DMA remapping.** Build on the existing ACPI IVRS parser in [acpi.c](../src/projects/kernel/acpi.c): initialize the Device Table, Command Buffer, and Event Log; build per-PCIe-device I/O page tables; enforce default-deny for unclaimed PCIe functions; and issue IOTLB invalidations before freeing unmapped DMA pages.
  - The single-unit Lenovo profile assigns static domains and denies DMA from unclaimed requester IDs reaching the unit. QEMU verifies the blocking table, successful xHCI I/O, and an out-of-domain fault. Lift the low-64-MiB and two-dynamic-requester limits, support dynamic TX-loan/user-page mappings without forcing copy fallback under `UEFI_AMDVI`, and complete physical validation ([cleanup.md](./cleanup.md#c14-wire-dmac-to-dynamic-amdvic-iova-mappings-and-iotlb-invalidation), C14).
- [ ] **Implement Intel VT-d (DMAR) DMA and Interrupt Remapping.** Parse ACPI `DMAR` tables on Intel hosts, configure Root/Context tables and second-level I/O page tables for strict per-device DMA isolation, and add Interrupt Remapping (IR) support for x2APIC MSI-X routing (lifting the `apic_id < 255` limit; see [cleanup.md](./cleanup.md#c15-lift-the-8-bit-apic-id-ceiling-apic_id--255-for-msi-x-on-x2apic-bare-metal), C15).
  - UEFI discovers and validates DMAR remapping-unit descriptors and reports interrupt-remapping capability. QEMU verifies discovery. Translation and interrupt remapping are not configured.
- [ ] **Add bare-metal multi-queue server/prosumer NIC drivers (deferred until needed).** Server/prosumer NICs with hardware RSS and multi-queue MSI-X (e.g., Intel `I210`/`I225`/`I226` or `82599`/`X550` `ixgbe`) will be added later as needed rather than blocking initial bare-metal deployment on existing RTL8168H hardware. When added, bind RX/TX queue *k* to CPU *k* via MSI-X, enable hardware IP/TCP checksum offload, and handle link up/down events cleanly without killing the server process.
- [ ] **Finish BKL decomposition on hot I/O paths and tune the bare-metal network dataplane.** Move `BOOT_NET_BATCH`, `BOOT_NET_IDLE`, `net_distribute`, DMA-loan translation, `BOOT_BLOCK_*`, and `BOOT_RANDOM` off `big_kernel_lock` using per-queue NIC/NVMe locks, per-`VmSpace` pinning locks, and per-CPU CSPRNG state ([cleanup.md](./cleanup.md#c8-decompose-big_kernel_lock-into-fine-grained-subsystem-locks), C8). On the dataplane, enable hardware RX/TX checksum and TSO/LSOv2 offloads, move off RTL8168H's 1 ms polling default and tiny 32/64 rings, add adaptive NAPI-style interrupt moderation / bounded busy-poll before `HLT`/`MWAIT`, and promote larger default TCP/server pools and per-core shared-nothing loops ([cleanup.md](./cleanup.md#c25-improve-bare-metal-network-dataplane-latency-and-throughput), C18 and C25).
- [ ] **Write an async bare-metal NVMe driver (and upgrade `virtio-blk` to async writable) with bibliographic dataset caching.** Implement PCIe NVMe with MSI-X and per-CPU Submission/Completion queues supporting asynchronous reads, writable blocks, and durable flush (`FLUSH` / FUA). Expose async block completions directly through Greenfield's `Io` event loop so Docs has crash-safe persistence on bare metal and cold GND/AGRIS reads do not stall warm HTTP requests on the same core.
  - VirtIO block supports async reads, writes, and flush in its opt-in test profile. The opt-in [NVMe driver](../src/projects/kernel/drivers/nvme.c) provides interrupt-routed async queues (CID-indexed depth 31) and `FLUSH` on one dedicated namespace. Multiboot and OVMF QEMU tests verify 512-byte and 4 KiB namespaces, and Docs replays committed edits after an abrupt QEMU stop and falls back when the newest journal bank is corrupted. Remaining: multi-controller and multi-namespace tolerance, deriving max transfer size from `CAP.MPSMIN` + `MDTS`, CPU-local queue submission affinity, controller reset/recovery on timeout, expanding GND's 2 MiB detail cache plus 2 MiB huge-page snapshot mappings, physical NVMe with active IOMMU, hard-power-cycle durability, and async cold GND/AGRIS reads in `Io` ([cleanup.md](./cleanup.md#c26-integrate-async-nvme-completions-and-scale-bibliographic-dataset-caching), C10 and C26).

**Done when:** on a bare-metal x86-64 host with IOMMU enabled, an unmapped DMA test is blocked and logged by AMD-Vi/VT-d, multi-queue NIC traffic scales across multiple CPUs via RSS + MSI-X, and Docs replays a durably persisted NVMe journal across a hard power cycle.

---

## Milestone 4: Internet-hardened TCP/IP stack

Harden [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) and [net_greenfield.c](../src/system/greenfield/net_greenfield.c) from a loopback/fixture implementation into a transport stack that survives hostile Internet traffic.

- [x] **Implement RFC 6528 cryptographic ISNs.** [TCP](../src/system/greenfield/tcp_greenfield.c) combines a monotonic clock with a SipHash-keyed IPv4 or IPv6 flow tuple for active and passive opens.
- [x] **Implement stateless SYN cookies.** Overflow beyond eight stateful handshakes uses a time-bucketed MAC and encodes MSS, window scale, and SACK permission without allocating a connection. Timestamp negotiation is omitted on the cookie path.
- [x] **Replace linear inbound flow lookup.** A keyed open-addressed table indexes a VM-backed pool of 48 connections. Per-core sharding remains deferred until the stack runs separate RSS-backed event loops.
- [x] **Separate lightweight `TIME_WAIT` stubs.** A bounded, set-associative cache holds receive/send sequence state independently of the connection and payload pools.
- [x] **Implement RFC 5961 blind in-window attack defenses.** Established connections require an exact sequence for resets and rate-limit challenge ACKs both per connection and per listener.
- [x] **Implement RFC 7323 Window Scaling and Timestamps / PAWS.** Negotiated flows can use a 128 KiB receive window; stale timestamped data is rejected.
- [x] **Verify SACK and congestion control under WAN loss.** The shaped host fixture exercises fast retransmit at 100 ms path RTT on a 1 Mbit/s link with 1% deterministic data-segment loss. It sustained 779 kbit/s, 87% of the 894 kbit/s lossless result on the same link.
- [x] **Add adversarial resource limits and non-fatal error handling.** Reassembly is bounded, zero-window stalls expire, and the Docs listener recovers after NIC and link faults without a process restart. Docs already bounds incomplete request time.
- [ ] **Root-cause and fix existing `ECONNRESET`s under concurrent load.** The isolated Ethernet gate passed 1,800 Docs requests on new connections at 600/s with zero resets. A reproduced port-forwarded reset had no matching SYN on the guest NIC; libslirp 4.9.7 uses a one-entry host listen backlog. This does not account for all forwarded resets or establish the cause of the historical AP comparison resets.
- [x] **Complete dual-stack IPv6 deployment support.** Isolated QEMU verifies inbound Docs HTTP without an IPv4 lease, SLAAC with duplicate address detection, address renewal and expiry, and outbound link-local and off-link TCP through neighbor discovery and a default router.
- [ ] **Finish independent protocol conformance.** Host protocol assertions and bounded libFuzzer/ASan/UBSan checks run locally; a longer local campaign completed 100.1 million inputs. The isolated QEMU wire checks pass, but the independent packetdrill suite still needs a runner that can drive Greenfield's TCP API rather than the host's POSIX sockets.

**Done when:** the fuzzing harness sustains 100M+ adversarial packet iterations with zero crashes/leaks/UB, packetdrill suites pass, SYN-flood and slowloris simulations against a live server keep healthy client p99 latency within budget with zero `ECONNRESET`s, and a WAN-emulated (100 ms RTT, 1% loss) client saturates expected bandwidth.

**Verification:** One local keep-alive run sustained 600 Docs requests/s with no errors; healthy-client p99 during the slow-client mix was 6.93 ms. The direct Ethernet new-connection run had a healthy-client p99 of 1.03 ms. Port-forwarded runs still reported resets, and the independent conformance and public-exposure gates remain open.

---

## Milestone 5: Defense in depth and attack-surface reduction

Reduce exploitability and blast radius when parsing untrusted network input.

- [ ] **Enable stack canaries (`-fstack-protector-strong`).** Build both kernel and userland with stack-smashing protection, seeding `__stack_chk_guard` from the kernel CSPRNG (per-CPU / per-process) and halting cleanly on violation.
- [ ] **Implement static PIE userland and user ASLR.** Compile userland ELF binaries as static PIE (`-fPIE -pie`), process `R_X86_64_RELATIVE` relocations in [elf.c](../src/projects/kernel/elf.c), and randomize `USER_IMAGE`, `USER_STACK`, `USER_ARGS`, and `USER_HEAP` base addresses from the CSPRNG on every process launch.
- [ ] **Adopt the x86-64-v2 guest baseline.** Validate the required features on the supported physical target and select a matching QEMU CPU profile before changing the compiler baseline.
- [ ] **Enable guest CET.** Use `-fcf-protection=full`, configure user CET and indirect branch tracking where supported, and allocate and switch guarded user shadow stacks per thread.
- [ ] **Implement KASLR in the UEFI boot path.** Build `kernel-uefi.elf` as relocatable PIE (removing the hardcoded `0x2000000` load address in [Makefile](../src/projects/kernel/Makefile) and [kernel.ld](../src/projects/kernel/kernel.ld)), randomize the kernel load slide in [src/system/uefi/loader.c](../src/system/uefi/loader.c), and randomize the `DIRECT_BASE` direct-map offset.
- [ ] **Enforce read-only post-init (`__ro_after_init`).** Remap GDT, IDT, syscall tables, IRQ dispatch tables, and boot configuration read-only (`~PTE_WRITE`) once initialization finishes.
- [ ] **Add process capability lockdown (pledge-like syscall sealing).** Add a one-way syscall allowing a server process to permanently revoke capabilities after startup—for example, locking out block reads, VM reservations, and network reconfiguration once a read-only snapshot and TLS credentials are loaded.
- [ ] **Add credential lifecycle, service resilience, and periodic CSPRNG reseeding.** Replace image-baked SSH keys (`ssh_keys.S`) and static raw `GFDOCST1` TLS block images with per-host provisioned, rotatable credentials (and add TLS or a documented TLS-termination path for GND); add service supervision/auto-restart (so exiting `init` or a server crash does not halt the machine) and NIC/NVMe reset-and-reinitialize recovery after DMA/timeout faults; and add periodic CSPRNG reseeding in [random.c](../src/projects/kernel/random.c) ([cleanup.md](./cleanup.md#c24-harden-credential-lifecycle-service-resilience-and-csprng-reseeding), C3 and C24).
- [ ] **Add bare-metal operability, crash diagnostics, and build consolidation.** Support persistent or remote crash dumps beyond the 64-line RAM `dmesg` ring, a hardware watchdog (ACPI WDAT/TCO) to recover from hangs, online dataset/binary updates without reflashing or rebooting, and consolidation of the combinatorial `KERNEL_*` build flags in [Makefile](../src/projects/kernel/Makefile) into coherent profiles so UEFI + GND/Docs + NVMe + TLS + PCIe NIC can be built together; migrate optional user SIMD from `FXSAVE` to `XSAVE`/AVX when vectorized search/crypto needs it, while keeping the current focus on servers with up to 16 hardware threads ([cleanup.md](./cleanup.md#c27-bare-metal-operability-xsaveavx-and-scheduler-scope), C27).
- [ ] **Document deferred CPU side-channel mitigations.** Keep KPTI (Meltdown) and full Spectre mitigations (`IBRS`/`STIBP`/retpoline) explicitly deferred while the kernel runs only first-party audited server binaries; mark them as mandatory prerequisites before hosting untrusted third-party code or VMs.

**Done when:** two consecutive boots show distinct randomized kernel and userland code/stack/heap addresses, deliberate stack-overflow and write-to-ro-after-init test triggers fault cleanly, and a server process running after capability lockdown receives `BOOT_INVALID` on revoked syscalls.

---

## Milestone 6: Bare-metal soak, audit, and public-exposure gate

Nothing above justifies exposing a Greenfield kernel host to the open Internet without sustained real-world verification.

- [ ] **Publish `SECURITY.md`.** State the current threat model, non-production status, and the exact milestones required before the warning can be lifted.
- [ ] **Run a 72-hour bare-metal soak test.** Serve Docs and GND/AGRIS on physical hardware with IOMMU active, mixed healthy clients, connection churn, simulated WAN loss/reordering, and synthetic SYN/slowloris/malformed-packet floods. Require zero panics, zero page leaks, zero quarantined-memory drift, and bounded p99 latency.
- [ ] **Audit the external attack surface.** Complete an independent review of the three public-facing parsers/boundaries: the freestanding TLS 1.3 implementation ([src/shared/tls/](../src/shared/tls/), [src/shared/crypto/](../src/shared/crypto/)), the TCP/IP stack, and the kernel syscall / `copy_from_user` boundary.

**Done when:** the 72-hour bare-metal soak passes with zero regressions, all automated fuzz/conformance suites pass in CI, and the audit findings for TLS, TCP, and the syscall boundary are closed.

---

## Open architecture decisions

These are design questions rather than defects. Each needs a written decision before the milestones that depend on it.

- [ ] **Make completion-based I/O the native network ABI.** [threading.md](./threading.md#io) defines I/O as submit/complete (`IoOp`). The kernel's block path already follows that shape (`BOOT_BLOCK_SUBMIT` / `BOOT_BLOCK_COLLECT`), but networking uses raw frame batches (`BOOT_NET_BATCH`) plus a readiness-style wait (`BOOT_NET_IDLE`), and the `Io` contract is emulated in userspace on top. Decide whether per-CPU shared submission/completion rings (one per NIC queue and owning loop) should replace the syscall-per-batch interface. This interacts with the AF_XDP-style UMEM item in [network.md](../src/projects/kernel/docs/network.md) and with per-core loops ([cleanup.md](./cleanup.md) C18).
- [ ] **Decide the role of the Multiboot boot path.** The default QEMU and [emulator](../src/projects/emu/) path is Multiboot 1: entry in 32-bit protected mode, a temporary identity map, the PIT for clock calibration, and legacy virtio transports in some fixtures. The stated primary target is bare-metal UEFI. Decide whether to keep Multiboot as a fast development harness, or to replace it with a 64-bit-only entry (PVH-like or a Greenfield-defined handoff) that both QEMU and the in-tree emulator implement, so that development builds stop exercising legacy paths the target never uses.
