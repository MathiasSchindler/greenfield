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

- **Timer polling by default:** RTL8168H uses a 1 ms PIT fallback unless
  `KERNEL_RTL8168_MSI=1` is set and the device's MSI capability can be
  enabled. The MSI build still leaves hardware coalescing disabled.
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
| 1 | `TCP_NODELAY` inherited by accepted sockets | Hosted Linux ([io_linux.c](../../../shared/io_linux.c)) | Avoids the observed 40 ms Nagle/delayed-ACK stalls |
| 2 | RTL8168H MSI and bounded RX draining | Kernel ([rtl8168.c](../drivers/rtl8168.c), [net.c](../net.c), [scheduler.c](../scheduler.c)) | Removes idle polling and reduces stalls under competing ingress |
| 3 | Measure hardware coalescing and ring depth | Kernel ([rtl8168.c](../drivers/rtl8168.c), [kernel.ld](../kernel.ld), [amdvi.c](../drivers/amdvi.c)) | Absorb bursts only where counters show descriptor pressure |
| 4 | Hardware RX/TX IPv4+TCP+UDP checksum offload | Kernel + guest TCP ([rtl8168.c](../drivers/rtl8168.c), [tcp_greenfield.c](../../../system/greenfield/tcp_greenfield.c)) | Removes per-byte software checksum loops |
| 5 | XDP-style early drop in `rx_peek` | Kernel ([net.c](../net.c)) | Drops unwanted frames before endpoint copies |
| 6 | Scatter-gather TX + TSO/LSOv2 | Kernel + guest TCP | Reduces TX descriptor churn on multi-MSS responses |
| 7 | AF_XDP-style shared UMEM rings | Kernel + single owning service | True zero-copy dataplane while keeping AMD-Vi isolation |
| 8 | Thread-per-core `SO_REUSEPORT` loops | Hosted Linux servers (Docs/GND/AGRIS) | Scales to 10 GbE (100k–300k+ req/s) |

---

## 3. Kernel & RTL8168H Implementation Guides

### 3.1 MSI Interrupts and Hardware Interrupt Coalescing

`KERNEL_RTL8168_MSI=1` uses the PCI MSI helper shared with xHCI
([pci.c](../pci.c)) and gives RTL8168H a separate LAPIC vector. The
[driver](../drivers/rtl8168.c) arms RX and link events before sleeping and
arms TX completion events only while a writer is blocked. It masks and
acknowledges events on wake. The [scheduler](../scheduler.c) rechecks RX
and pending MSI work after arming and retains real deadlines, but no
longer uses the 1 ms polling fallback while MSI is active.

`KERNEL_RTL8168_RX_BATCH=1` additionally lets the idle scheduler drain up to
eight frames that cannot wake a waiting program, instead of revisiting all
waiters after each unrelated frame. It stops on the first delivery to an
endpoint. Compare the two MSI builds before trying new ring sizes or
hardware coalescing.

**Invariants & pitfalls:**
- **Lost-wakeup race:** Always enable `IRQ_MASK`, issue a memory barrier + MMIO
  readback (posting flush), and re-check `rx_ready` / `tx_ready` *before*
  `interrupt_wait()`.
- **AMD-Vi interaction:** MSI writes target `0xfee00000` (LAPIC interrupt
  range). Verify against the AMD-Vi DTE (`IntTabLen = 0`, unremapped interrupt
  passthrough) and check `amdvi_report_events()` after enabling MSI on physical
  hardware so no IOMMU interrupt-remapping faults occur.
- **Driver stop:** Mask `IRQ_MASK` and disable PCI MSI before fencing DMA.
- **Rollout:** The MSI and batch options are opt-in. The AMD-Vi image builds,
  but still needs a bare-metal interrupt and DMA validation run.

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
  1. [kernel.ld](../kernel.ld) asserts `__image_end - __image_start <= 3M` for
     UEFI builds. `256 * 2048` bytes = 512 KiB per direction (1 MiB total),
     which may push the UEFI image past 3 MiB unless buffers are moved to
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

### 4.1 Hosted Linux: `TCP_NODELAY`

Back-to-back small writes (WebSocket broadcasts, reconnect replays, or
multiple TLS records) can stall for about 40 ms when Nagle's algorithm
waits for a delayed ACK. [The Linux I/O backend](../../../shared/io_linux.c)
sets `TCP_NODELAY` once on the IPv4 loopback listener. Accepted sockets
inherit it, with no extra syscall on accept. Keep using `sendmsg` for a
plaintext HTTP header and body that are ready together; disabling Nagle
does not make separate writes free.

Use `make OS=linux ARCH=x86_64 docs-bench` and repeat with
`DOCS_BENCH_ARGS="--reuse --adaptive"`. For the multi-record HTTPS/WSS
case, append `--tls CHAIN.der KEY.der` and point `NODE_EXTRA_CA_CERTS`
at the benchmark certificate. Compare HTTP request rate, edit ACK and peer
delivery percentiles, and reconnect latency separately from journal sync.

On this Lenovo, a Linux x86-64 loopback before/after run used HTTPS/WSS,
keep-alive, and adaptive group commit. A single HTTPS client went from
48 to 1,052 mixed HTML/Wasm requests/s and from 41.79 to 1.15 ms p95.
With four editors, durable ACK p95 dropped from 43.48 to 1.90 ms.
A 64-record WSS reconnect went from 53.31 to 11.73 ms p95, including
the full TLS handshake. At eight concurrent HTTPS clients the p99
remained near 60 ms even with `TCP_NODELAY`; this does not remove every
tail-latency bottleneck. These are loopback measurements, not cable or
production results.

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
make -C src/projects/kernel kernel-net-ap-check
make -C src/projects/kernel kernel-net-flow-check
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

#### Latency and SMP experiments

The following comparisons ran in x86-64 QEMU TCG on an ARM64 host, not on
physical NIC or NVMe hardware.

| Change | Result | Remaining boundary |
| --- | --- | --- |
| GND `--loops=N` | At 1,200 offered requests/s, a clean run served all 900 requests at 1/2/4 loops with p99 3.17/2.49/2.94 ms. Another pass reached only 600/900/1,200 without shedding. | These are short fixed-client trials with a 20 ms budget, not sustained capacity or evidence of linear scaling. |
| Pinned VirtIO queue polling | AP polls now drain and rearm their owned RX queue. AP receive, same-port TCP and production GND passed on the isolated single-queue backend. One instrumented run recorded 0, 5,601 and 8,503 contended BKL acquisitions over the full 1/2/4-loop fixtures, respectively; the widths did not all reach the same final rate. | The ring changes and reset still use the BKL. This backend did not exercise multi-queue RSS. |
| Bounded RX wake preference | Under two compute competitors on the same AP, FIFO mean ready-to-run time was 6.29–6.97 ms versus about 13 us with preference. UDP round-trip p99 was 7.56–8.79 versus 1.37–1.42 ms. Both competitors kept making progress. | Applies only to a receive wake with another thread already runnable on that AP; it does not change all quanta. |
| VM mapping lock | In one paired 16-vCPU churn run, AP BKL acquisitions fell from 496 to 0; elapsed churn was 153M versus 159M guest TSC ticks. | This is one address space and not a latency improvement by itself. DMA-, block- and shared-query-capable spaces still use the BKL. |
| IRQ-backed block waits | Twelve throttled reads took about 159–160 ms total with either policy. VirtIO/NVMe polling entered the wait loop 52,873/41,386 times; the IRQ builds made 11 sleeps and no busy polls. With the compact GND snapshot throttled to 64 KiB/s, cold p99 was about 244–258 ms at every width. Across two runs, warm p99 was 133–258 ms at one loop, 2.15–32.43 ms at two and 2.46–2.65 ms at four. | GND still blocks the requesting loop on a cold read. Its other loops can serve warm requests. No physical NVMe result. |

```sh
make kernel-gnd-latency KERNEL_CPUS=4 KERNEL_TIMEOUT=70 \
    GND_SNAPSHOT=build/gnd/gnd-compact.gnd
KERNEL_NET_AP_COMPETE=1 make kernel-net-ap-check KERNEL_NET_WAKE_FIFO=1
KERNEL_NET_AP_COMPETE=1 make kernel-net-ap-check
make kernel-smp-check KERNEL_CPUS=16 KERNEL_TIMEOUT=60 KERNEL_VM_BKL=1
make kernel-smp-check KERNEL_CPUS=16 KERNEL_TIMEOUT=60
make kernel-block-check KERNEL_CPUS=4 KERNEL_TIMEOUT=60 KERNEL_BLOCK_BUSY_POLL=1
make kernel-block-check KERNEL_CPUS=4 KERNEL_TIMEOUT=60
```

Use `KERNEL_BLOCK_TEST=nvme` for the NVMe pair. Compare zero-shed offered
rates, not just p99 of completed requests. The GND ladder caps each
plateau at 900 offers; the 1,200/s sample lasts about 0.75 seconds.

#### Transport fixtures

- **Pinned AP receive wakes:** `make kernel-net-ap-check` boots four
  QEMU vCPUs and sends 24 Ethernet bursts, each containing ten unmatched
  UDP frames followed by a request for each of three pinned workers.
  CPU 1 owns the single VirtIO RX queue. The test checks direct handoffs,
  repolls beyond the receive budget, all 72 replies, and no leaked pages
  when the guest shuts down. Its p99 is fixture round-trip time, not
  HTTP latency or a hardware line-rate measurement.
- **Same-port HTTP flow affinity:** `make kernel-net-flow-check` holds the
  QEMU topology at four vCPUs and varies the listener group over one, two
  and four workers. Each width handles 128 requests in batches of four.
  The fixture includes IPv4 and IPv6, a repeated SYN on each flow, and an
  ICMP error quoting the outgoing segment. The fixture's p99 measures
  GET-to-response, not connect time. The reported rate includes fixture
  pacing and is not server capacity. The production TCP runtime is not
  used by this test. Across three serial TCG runs, median p99 was
  0.44, 0.75 and 0.85 ms at one, two and four workers, respectively.
  All runs served every request and used every configured worker. This
  small workload did not benefit from more workers.
- **Kernel virtio-net regression comparison** (baseline vs. candidate image):
  ```sh
  node src/projects/kernel/tests/docs-network-bench.mjs \
      path/to/baseline.bin path/to/candidate.bin 3
  ```
  Also run with `KERNEL_NETWORK_ADVERSE=1` and `KERNEL_NETWORK_TURNOVER=1`.
- **Guest TCP first-flight experiment:** Build the baseline as usual,
  then run `make -C src/projects/kernel KERNEL_TCP_FAST_START=1 kernel`.
  Its image is `build/kernel/x86_64/tcp-fast-start/kernel.bin`, separate
  from the two-segment default. On an accepted connection, the experiment
  permits eight MSS-sized segments (one network batch) before the first
  data ACK, within the [RFC 6928](https://www.rfc-editor.org/rfc/rfc6928.html#section-2)
  upper bound for the supported Ethernet MTU. The peer's advertised window
  still caps the flight. A retransmitted SYN-ACK falls back to one segment;
  outbound connections retain the default initial window. Use
  `kernel-churn-check KERNEL_TCP_FAST_START=1` to check those cases on
  the wire before comparing web latency. Treat the larger burst as
  experimental until measured on the physical link.
- **Guest path-MTU recovery:** After learning a smaller path MTU, the
  stack retransmits the outstanding flight in bounded batches instead of
  waiting for an ACK after every resized segment. Recovery keeps the same
  highest sequence sent, respects the peer and congestion windows, and
  waits for the old flight to be acknowledged before sending new data.
  `kernel-network-check` withholds the first ACK after an ICMP
  fragmentation-needed reply to verify that the second resized segment
  still arrives. The fixture also checks recovery without ICMP and keeps a
  separate UDP queue full until the HTTP peer confirms receipt.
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

#### Guest A/B result

The final guest candidate (batched MTU recovery plus the optional larger
first flight) was compared against the original image in five alternating
QEMU TCG trials per link mode. Values below are medians of each trial's
reported metrics; no asset requests failed.

| Virtio link | Asset p99, original to candidate | Edit p99, original to candidate | Asset MiB/s, original to candidate |
| --- | --- | --- | --- |
| Normal | 4.20 to 4.56 ms | 5.10 to 4.59 ms | 5.22 to 5.43 |
| 4 ms link buffering | 34.68 to 25.94 ms | 19.97 to 16.13 ms | 0.90 to 0.90 |

The buffered link benefits, but on the normal link asset p99 increased
and TX deferrals rose from 91 to 109. Leave the larger flight opt-in.
The next check is a matched physical run at idle, 470 Mb/s, and near the
highest stable load, with the original two-segment window as the control.

### 5.3 Linux Direct-Cable Reference

The Lenovo's onboard RTL8168H (`eno1`, `10.203.17.2/30`) is connected
directly to a Linux peer (`10.203.17.1/30`) at 1000BASE-T full duplex.
The USB NIC remains the Internet uplink. The peer's C UDP reflector
(`~/greenfield-reflector/udp-reflector`) binds only to the direct-link
address on port 18444 and echoes only the Lenovo's packets. The tests use
a single bulk TCP flow in one direction at a time, with or without a
sender pacing cap.

| TCP pacing target | Lenovo to peer: goodput / UDP p99 | Peer to Lenovo: goodput / UDP p99 |
| --- | --- | --- |
| Idle | — / 1.15–1.21 ms RTT overall | — |
| 470 Mb/s | 469.9 Mb/s / 0.96 ms | 470.0 Mb/s / 0.92 ms |
| 845 Mb/s | 845.0 Mb/s / 1.02 ms | 844.8 Mb/s / 0.95 ms |
| 900 Mb/s | 899.6 Mb/s / 0.82 ms | 899.3 Mb/s / 0.98 ms |
| 925 Mb/s | 924.9 Mb/s / 0.96 ms | 924.8 Mb/s / 1.05 ms |
| 935 Mb/s | 932.2 Mb/s / 1.64 ms | 934.9 Mb/s / 0.92 ms |
| Unlimited | 936.6 Mb/s / 2.57 ms | 941.0 Mb/s / 2.56 ms |

The table uses 1472-byte UDP payloads, pooled RTT percentiles, and median
receiver-confirmed TCP goodput across two or three short trials per rate.
All 12,600 probes across 56- and 1472-byte payloads were returned byte for
byte. Neither NIC exposed hardware timestamps or a PTP clock; these are
end-to-end RTTs, not one-way measurements. These measurements do not cover
simultaneous bulk traffic in both directions.

Use **925 Mb/s at about 1 ms p99** as the Linux reference for fast bulk
traffic with bounded latency, not the unpaced throughput alone. Compare
Greenfield over the same cable at idle, 470 Mb/s, and matched offered
loads up to the highest stable rate. Keep the virtio guest benchmark as a
separate regression control; neither it nor a host loopback result is a
substitute for the physical test.

#### Greenfield Docs over the direct cable

The Linux peer drove a one-vCPU QEMU/KVM guest via userspace virtio-net
and a MACVTAP on `eno1`. The guest temporarily used `10.203.17.2/30`;
the host kept the RTL8168H driver and the USB uplink. This measures
Greenfield TCP and Docs across the cable, **not** the Greenfield Realtek
driver. At the time, PCI passthrough would have disconnected the active
keyboard/mouse controller. Moving input to another controller and
disabling Wi-Fi and Bluetooth made the later native comparison possible
without disturbing the USB Internet NIC.

On the peer, `python3 ~/greenfield-reflector/docs-load.py <port> --rounds 1
--requests 600` sends a balanced mix of `/`, `/edit.wasm`, and
`/visual.mjs` over HTTP. It checks status, body length, and SHA-256, and
reads `/net-health` and `/net-load`. Each of six fresh boots ran all five
cases, with image order default/fast/fast/default/default/fast. Both
images include batched MTU recovery; only the inbound initial flight
differs. All 18,000 requests passed and the asset hashes matched across
boots. Values below are medians across the three boots per image;
goodput counts HTTP body bytes only.

| Connection pattern | req/s, default to fast | Body Mb/s | p50 / p95 / p99 ms, default to fast |
| --- | ---: | ---: | --- |
| Keep-alive, 1 client | 406 to 613 | 54.7 to 82.6 | 0.63 / 1.59 / 42.93 to 0.67 / 1.57 / 42.12 |
| Keep-alive, 4 clients | 1,358 to 1,123 | 182.9 to 151.2 | 1.10 / 2.66 / 42.46 to 1.14 / 2.52 / 42.04 |
| Keep-alive, 8 clients | 1,946 to 2,208 | 262.1 to 297.4 | 2.08 / 5.66 / 41.79 to 2.02 / 5.86 / 9.20 |
| Fresh TCP, 1 client | 664 to 647 | 89.4 to 87.1 | 1.27 / 2.38 / 2.46 to 0.99 / 1.82 / 1.87 |
| Fresh TCP, 4 clients | 1,621 to 1,834 | 218.2 to 247.0 | 2.24 / 3.72 / 4.51 to 1.50 / 2.44 / 2.83 |

Fast start reduced fresh-connection tail latency in all three boots,
but did not consistently remove the keep-alive tail: eight-client p99
ranged from 8.56 to 42.13 ms with fast start. Median TX deferrals rose
from 476 to 789; no guest reported TX resets, endpoint drops, or bad TCP
checksums. Keep the larger initial flight opt-in. This test does not
measure TLS, edits, or latency under competing bulk traffic.

A repeat capture put all observed mid-response stalls at byte 23,360 of
the `/visual.mjs` HTTP response: the end of the TCP copy ring. The guest
had queued no further data and waited for the last segment's ACK before
the I/O layer supplied the rest. The peer delayed that ACK about 40 ms.
Loaned data now queues independently of the copy ring, up to the 64 KiB
kernel TX-completion validation limit. The congestion and receiver
windows still bound bytes in flight. `/net-tcp-stalls` reports the guest
send state when a lone, final outstanding segment is ACKed after 20 ms
or more, separately from the usual `/net-load` counters.

Six more virtio boots compared the old and new loan limits, with the
same asset mix and 600 requests per case. All 18,000 responses passed.
Median one-client keep-alive p99 fell from 42.81 to 1.39 ms, at 560 to
1,259 req/s; four-client p99 fell from 42.20 to 3.23 ms, at 1,406 to
2,508 req/s. Eight-client p99 was 8.63 to 8.18 ms. The isolated wire
check holds the ACK at the old boundary and verifies that the next
segment arrives without exceeding the advertised window.

#### Native RTL8168H: polling, MSI, and ingress pressure

The one-vCPU KVM guest used the actual RTL8168H via VFIO, with the host
IOMMU enabled and no guest IOMMU. After each guest shutdown the original
PCI drivers and direct-link address were restored. The same 3,000-request
Docs workload passed with polling and with MSI. One-client keep-alive
p99 was 5.66 ms polling versus 1.96 ms MSI (427 versus 987 req/s).
Eight-client p99 was 7.53 versus 8.14 ms. Guest-to-peer sample RTT was
1.29 versus 0.27 ms (one ping each). In separate one-second idle samples,
polling used about 890 fallback wakes and MSI used zero.

For competing ingress, copy [docs-wire-load.py](../tests/docs-wire-load.py)
to the Linux peer and run `python3 docs-wire-load.py <port> --requests
240`. It keeps the 1/4/8-client asset mix while separately pacing
1472-byte UDP datagrams to an unbound port. `/net-traffic` counts frames
actually read from the receive ring, including those that match no
endpoint. Compare actual sent and received rates, not just the pacer's
target; this is not useful UDP application goodput. The peer paces ICMP
probes below the guest echo responder's rate limit and needs an iputils
`ping` that supports `-3` to retain 1 us RTT resolution. The JSON Lines
output reports HTTP and ICMP percentiles as `p50_us`, `p95_us`, and
`p99_us`. HTTP durations use the peer's monotonic nanosecond clock; the
fractional microseconds in that output are clock readings, not a claim of
nanosecond accuracy on the wire. Both measurements use only the peer's
clock, so they do not need clock synchronization. Historical tables below
retain their original millisecond units.

| RX strategy, 8 HTTP clients | UDP target | UDP sent / received, Mb/s | Docs req/s | Docs p99 |
| --- | ---: | ---: | ---: | ---: |
| MSI | 0 | 0 / 0 | 2,153 | 8.76 ms |
| MSI + bounded RX scan | 0 | 0 / 0 | 2,068 | 9.40 ms |
| MSI | 470 | 212 / 200 | 483 | 237.51 ms |
| MSI + bounded RX scan | 470 | 394 / 394 | 1,331 | 12.76 ms |
| MSI | 925 | 731 / 143 | 329 | 232.47 ms |
| MSI + bounded RX scan | 925 | 393 / 393 | 1,251 | 11.84 ms |

These are short individual runs, not equal achieved loads. The polling
control stopped responding during a high-rate run (~914 Mb/s submitted)
and did not return final guest counters. The MSI-only high-target run
also had HTTP timeouts in the one- and four-client cases. The bounded scan
completed all 2,160 requests with matching assets and no endpoint drops,
ring faults, or TX deferrals, but **did not sustain 470 or 925 Mb/s
ingress**.

A second pair of boots added a 150 Mb/s target (`--rates 0 150 470 925`).
MSI and MSI + bounded scan actually received 136 and 150 Mb/s there,
respectively; eight-client Docs p99 was 9.44 and 9.41 ms, and both passed
all requests at that target. At the 470 Mb/s target, plain MSI received
182 Mb/s and served 493 req/s at 219.36 ms p99; bounded scan received
397 Mb/s and served 1,359 req/s at 10.71 ms p99. Idle peer-to-guest ICMP
median RTT was 0.51 and 0.52 ms (eight replies each).

For a matched control, run `python3 docs-wire-load.py <port> --requests
600 --rates 0 100`. Four boots (MSI, bounded scan, bounded scan, MSI)
each submitted and received 100.0 Mb/s in the loaded phase. All 14,400
HTTP requests across idle and loaded phases passed the status, length,
and asset hash checks. With eight clients at 100 Mb/s, MSI p99 ranged
from 7.83 to 8.04 ms and bounded scan from 7.91 to 8.26 ms. This control
shows no clear latency gain at moderate load; it does not establish
where the difference seen under heavier ingress begins.

Do not enlarge the rings from this evidence alone. Measure peer wire
drops and pause frames, and repeat at matched achieved rates before
promoting either option. For other Greenfield web services, test
large persistent responses before changing congestion startup, then look
at time to dispatch a waiting service under shared ingress.

#### Armed bare-metal run

Use a separate UEFI benchmark image without replacing the Linux or
normal Greenfield EFI executable. For a matched polling/MSI pair:

```sh
make -C src/projects/kernel KERNEL_PROFILE=lenovo KERNEL_DOCS_BENCH=1 kernel
make -C src/projects/kernel KERNEL_PROFILE=lenovo KERNEL_DOCS_BENCH=1 KERNEL_RTL8168_MSI=1 kernel
```

The MSI build adds `rtl8168-msi/` before `docs-bench/` in the output
path. Chainload the images from separate EFI paths in GRUB, or put one at
`EFI/BOOT/BOOTX64.EFI` on a dedicated FAT boot medium and use the one-time
UEFI boot menu. The image assigns `10.203.17.2/30` with no gateway or DNS and
starts HTTP Docs on port `18445`. The normal Lenovo image still uses
its existing DHCP boot path.

Copy the revised load client to the peer's `~/greenfield-reflector/`.
Confirm its dedicated interface has `10.203.17.1/30` and its iputils
supports `ping -3`. On the peer, before rebooting the workstation, arm
one run:

```sh
sudo systemd-run --unit=greenfield-docs-bench --collect \
  --uid="$(id -un)" --property=RuntimeMaxSec=12min \
  /usr/bin/python3 -B "$HOME/greenfield-reflector/docs-wire-load.py" 18445 \
  --expect-profile polling --wait 600 --requests 600 --rates 0 100 --health \
  --results-dir "$HOME/greenfield-reflector/results"
```

The system manager keeps the job alive if SSH disconnects; the client
runs unprivileged. It polls `/net-benchmark` and sends no benchmark load
unless the profile matches. MSI images use `msi` or `msi-rx-batch`;
append `-amdvi` for the AMD-Vi build and then `-fast-start` if enabled.
For example, an AMD-Vi image with MSI and batching uses
`--expect-profile msi-rx-batch-amdvi`. Arm each run from Linux before
booting the image; rebooting Greenfield does not schedule another run.

For a matched polling/MSI series, run the same workload on each boot
and alternate profiles. The peer can queue one-shot jobs sequentially
with `--expect-profile` set to `polling`, `msi`, `polling`, then `msi`.
A different profile at each step keeps the previous boot from starting
the next run. Wait for the current archive to finish before rebooting.
The benchmark console shows the selected profile and explains when to
type `reboot` and choose the next GRUB entry. Its 45-second allowance for
the standard run is an estimate, not confirmation from the peer; look
for `complete` in the current archive when the peer is accessible.
Keep batching, AMD-Vi and TCP options identical for both images.
`--health` adds a separate one-client small-response case after the
asset cases; `under_1000_us` counts successful requests strictly below
one millisecond. Compare it against both `passed` and `offered`.

Each run creates a distinct UTC-dated `.jsonl` file on the peer. It
includes the profile, workload settings, client and response hashes,
timings, counters, and any errors. A final `complete` row means the
workload finished, not that all requests passed; check the per-case
counts and errors. A timeout or profile mismatch is archived as
`failed`; an interrupted job can leave a partial file. After booting
back into Linux, bring up the direct-link profile if needed and retrieve
the files over SSH or SCP. No SSH session or credential is needed while
Greenfield runs.

#### Bare-metal polling vs. MSI

On 2026-11-25 the Lenovo booted polling, MSI, polling, and MSI in that
order. The two images differed in the MSI option; RX batching and the
experimental AMD-Vi profile were off in both. All **19,200 HTTP
requests** passed. Each loaded phase received 99.99–100.00 Mb/s of UDP
payload at the RX ring and counted every frame submitted by the peer.
There were no endpoint drops or RX ring faults.

| Workload | UDP ingress | Polling p99, µs | MSI p99, µs | Polling req/s | MSI req/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| `/health`, 1 client | 0 Mb/s | 1,443–1,494 | 501–503 | 896–896 | 3,512–3,862 |
| `/health`, 1 client | 100 Mb/s | 1,752–1,755 | 589–1,072 | 850–859 | 3,201–3,684 |
| Asset mix, 1 client | 0 Mb/s | 4,381–4,427 | 917–1,043 | 446–447 | 2,238–2,409 |
| Asset mix, 1 client | 100 Mb/s | 4,850–4,956 | 990–1,023 | 481–487 | 2,266–2,438 |
| Asset mix, 8 clients | 100 Mb/s | 4,886–5,045 | 4,970–5,963 | 3,083–3,145 | 3,588–4,414 |

The table gives the range across two boots per mode, not pooled
percentiles. With competing ingress, MSI served **1,192/1,200**
`/health` responses below 1 ms versus **11/1,200** with polling. One
loaded MSI boot still missed a 1 ms p99. Idle ICMP median RTT went
from 419–494 to 152–153 µs (eight samples per boot). MSI recorded zero
polling wakes and 47–68 TX deferrals per loaded phase versus 1,082–1,163
with polling. Those counts indicate less backpressure but do not measure
how long a sender waited.

MSI is the stronger baseline for this Lenovo. At eight clients, the
loaded body throughput rose from 415–423 to 483–594 Mb/s, but p99 was
not better. Next, measure request dispatch and TX-deferral durations
under longer sustained load, then compare bounded RX scanning against
MSI alone at matched rates. This run did not validate MSI with the
experimental AMD-Vi profile or establish a reason to change defaults
for other hardware.

#### MSI latency trace and concurrent health probes

Build the Lenovo MSI benchmark image with `KERNEL_DOCS_BENCH_TRACE=1`.
Build the comparison with the same flags and `KERNEL_RTL8168_RX_BATCH=1`.
The separate `docs-bench/trace/` outputs identify themselves as `msi-trace`
and `msi-rx-batch-trace`. Leave the normal and uninstrumented EFI images
unchanged. Alternate the two trace entries in GRUB across four boots.

Use `--rates 0 100 --concurrent-health 30` on the peer for both profiles.
Each phase runs seven persistent asset clients alongside one paced
`/health` client for 30 seconds, using all eight Docs slots without
changing server capacity. Health probes are scheduled every 5 ms;
latency includes any delay from the scheduled time on the peer.
Missed launch slots count as `skipped`, not as fast replies. Compare p99,
the fraction of *offered* probes below 1 ms, asset body throughput, and
actual UDP rates. The peer records these and phase deltas from
`/net-latency` in the same JSONL files.

The latency histograms have upper bounds of 10, 50, 100, 250, and
1,000 µs plus an overflow bucket. The three clocks measure different
events; do not add them to estimate a single request:

- RX-indicating MSI handler entry to the first following TCP endpoint
  delivery while draining the ring. This does not include wire arrival
  to interrupt time, and frames serviced without an IRQ are not sampled.
- Successful TCP read into Docs' receive buffer to dispatch of a
  complete HTTP header. This does not include TCP parsing or the time
  spent collecting an incomplete header.
- First incomplete TCP TX batch submission to the next submission
  that makes progress. This is not descriptor-completion or wire time.

Trace sampling is opt-in because the timestamp reads can affect the
workload. QEMU with virtio can check the HTTP timing path and output
shape, not the RTL8168H MSI or TX timings. Use the bare-metal run to
compare them; repeat without instrumentation before promoting a change.

##### Bare-metal trace results

On 2026-11-25, four alternating trace boots ran 30-second phases with
and without competing ingress. All **595,086 asset requests** passed.
Of 48,000 scheduled `/health` probes, 47,560 returned valid replies
and 440 launch slots were skipped; no submitted probe failed. Every
loaded phase registered 100.00 Mb/s and counted every submitted UDP
frame at the RX ring. There were no endpoint drops or ring faults.

| UDP ingress | RX mode | `/health` p99, µs | Probes below 1 ms / offered | Asset body, Mb/s |
| --- | --- | ---: | ---: | ---: |
| None | MSI | 8,626–9,077 | 459 / 12,000 | 291–304 |
| None | MSI + RX scan | 9,030–9,057 | 465 / 12,000 | 296–303 |
| 100 Mb/s | MSI | 7,216–7,675 | 835 / 12,000 | 369–379 |
| 100 Mb/s | MSI + RX scan | 7,647–7,650 | 708 / 12,000 | 364–364.4 |

The p99 column is the range of successful-probe p99s across two boots
per mode; the below-1-ms denominator includes skipped slots. At 100 Mb/s,
bounded scanning increased the share of sampled IRQ-to-endpoint intervals
within 50 µs from 96.94% to 99.80% and reduced TX deferrals from
818–1,088 to 548–601 per phase. Neither translated into better HTTP
p99 or bulk throughput. The two modes also have different idle RX
budgets, so their raw budget-hit counts are not directly comparable.

Across the loaded phases of both modes, over 99.7% of sampled
TCP-read-to-dispatch intervals and over 96% of sampled TX
deferral-to-progress intervals were within 50 µs. No sample from any
of the three histograms exceeded 1 ms. These are aggregate samples,
not traces of the slow health requests: they omit waits before the TCP
read and after dispatch outside the sampled TX deferrals. The peer's
HTTP metric also includes launch lateness. The data does not locate
the several-millisecond tail.

Keep MSI alone as the Lenovo baseline at 100 Mb/s.

##### Correlating individual requests over the cable

On a `-trace` image, the peer can opt in with `--probe-timing`. For
example, arm a five-second phase at each UDP rate with seven competing
asset clients and one paced health client:

```sh
python3 docs-wire-load.py 18445 --expect-profile msi-trace --wait 40 \
    --rates 0 100 --concurrent-health 5 --asset-clients 7 \
    --probe-timing --results-dir results/vfio-probes
```

`X-Greenfield-Probe` is a positive decimal ID of up to nine digits,
unique within its phase. `X-Greenfield-Timing` echoes the ID and four
guest durations in nanoseconds: delivery to the kernel TCP endpoint
to in-order TCP readability, readability to the completed Docs
read, read to complete HTTP header dispatch, and dispatch to response
header construction. This applies to plain HTTP `/health` requests when
the TCP read and complete request end at the same byte; it does not guess
when the boundary is ambiguous. Missing or mismatched timing is a probe
error. The JSONL records percentiles in microseconds and matching stage
durations for the eight slowest successful probes of each phase.

The peer also records scheduled launch to the start of the request call,
request call to first response byte observed by the peer, and first byte
to full body. Those three intervals sum to the peer's total. The four
guest stages are **inside** request-to-first-byte; do not add them to
that total. The remainder includes the peer's socket and scheduling work,
both wire directions, guest time before endpoint delivery, and guest
time after preparing the header. Neither host supplies PHY timestamps,
and the measurement does not isolate the first TX descriptor submission.
At 1 Gb/s, serializing a 64- or 1,518-byte frame plus preamble/SFD
takes 0.576 or 12.208 µs, respectively, before PHY processing and
excluding the inter-frame gap.

For example, MSI-only probe 513 with seven asset clients and 100 Mb/s
UDP took 9,005 µs (values rounded):

```text
Peer:   0 -- launch -- 2324 ------ request to first byte ------ 8582 -- body -- 9005 µs
Guest:  endpoint --50--> readable --24--> read --41--> dispatch --2--> header
```

Only 116 µs of that probe's 6,258 µs request-to-first-byte time is
accounted for by these guest spans. Its response header took under 2 µs
to prepare. The remaining 6,142 µs cannot yet be assigned to the NIC,
guest scheduler, TX queue or Linux peer from these clocks.

##### Copy-removal prototypes

Build each change independently on the `KERNEL_PROFILE=lenovo`
MSI trace benchmark (`KERNEL_DOCS_BENCH=1 KERNEL_RTL8168_MSI=1
KERNEL_DOCS_BENCH_TRACE=1`):

- `KERNEL_RTL8168_RX_LOAN=1` (`msi-rx-loan-trace`): for queued TCP frames,
  replace the ring slot's DMA buffer with one of eight spares before
  loaning the old buffer to the kernel endpoint. Return the buffer
  after reading, discarding or closing the endpoint. Exhaustion falls
  back to copying. Direct reads, the user boundary, and TCP reassembly
  still copy as before; user code never sees the DMA buffers.
- `KERNEL_RTL8168_TX_SG=1` (`msi-tx-sg-trace`): copy the Ethernet/TCP
  header into the native TX ring and chain descriptors for at most two
  read-only user image spans. Copy short frames, mutable data and
  frames for which there are too few free descriptors. Retain loaned
  pages through frame completion, independently of the user TCP
  retransmit/ACK lifetime. If a reset cannot be confirmed, pages with
  outstanding DMA are quarantined on release. This is disabled in
  the guest AMD-Vi profile: its static device mappings do not cover
  user pages. Host IOMMU protection remains enabled in VFIO runs.

On 2026-11-25, QEMU/KVM passed the physical RTL8168H to Greenfield
with MSI. The Linux peer ran five-second phases with one or seven asset
clients plus one paced health client, with and without UDP. Two SG runs
are shown together; the baseline and RX-loan profiles ran once each.
Loaded phases received 99.99–100.00 Mb/s.

| Asset clients | UDP, Mb/s | Mode | Health p99, µs | Asset body, Mb/s | Asset resets |
| ---: | ---: | --- | ---: | ---: | ---: |
| 1 | 100 | MSI | 1,203 | 161 | 0 |
| 1 | 100 | RX loan | 1,184 | 159 | 0 |
| 1 | 100 | TX SG | 1,292–1,349 | 154–161 | 0 |
| 7 | 0 | MSI | 8,701 | 278 | 0 |
| 7 | 0 | RX loan | 8,846 | 284 | 0 |
| 7 | 0 | TX SG | 8,635–10,274 | 275–290 | 0 |
| 7 | 100 | MSI | 6,759 | 369 | 0 |
| 7 | 100 | RX loan | 7,363 | 352 | 0 |
| 7 | 100 | TX SG | 4,269–5,452 | 392–415 | 4–8 |

The asset digests matched across images. There were no endpoint drops,
RX ring faults or guest-reported bad checksums. The RX-loan image loaned
28,376 frames across its four phases without exhausting its spare pool
(exhaustion and reset are covered by the driver model). At seven asset
clients and 100 Mb/s ingress, each SG run submitted over 220 MB of
payload directly from loaned pages. Its four and eight asset resets
matched the TCP payload-pool refusal counts; there were no submitted
health failures. The full eight-client workload leaves no spare payload
slot, and TCP closers can still hold one.

A separate 15-second pair at exactly 100.00 Mb/s used six asset clients
and one health client to leave a slot free. Neither image recorded an
asset failure or a payload-pool refusal. MSI had 6,317 µs health p99 and
288 Mb/s asset body throughput, versus 7,355 µs and 267 Mb/s for SG.
The SG run still submitted 422 MB via DMA loans, but deferred 1,220 TCP
submissions versus none with MSI alone. Keep both prototypes off by
default: RX loans did not improve the loaded tail, and SG's gain at
full concurrency did not carry over to this failure-free comparison.
The complete peer archives are under
`~/greenfield-reflector/results/vfio-probes/`.

For speculative responses, **prepare, but do not transmit early**.
Immutable bodies are already reusable. Static HTTP status/header
variants and payload checksum contributions could also be prepared in
advance, then selected only after full HTTP/TCP validation, including
conditional requests and keep-alive rules. Keep TCP sequence/window and
TLS record state on the actual send path. Do not prebuild a dynamic
`/health` body. The measured health header construction time does not
suggest header preparation would fix the loaded tail. Next, timestamp
the last request descriptor observed and the first response submitted,
and compare steady state with a capped asset load before tuning more
NIC registers.

##### QEMU copy and scheduling comparison

`KERNEL_TCP_FAIR_TX=1` rotates the first TCP connection each pump and
limits each connection's data turn to four segments. `KERNEL_TCP_DIRECT_RX=1`
copies an in-order payload directly from the user packet batch into an
already posted read when no bytes are buffered. Otherwise TCP uses its
existing reassembly buffer. This eliminates one user-space copy, not
the kernel-to-user copy, and does not expose DMA buffers.

The trace's `probe_rx_to_tx_enqueue` histogram counts the latest request
frame observed by the kernel through the successful enqueue of the first
response segment, for recognized, in-order `/health` probes. It does not
include PHY arrival before software observes the descriptor, the time to
complete TX on the wire, or peer time. Histogram bins use the same bounds
as the other guest latency histograms.

QEMU/KVM with one vCPU and virtio-net (not RTL8168H DMA), six asset
clients plus one paced `/health` client, two eight-second runs per
profile, in control/fair/direct/direct/fair/control order:

| Profile | Asset Mb/s | Health p99 (µs) | Health <1 ms / 1,600 | Asset errors per run | QEMU CPU (ms/MiB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `msi-trace` | 925–935 | 1,898–1,993 | 1,195–1,221 | 1, 1 | 10.97–11.10 |
| `msi-fair-tx-trace` | 874–908 | 1,742–1,743 | 1,168–1,253 | 0, 0 | 11.34–11.83 |
| `msi-direct-rx-trace` | 935–938 | 2,125–2,155 | 1,111–1,202 | 1, 0 | 10.99–11.04 |

All 1,600 health requests per run passed, with no skips and matching
asset hashes across builds. Direct RX delivered 4.84–4.90 MB per run
without using the reassembly buffer. Fair TX cut virtual TX deferrals
from 159–171k to 101–112k, but traded throughput and CPU per delivered
MiB for the p99 improvement. It did not reach the 20% tail improvement
target. Keep both flags off by default. For a physical comparison, use
only `msi-trace` and `msi-fair-tx-trace` with the same base flags and
the normal 30-second phases at 0 and 100 Mb/s. Use six asset clients and
count skipped health probes against the sub-1 ms target.

The first bare-metal pair (control then fair TX, two 30-second phases
each) did not reproduce the QEMU tail improvement. The 100 Mb/s phase
received 100 Mb/s in both runs. All submitted requests passed and asset
hashes matched. Health p99 uses completed probes; the sub-1 ms column
includes all 6,000 scheduled slots per phase.

| UDP Mb/s | Asset Mb/s (control → fair) | Health p99, µs (control → fair) | Health <1 ms (control → fair) | Guest RX-to-TX enqueue ≤50 µs (control → fair) |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 204.33 → 205.78 | 8,830 → 8,823 | 235 → 217 | 83.9% → 93.7% |
| 100 | 274.21 → 274.94 | 7,842 → 7,951 | 454 → 471 | 93.0% → 94.5% |

Both profiles kept every sampled guest RX-to-enqueue interval at or
below 1 ms. The loaded phase recorded no NIC IRQ samples in either
build, so it does not compare IRQ-to-endpoint timing under that load.
Peer launch lateness alone reached about 4 ms at p99. Percentiles from
different stages cannot be subtracted to locate the remaining delay.
Keep plain MSI as the default; the next useful measurement is to
separate peer launch and socket wakeups from wire timing, and extend
the guest trace from TX enqueue to descriptor completion. Raw peer
results are under `~/greenfield-reflector/results/fair-tx-ab/`.

`KERNEL_DOCS_TLS_TX_LOAN=1` is separate and currently applies only to
the Multiboot TLS build. The immutable asset is encrypted into the
existing bounded per-connection record buffer; TCP borrows qualifying
ciphertext records instead of copying them into its send ring. The
test observed nonzero borrowed bytes only in the loan build. In
QEMU/TCG with AES, four warm connections and two repetitions, the
loan build borrowed 10.62–10.65 MB cumulatively through the 175 req/s
stage, with no corrupt bodies and no consistent p99 improvement.
At 100 req/s, both builds returned 197/200 asset requests per trial;
control asset p99 was 31.75–31.95 ms versus 31.94–33.15 ms with loans.
This does not bypass the device copy or justify a bare-metal TLS profile.

### 5.4 Metrics to Record Before and After Every Change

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
