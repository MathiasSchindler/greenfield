# Networking Acceleration Guide (Kernel, RTL8168H, and Hosted Servers)

This document describes practical networking optimizations for Greenfield—both
inside the x86-64 kernel (focusing on the Realtek RTL8168H physical NIC and
virtio-net guest transport) and in dedicated hosted server executables on Linux
(Docs, GND, AGRIS).

It is written as an implementation, testing, and measurement guide for
developers and LLMs working on the codebase.

---

## 1. Current Baseline and Hardware Boundaries

Greenfield's guest networking already resembles a lightweight userspace dataplane:

- The TCP/IP stack ([tcp_greenfield.c](../../../system/greenfield/tcp_greenfield.c),
  [net_greenfield.c](../../../system/greenfield/net_greenfield.c)) runs in ring 3
  over raw Ethernet frames via `BOOT_NET_BATCH` and `BOOT_NET_IDLE`
  ([kernel_boot.h](../../../shared/kernel_boot.h)).
- On virtio-net ([virtio_net.c](../drivers/virtio_net.c)), `EVENT_IDX`,
  IRQ-driven idle wait, and zero-copy TX DMA loans (`BOOT_NET_TX_PENDING` +
  page-free quarantine) are already implemented.
- On physical UEFI hardware, [rtl8168.c](../drivers/rtl8168.c) drives the
  Realtek RTL8168H (`10ec:8168`, rev `0x15`, XID `0x541`) with static DMA
  buffers (`.dma.rtl` and `.dma.rtl.tx` in [kernel.ld](../kernel.ld)) optionally
  isolated via [amdvi.c](../drivers/amdvi.c).

### Current RTL8168H Limitations in Software

- **Timer polling only:** [net.c](../net.c) returns `0` from `net_irq()` when
  RTL8168H is selected, and [rtl8168.c](../drivers/rtl8168.c) masks all device
  interrupts (`IRQ_MASK = 0`, `IRQ_COALESCE = 0`). Idle waits therefore wake on
  a 1 ms PIT timer.
- **Small rings:** `TX_COUNT = 32`, `RX_COUNT = 64`.
- **Software checksums and copies:** `CPLUS` explicitly clears `RxChkSum`
  (`0x20`), TX descriptors do not request hardware checksums or segmentation,
  and every frame is copied between user buffers, `endpoints[]`, and
  `rx_buffers`/`tx_buffers`.

### Fixed RTL8168H Silicon Limits

- **Single RX queue, single TX queue (1 GbE max, ~118 MiB/s):** RTL8168H does
  not support multi-queue RSS across AP cores. CPU 0 can still drive the NIC at
  1 GbE while APs execute read-only query workers ([query.c](../query.c)).
- **No hardware TLS offload:** Use CPU AES-NI + PCLMULQDQ (`KERNEL_DOCS_AES=1`)
  for 1 GbE TLS (a few percent of one modern core).

---

## 2. Recommended Order of Work

Implement and measure **one change at a time** so regressions are easy to
isolate:

| Priority | Change | Scope | Primary gain |
| ---: | --- | --- | --- |
| 1 | `TCP_NODELAY` on accepted sockets | Hosted Linux ([io_linux.c](../../../shared/io_linux.c)) | Eliminates 40 ms Linux Nagle + Delayed-ACK stalls |
| 2 | RTL8168H MSI + `IRQ_COALESCE` | Kernel ([rtl8168.c](../drivers/rtl8168.c), [net.c](../net.c), [entry.S](../entry.S), [scheduler.c](../scheduler.c)) | Sub-millisecond RTT, eliminates 1 kHz idle polling |
| 3 | Deeper RTL8168H rings (`256`/`256`) | Kernel ([rtl8168.c](../drivers/rtl8168.c), [kernel.ld](../kernel.ld), [amdvi.c](../drivers/amdvi.c)) | Absorbs microbursts without `tx_full` or RX drops |
| 4 | Hardware RX/TX IPv4+TCP+UDP checksum offload | Kernel + guest TCP ([rtl8168.c](../drivers/rtl8168.c), [tcp_greenfield.c](../../../system/greenfield/tcp_greenfield.c)) | Removes per-byte software checksum loops |
| 5 | XDP-style early drop in `rx_peek` | Kernel ([net.c](../net.c)) | Drops unwanted frames before endpoint copies |
| 6 | Scatter-gather TX + TSO/LSOv2 | Kernel + guest TCP | Reduces TX descriptor churn on multi-MSS responses |
| 7 | AF_XDP-style shared UMEM rings | Kernel + single owning service | True zero-copy dataplane while keeping AMD-Vi isolation |
| 8 | Thread-per-core `SO_REUSEPORT` loops | Hosted Linux servers (Docs/GND/AGRIS) | Scales to 10 GbE (100k–300k+ req/s) |

---

## 3. Kernel & RTL8168H Implementation Guides

### 3.1 MSI Interrupts and Hardware Interrupt Coalescing

**Goal:** Wake the halted boot CPU from `BOOT_NET_IDLE` on actual RTL8168H
RX/TX/link events instead of a 1 ms PIT polling timer, while coalescing IRQs
under sustained traffic.

**Files to modify:**
- [cpu_offsets.h](../cpu_offsets.h) / [cpu.h](../cpu.h): allocate a dedicated
  LAPIC vector (e.g., `RTL8168_VECTOR`), alongside `XHCI_VECTOR`.
- [entry.S](../entry.S) and [kernel.c](../kernel.c): add an IDT gate and entry
  stub mirroring `xhci_entry` (LAPIC EOI on ring-0 entry, `user_irq` on ring-3
  entry).
- [drivers/rtl8168.c](../drivers/rtl8168.c) & [drivers/rtl8168.h](../drivers/rtl8168.h):
  - Reuse or factor out `msi_program()` from [drivers/xhci.c](../drivers/xhci.c)
    into [pci.c](../pci.c) so both xHCI and RTL8168H share one verified MSI
    programming helper.
  - Note: [rtl8168.c](../drivers/rtl8168.c) currently checks in `supported()`
    that MSI/MSI-X are disabled at firmware handoff (`!(info->msi && ...)`).
    Keep that preflight check *before* claiming the NIC, then program MSI during
    `rtl_start()` and disable MSI in `stop_dma()`.
  - Implement `rtl8168_arm()` / `rtl8168_disarm()` / `rtl8168_ack()` (mirroring
    `virtio_net_*`): mask `IRQ_MASK` (`0x3c`) while actively polling/draining a
    batch, unmask `ROK | TOK | LinkChg` (and error/overflow bits as needed)
    before `hlt`, and re-check `rtl8168_rx_ready()` / `rtl8168_tx_ready()` after
    unmasking to prevent lost wakeups.
  - Program `IRQ_COALESCE` (`0xe2`, `IntrMitigate`) with a conservative value
    only when under load (or start at `0` for minimum latency, then benchmark
    non-zero coalescing values).
- [net.c](../net.c) & [scheduler.c](../scheduler.c):
  - Distinguish LAPIC MSI NICs from legacy PIC IRQ NICs in `wait_for_interrupt()`
    so an MSI-capable RTL8168H does **not** arm the 1 ms fallback PIT timer
    unless a TX timeout or explicit caller deadline exists.
  - Route `RTL8168_VECTOR` in `scheduler_interrupt()` to acknowledge `IRQ_STATUS`
    and write `*lapic_reg(LAPIC_EOI) = 0`.

**Invariants & pitfalls:**
- **Lost-wakeup race:** Always enable `IRQ_MASK`, issue a memory barrier + MMIO
  readback (posting flush), and re-check `rx_ready` / `tx_ready` *before*
  `interrupt_wait()`.
- **AMD-Vi interaction:** MSI writes target `0xfee00000` (LAPIC interrupt
  range). Verify against the AMD-Vi DTE (`IntTabLen = 0`, unremapped interrupt
  passthrough) and check `amdvi_report_events()` after enabling MSI on physical
  hardware so no IOMMU interrupt-remapping faults occur.
- **Clean shutdown:** Mask `IRQ_MASK = 0` and disable PCI MSI enable bit in
  `stop_dma()` before disabling bus mastering.

**How to test & measure:**
- Unit test ring/mask/reset logic in [rtl8168-check.c](../tests/rtl8168-check.c)
  via `make -C src/projects/kernel kernel-rtl8168-check`.
- On physical hardware or VFIO ([rtl8168-vfio-lenovo.sh](../tests/rtl8168-vfio-lenovo.sh)):
  - Run `ping` and `netbench` against a direct peer ([rtl8168-peer.py](../tests/rtl8168-peer.py))
    and inspect `netinfo` / `nettraffic`.
  - **Success metrics:** `polling_wakes` drops to `0` during idle/light traffic,
    `irq_waits` rises, `interrupts` matches bursts, and `ping` median RTT drops
    below 0.5 ms on a direct link.

---

### 3.2 Deeper RTL8168H Descriptor Rings

**Goal:** Increase `TX_COUNT` and `RX_COUNT` in [drivers/rtl8168.c](../drivers/rtl8168.c)
(currently `32` and `64`) toward `256`/`256` (hardware maximum is `1024`).

**Invariants & pitfalls:**
- **Image size & AMD-Vi window check:** Because `rx_buffers` and `tx_buffers`
  live in `.bss` (`.dma.rtl` and `.dma.rtl.tx`), check two linker/IOMMU limits:
  1. [kernel.ld](../kernel.ld) asserts `__image_end - __image_start <= 2M` for
     UEFI builds. `256 * 2048` bytes = 512 KiB per direction (1 MiB total),
     which may push the UEFI image past 2 MiB unless buffers are moved to
     `vm_reserve_low_pages()` (like AMD-Vi tables) or the UEFI loader limit is
     revisited.
  2. [amdvi.c](../drivers/amdvi.c) assumes each driver's DMA image spans at most
     two 2 MiB page-table windows (`3 * count` pages in `amdvi_start()`). Verify
     the exact page-table pool count if DMA regions grow or move out of `.bss`.
- Keep `rx_dma.padding` immediately after `rx_dma.ring` so the ring-overrun
  canary in `rx_ring_ok()` continues to work.

**How to test & measure:**
- Build with `KERNEL_PROFILE=lenovo` and `KERNEL_PROFILE=lenovo-amdvi` to verify
  linker assertions pass.
- Run `make -C src/projects/kernel kernel-rtl8168-check`.
- Under burst load (`netbench` or HTTP load against guest `docs`), verify
  `tx_full` (`BOOT_NET_TX_FULL`) drops to `0` and `rx_rejected` / packet loss
  does not increase.

---

### 3.3 Hardware IPv4 / TCP / UDP Checksum Offload (RX & TX)

**Goal:** Offload IPv4 header and TCP/UDP payload checksums to RTL8168H silicon
so [tcp_greenfield.c](../../../system/greenfield/tcp_greenfield.c) and
[net_greenfield.c](../../../system/greenfield/net_greenfield.c) do not scan
every payload byte in software.

**Files to modify:**
- [shared/kernel_boot.h](../../../shared/kernel_boot.h): add a compact offload
  flag field (e.g., `u16 flags` or bits packed into reserved/padding space of
  `BootNetFrame`, preserving `_Static_assert` and alignment):
  - RX flags: `BOOT_NET_RX_IP_OK`, `BOOT_NET_RX_L4_OK`.
  - TX flags: `BOOT_NET_TX_IP_CSUM`, `BOOT_NET_TX_TCP_CSUM`,
    `BOOT_NET_TX_UDP_CSUM`.
- [drivers/rtl8168.c](../drivers/rtl8168.c):
  - **RX:** Set `RxChkSum` (`1u << 5`) in `CPLUS` (`0xe0`). In `rtl8168_rx_peek`,
    decode the RTL8168H RX descriptor protocol/failure bits (`ProtoID`, `IPF`,
    `UDPF`, `TCPF`). Only set `BOOT_NET_RX_IP_OK` / `BOOT_NET_RX_L4_OK` when
    hardware explicitly confirms the protocol matched and the failure bit is `0`
    (never treat "not checked" as valid).
  - **TX:** When TX offload flags are requested, set the RTL8168H C+ descriptor
    checksum bits (`IPCS`, `TCPCS`, `UDPCS` in `options`, noting that RTL8168H
    uses `opts2` / descriptor `options` word—verify exact bit positions for XID
    `0x541` against Linux `r8169_main.c` `TxIPCS_C`/`TxTCPCS_C`/`TxUDPCS_C` and
    test on real silicon). When TCP/UDP TX checksum offload is used, software
    still writes the pseudo-header partial sum into the L4 checksum field (or
    `0` depending on NIC revision—**verify empirically with a peer packet
    capture!**).
- [system/greenfield/tcp_greenfield.c](../../../system/greenfield/tcp_greenfield.c):
  - On RX, skip `checksum(...)` only when the corresponding `BOOT_NET_RX_*_OK`
    bit is set; always fall back to software verification otherwise (preserving
    virtio-net compatibility automatically).
  - On TX, query NIC offload capability (e.g., via `BOOT_NET_INFO` or a flag
    from `BOOT_NET_OPEN`) before omitting software checksums.

**Invariants & pitfalls:**
- **Silent corruption risk:** Never ship TX checksum offload without verifying
  every emitted packet on a peer host with `tcpdump -vvv` / kernel checksum
  validation (`bad_checksums == 0` on both sides).
- **VLAN / IPv4 options / fragments:** Only set TX offload flags for standard
  20-byte IPv4 headers without fragmentation. Keep software fallback for
  unusual packets.

**How to test & measure:**
- Add descriptor-bit unit tests in [rtl8168-check.c](../tests/rtl8168-check.c).
- Verify virtio-net still passes `make -C src/projects/kernel kernel-net-check`,
  `kernel-network-check`, and `kernel-docs-check`.
- On RTL8168H, run sustained HTTP/HTTPS transfers against `docs` and compare
  throughput (MiB/s) and CPU ticks (`cpuinfo` / `top` / `/net-health`) before
  and after, confirming `bad_checksums == 0`.

---

### 3.4 Scatter-Gather TX and Hardware TSO / LSOv2

**Goal:** Eliminate the TX body copy in `rtl8168_queue()` and let RTL8168H
segment multi-MSS TCP responses in hardware.

**Design steps:**
1. **Scatter-gather first (no TSO yet):**
   - Split a frame across two TX descriptors: descriptor 0 (`DESC_FIRST`,
     Ethernet+IP+TCP header in `.dma.rtl.tx`) and descriptor 1 (`DESC_LAST`,
     payload span).
   - **AMD-Vi constraint:** Under `UEFI_AMDVI`, arbitrary userland heap pages
     are *not* mapped in the RTL8168H IOMMU domain. Only use scatter-gather
     directly on user pages if they come from a pre-registered DMA pool mapped
     into the RTL8168H domain (see Section 3.6), or keep copying into
     `.dma.rtl.tx` when AMD-Vi is active.
2. **TSO / LSOv2 second:**
   - Extend `BootNetFrame` (or add a dedicated TSO send descriptor) with an
     `mss` field and payload size up to e.g. 16 KiB.
   - Program RTL8168H `LGSEN` + MSS bits in the TX descriptor (verify exact
     RTL8168H XID `0x541` LSOv2 bit layout against `r8169` and test with
     `tcpdump` on a peer).
   - Update `tcp_greenfield.c` to coalesce contiguous response payload up to
     `min(cwnd, snd_wnd, 16 KiB)` into a single TSO submission.

**How to test & measure:**
- Verify retransmission, partial ACK, and window-shrinking behavior under
  [network-churn-check.mjs](../tests/network-churn-check.mjs) and
  [docs-network-bench.mjs](../tests/docs-network-bench.mjs) (`KERNEL_NETWORK_ADVERSE=1`).
- Measure `tx_kicks`, `tx_completed`, and `assetMiBs` on 10–64 KiB responses.

---

### 3.5 XDP-Style Early Filtering in `rx_peek`

**Goal:** Drop unwanted or malformed frames inside [net.c](../net.c) directly
from the NIC RX ring before allocating/copying into `endpoints[]` or waking
userland.

**Where it fits:**
- [net.c](../net.c) already calls `NIC(rx_peek, &p)`, computes
  `net_packet_key(p, n)`, and drops frames with no matching bound endpoint
  before copying.
- Strengthen this path as an explicit early-drop stage:
  - Reject truncated Ethernet/IPv4/L4 frames, invalid IPv4 header lengths,
    non-local destination MACs (unless broadcast ARP), and unsolicited UDP/TCP
    ports immediately with zero copies.
  - Optional: add a small per-endpoint or global rate counter in
    `BootNetTraffic` (`early_drops`) so `nettraffic` and `/net-health` report
    dropped flood traffic without waking userland tasks.

**How to test & measure:**
- Flood the guest with unmatched UDP/TCP frames from a host script while running
  an HTTP benchmark in parallel; measure `endpoint_drops`, `early_drops`, and
  HTTP p99 latency stability.

---

### 3.6 AF_XDP / Netmap-Style Shared UMEM Rings (Kernel Bypass)

**Goal:** Eliminate per-packet syscall copies (`BOOT_NET_BATCH` ↔ `endpoints[]`
↔ driver rings) for a dedicated network server (such as `docs` or `agris`) while
**keeping the kernel in charge of BAR2 MMIO, PCI reset, MSI, and AMD-Vi**.

**Architecture:**
1. **Dedicated DMA UMEM region:**
   - Reserve a physically contiguous low-memory pool (e.g., 2–4 MiB via
     `vm_reserve_low_pages()` or a dedicated linker section) split into fixed
     2 KiB packet frames + two cache-line-aligned SPSC ring headers (RX fill/done
     and TX submit/complete).
   - Map this UMEM into:
     - the single owning capability-gated ring-3 process (e.g., a new
       `IMAGE_NET_RING` flag in [boot_image.h](../boot_image.h)), and
     - the RTL8168H AMD-Vi domain in [uefi_platform.c](../uefi_platform.c) /
       [amdvi.c](../drivers/amdvi.c) (so the NIC still cannot touch kernel
       memory or any other process).
2. **Syscall interface (minimal):**
   - `BOOT_NET_RING_MAP`: binds the single exclusive owner and maps the UMEM +
     SPSC rings into a fixed virtual address range; returns ring geometry.
   - `BOOT_NET_RING_SYNC` (or reuse `BOOT_NET_IDLE`): kernel validates ring
     indices (bounds-checking every slot index so userland cannot supply
     arbitrary physical addresses!), posts TX descriptors, reaps completions,
     refills RX descriptors, and optionally sleeps until MSI or deadline.
3. **Why AF_XDP-style instead of raw ring-3 BAR2 DPDK:**
   - Userland never touches PCI config, BAR2 MMIO, or raw physical descriptor
     addresses.
   - Reset, link-change detection, TX-stall recovery, and page reclamation on
     process exit remain 100% under kernel control.
   - Only one syscall per batch (or only when going idle) is needed—sufficient
     to saturate 1 GbE (and later 10 GbE) easily.

**Invariants & pitfalls:**
- **Exclusive ownership:** Allow at most one process to attach the UMEM ring;
  teardown must quiesce/drain the NIC before unmapping or reusing UMEM pages.
- **No physical addresses from userland:** Ring entries pass *frame slot indices*
  (`0 .. N-1`), never physical addresses. The kernel translates slot indices to
  pre-validated UMEM physical addresses.
- **Memory ordering:** Use `load_acquire` / `store_release` on ring head/tail
  indices and keep producer/consumer indices on separate cache lines.

**How to test & measure:**
- Verify clean process exit, fault isolation (kill the owning process with a
  deliberate page fault mid-transfer and assert `vm_all_pages_reclaimed()`), and
  AMD-Vi zero-event logs (`amdvi_report_events()`).
- Compare `docs` throughput, CPU usage, and latency between `BOOT_NET_BATCH`
  and shared UMEM rings under identical workloads.

---

## 4. Dedicated Hosted Server Software (Linux 1 GbE → 10 GbE)

When running Greenfield applications natively on Linux (such as `docs_server`,
`gnd-server`, or a future `agris-server`), the biggest wins are in the hosted
I/O layer rather than kernel drivers:

### 4.1 Immediate Fix: Set `TCP_NODELAY` in `io_linux.c`

**Problem observed in benchmarks on Linux x86-64:**
- [io_linux.c](../../../shared/io_linux.c) currently does not set `TCP_NODELAY`
  on accepted sockets (`IO_ACCEPT`).
- Back-to-back small `send()` calls (multi-editor WebSocket broadcasts, small
  reconnect replays, and multi-record TLS responses like `HTTPS GET /`) hit
  Linux's 40 ms Nagle + Delayed-ACK stall (`TCP_DELACK_MIN`), collapsing:
  - multi-editor WebSocket throughput from ~8,600 edits/s (1 editor) to ~99–269
    edits/s (~41 ms p50/p95), and
  - native `HTTPS GET /` keep-alive from thousands of req/s down to ~188 req/s
    (~41 ms p50).

**Implementation:**
- Add `SYS_SETSOCKOPT` to [linux.h](../../../shared/linux.h) (`54` on x86-64,
  `208` on AArch64).
- In [io_linux.c](../../../shared/io_linux.c), immediately after `accept4`
  succeeds in `attempt()`, set `TCP_NODELAY = 1` (`IPPROTO_TCP = 6`,
  `TCP_NODELAY = 1`).
- Optionally set `SO_REUSEADDR = 1` on the listening socket in
  `io_listen_loopback()` (and `SO_REUSEPORT = 1` when scaling across worker
  threads below).
- Where a response consists of HTTP headers + body, continue using `sendmsg`
  with a 2-element `IoVec` (already implemented in `IO_SEND`!) so headers and
  body go out in a single syscall without Nagle.

**How to verify:**
- Re-run `make OS=linux ARCH=x86_64 docs-bench` (both default and
  `DOCS_BENCH_ARGS="--reuse --adaptive"`).
- Verify multi-editor p95 drops from ~41 ms to < 2 ms, reconnect backlog=64
  drops from ~42 ms to < 2 ms, and native `HTTPS GET /` jumps from ~188 req/s
  into the thousands.

### 4.2 Thread-Per-Core `SO_REUSEPORT` Event Loops (10 GbE Path)

- Today [gnd/server.c](../../gnd/server.c) runs **one** `epoll` loop that hands
  batches to `par_for`. At 10 GbE (~100k–300k req/s), the single I/O thread
  becomes the bottleneck.
- For 10 GbE on a multi-core Linux host with an RSS-capable NIC (Intel
  X520/X550/X710 or Mellanox ConnectX-4+):
  - Spawn `N` independent worker threads (one per core).
  - Each thread opens its own listening socket with `SO_REUSEPORT`, its own
    `epoll` (or `io_uring`) queue, its own bounded socket table (256–1,024
    slots), its own scratch arena, and its own local 2-hit response cache.
  - All threads share only the immutable read-only `mmap` snapshot—zero locks,
    matching [memory.md](../../../../docs/memory.md) Rule M4.
- Keep the entire snapshot resident in RAM on 32 GiB+ hosts (`MAP_POPULATE` or
  a startup touch pass) so event-loop threads never stall on NVMe page faults.

### 4.3 TLS 1.3 at High Throughput and Connection Churn

- **Bulk record crypto:** Wire [aes_x86_64.S](../../../shared/crypto/aes_x86_64.S) (AES-NI +
  PCLMULQDQ, already used by `KERNEL_DOCS_AES=1`) into hosted x86-64 Linux
  builds so AES-128-GCM runs at 3–5 GB/s per core instead of portable software
  AES.
- **Handshake rate:** RSA-2048 signing saturates around ~125 handshakes/s per
  core. For high-churn public endpoints, add ECDSA P-256 signing and TLS 1.3
  session ticket resumption (or terminate public TLS in front of loopback).

### 4.4 Future Bare-Metal 10 GbE Path in Greenfield

If Greenfield later targets a PCIe 10 GbE NIC bare-metal:
- Prefer an **Intel 82599 (`ixgbe`)** card (public datasheet, straightforward
  descriptors, hardware RSS, MSI-X, IP/TCP checksum offload, and TSO).
- Give each AP core its own RX/TX queue pair, MSI-X vector, TCP state table, and
  read-only snapshot mapping so packet RX, TCP, TLS (with AES-NI), and query
  execution scale linearly across cores without cross-CPU locks.

---

## 5. Testing and Measurement Playbook

Every networking change should be verified at three levels before merging:

### 5.1 Correctness Gates

```sh
# Kernel RTL8168 host unit tests (registers, descriptor layout, rings, stalls)
make -C src/projects/kernel kernel-rtl8168-check

# Kernel virtio-net + TCP/IP + Docs + churn tests in QEMU
make -C src/projects/kernel kernel-net-check
make -C src/projects/kernel kernel-network-check
make -C src/projects/kernel kernel-docs-check
make -C src/projects/kernel kernel-churn-check

# UEFI + AMD-Vi / Lenovo profiles (build + QEMU verification)
make -C src/projects/kernel KERNEL_PROFILE=lenovo kernel
make -C src/projects/kernel KERNEL_PROFILE=lenovo-amdvi kernel

# Hosted Linux Docs correctness & TLS interop
make OS=linux ARCH=x86_64 docs-check
make OS=linux ARCH=x86_64 docs-tls-check
```

### 5.2 Reproducible Benchmarks

- **Kernel virtio-net regression comparison** (baseline vs. candidate image):
  ```sh
  node src/projects/kernel/tests/docs-network-bench.mjs \
      path/to/baseline.bin path/to/candidate.bin 3
  ```
  Also run with `KERNEL_NETWORK_ADVERSE=1` and `KERNEL_NETWORK_TURNOVER=1`.
- **Hosted Docs latency, throughput & WebSocket sync:**
  ```sh
  make OS=linux ARCH=x86_64 docs-bench
  make OS=linux ARCH=x86_64 docs-bench DOCS_BENCH_ARGS="--reuse --adaptive"
  ```
- **Hosted GND / AGRIS search & random-walk tail latency:**
  ```sh
  node src/projects/gnd/bench.mjs http://127.0.0.1:18084 2000 8 path/to/snapshot --prefix-tail
  ```
- **Physical RTL8168H link load & latency:**
  Use [rtl8168-peer.py](../tests/rtl8168-peer.py) on a directly connected peer
  with the `KERNEL_UEFI_RTL8168_TEST=1` (`rtl8168 load`) and
  `KERNEL_PROFILE=lenovo-amdvi` (`netbench`, `nettraffic`, `netinfo`) builds.

### 5.3 Metrics to Record Before and After Every Change

Always capture and compare the full set—never optimize throughput at the
expense of hidden errors, timer storms, or memory growth:

1. **Throughput:** `req/s` and `MiB/s` at concurrency `c = 1, 4, 8` (and higher
   for hosted `SO_REUSEPORT` servers), across small (`/health`), medium
   (`/edit.wasm` ~3.5 KiB), and larger (`/` ~10 KiB) payloads.
2. **Latency distribution:** `p50`, `p95`, and `p99` in ms (watch specifically
   for 40 ms delayed-ACK cliffs on Linux or 1 ms PIT-polling floors on
   RTL8168H).
3. **Interrupt & wake efficiency:** `interrupts`, `irq_waits`, `timer_waits`,
   `polling_wakes`, `rx_kicks`, `tx_kicks`, `idleTimerArms`.
4. **Ring & protocol health:** `tx_full`, `tx_resets`, `endpoint_drops`,
   `rx_rejected`, `rx_ring_faults`, `bad_checksums`, `tx_deferrals`, and
   `amdvi_report_events()` (must stay at 0 faults).
5. **Resource stability:** Process `VmRSS` (hosted) or `meminfo` `MemUsed` /
   `MemPeakUsed` / `MemQuarantined` and `all allocated pages reclaimed` at exit
   (kernel).
