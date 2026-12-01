# Kernel and networking cleanup action items

## How to use this document

This document tracks bugs, security issues, concurrency hazards, and architectural bottlenecks identified while reviewing recent work on [todo.md](./todo.md) (Milestones 0–4).

**Mandatory verification rule for implementers (human or LLM):**
Do **not** take any claim in this file on faith. Code may have changed, an invariant enforced elsewhere may already prevent an issue, or the real root cause may differ from the hypothesis written below. For every item you pick up:

1. Read the cited files and their callers/callees in full.
2. Independently confirm whether the issue exists in the current tree (and, where possible, write a failing test or trace that reproduces it before fixing).
3. If the issue is already fixed, invalid, or narrower/broader than described, update this file with the verified facts rather than applying a speculative patch.

## Implementation status

| Item | Result and remaining work |
| --- | --- |
| C1 | Stateful opens, SYN cookies, ICMP and timeout fallback now share family-specific limits. Base MSS floors are 536 bytes (IPv4) and 1220 (IPv6); negotiated timestamps use 12 bytes of that budget. This is a segment-size ceiling policy, not padding for short sends or zero-window probes. Host sender-limit and isolated IPv4/IPv6 transport checks pass. |
| C2 | The syscall-path audit found guarded copies/word reads, not direct user-VA dereferences in kernel C. `BOOT_NET_BATCH` still validates and publishes loans under the BKL; the translation now asserts that lock is held. Decommit checks the physical portion being unmapped once per mapped leaf. The stalled VirtIO TX fixture rejects a partly unmapped tail, protects both sides of a two-page loan from remote unmap, allows a disjoint decommit, and verifies zeroed reuse after reset. Callers must still keep loaned bytes unchanged, and an independent post-BKL pinning protocol remains open. |
| C3 | Boot rejects any all-ones RDRAND word in addition to the prior equal-sample check. Disassembly of Clang `-O2` `random.o` shows zeroing byte stores in both `random_init` and `random_user`. On the Ryzen 7 4700G, a Linux harness ran the kernel's RDSEED, RDRAND and firmware-free initialization checks 100 times on each of 16 logical CPUs without failure. This does not cover UEFI RNG, suspend/resume or entropy under sustained load. `BOOT_RANDOM` still uses one rekeying generator under the BKL; reseeding/per-CPU design remains open. |
| C4 | Modern VirtIO and NVMe synchronous reads sleep without the BKL and wake via the queue MSI-X interrupt, with a timer fallback. Legacy VirtIO still polls. Queue mutation, collection, detach and reset still serialize. Throttled QEMU tests show no polling in the IRQ path and progress on a second CPU; asynchronous token collection still polls in existing clients. |
| C5 | CPU membership is published before loading the new root and removed after switching away. PTE changes are fenced before the shootdown samples membership. Per-CPU request/acknowledgement tickets prevent one invalidation from clearing a later one; mapping-lock and shootdown waiters service pending invalidations. VM churn, remote TLB and teardown tests pass through 16 TCG vCPUs. |
| C6 | The claimed maskable-IPI gap is not present: the waiter checks state under the BKL with IF clear, and `STI` defers delivery through the following `HLT`. The exiting worker marks its state under the BKL and kicks CPU 0. The four-vCPU test repeatedly exits a process with live workers on all three APs and checks that all pages are reclaimed. |
| C7 | Copy failure still retires a completed request. Reset now also clears NVMe token/owner state and the block lease. Both QEMU drivers pass repeated unmapped-destination collect checks and reap uncollected writes and flushes after process exit. Physical device fault handling remains unverified. |
| C8 | Fixed-mapping futex parks/wakes, native AP dispatch/preemption, and interrupt-driven stops of native AP workers bypass the BKL. The stop path detaches from the VM before publishing completion. The SMP test verifies local stops on every AP and mixes futex contention, runqueue pressure, mapping churn, and both normal and faulted teardown; 144 KVM and 32 TCG mixed runs passed through 16 vCPUs. A prior five-run KVM comparison reduced 1,792 AP futex round trips from 38.88M to 10.33M median TSC ticks at 16 vCPUs. CPU 0 scheduling, legacy dispatch and network service, mutable-mapping futexes, page-table mutation and I/O still have BKL paths. HTTP/I/O scaling remains unmeasured. |
| C9 | Pinned VirtIO waiters poll and rearm their owned receive queue. RX dispatch makes remote waiters runnable before the IPI; an AP receive wake can pass one FIFO turn when compute work is queued. Synchronous block completions now notify only CPUs waiting on their queue. Native async block waits that let the same event loop serve other requests remain open. |
| C10 | NVMe uses up to 32 entries per I/O ring with 31 usable CIDs, each carrying its own token, deadline and DMA buffers. Completions are matched by CID, not submission order or exact SQ head. QEMU verifies queue saturation and reverse-order collection for 512-byte and 4 KiB namespaces; physical NVMe validation remains open. |
| C11 | Copy-send capacity and the congestion-window cap are now 128 KiB. At 100 ms RTT on a 10 Mbit/s modeled link, the 23 KiB cap delivered 1.60 Mbit/s in the baseline 512 KiB transfer; the new 2 MiB run reached 6.90 Mbit/s copying and 3.05 Mbit/s with one 64 KiB loan at a time. The 1 Mbit/s loss fixture still passes. The 16 payload slots now commit about 1.64 MiB more for send buffers. |
| C12 | `KERNEL_TCP_LARGE_POOLS=1` enables 512 connections, 256 payload slots and 1,024 TIME_WAIT entries with 16-bit indices. Payload pages commit on demand. The host test sustains 256 concurrent payloads across four rounds; the QEMU direct-Ethernet gate holds 224 Docs response payloads at once, checks that they drain, and serves a new request. |
| C13 | TCP host checks and bounded sanitizer fuzzing remain local targets; the GitHub workflow was removed. A standalone direct-Ethernet Docs run served 1,800 requests at 600/s with zero resets, timeouts or shedding. A concurrent run shed one offer at the host fixture's pending-work limit, with no reset. The GND smoke test passed, but the independent packetdrill adapter and full Docs/GND concurrency matrix remain open. |
| C14 | NVMe and modern VirtIO-net use separate, verified AMD-Vi requester domains. Current DMA addresses are in the low 64 MiB; VirtIO-net copies user TX tails in this profile rather than mapping user pages. Mapping and unmapping synchronously invalidate the domain. The QEMU AMD-Vi NVMe/Docs check and the independent out-of-domain xHCI write check pass. |
| C15 | NVMe and initial VirtIO MSI-X queue setup can fall back to another online CPU when the preferred APIC ID cannot be encoded. Explicit queue pinning still requires an exact route, and boot-CPU-only routes are unchanged. Interrupt remapping and high-ID physical validation remain open. |
| C16 | Four-vCPU OVMF smoke and AMD-Vi checks pass. An initial physical UEFI boot reached the shell and passed the SMAP self-test. A full capture and a second hardware configuration remain open; see the [kernel README](../src/projects/kernel/README.md#physical-uefi-validation) for the capture procedure. |
| C17 | The kernel README and RTL815x driver distinguish the browser-Wasm/WebUSB transport from the PCIe NIC track. |
| C18 | GND has opt-in IPv4 `--loops=N`, with one production TCP/Io instance and private caches per pinned worker on one port. The direct Ethernet harness covers 1/2/4 loops with the full compact snapshot. Single-loop GND remains the default; Docs, shared-loop IPv6/link recovery, device queue locks and physical capacity remain open. |
| C19 | The native heap spans 124 TiB, the sorted reservation table supports 4,096 ranges, and worker stacks are 8 MiB with an unmapped guard. The worker slot limit is the kernel's supported CPU count (16). The shared scratch reservation is 16 GiB on guest and host. QEMU tests 1,536 simultaneous reservations and sparse cross-PML4 commits. Running the full memory conformance suite unchanged on the guest remains open. |
| C20 | The guest build exceptions are documented in [memory.md](./memory.md), and baseline/CET work is tracked in Milestone 5. No hardening flag was enabled by this documentation change. |
| C21 | A same-address renewal installed before the old expiry now preserves established IPv4 TCP connections. The host fixture also verifies genuine expiry and listener recovery. Renewal is still manual; automatic T1/T2 scheduling remains open. |

Full BKL decomposition (C8), physical UEFI validation (C16), and per-core
servers (C18) are still open. See the table for other remaining gates.

---

## 1. Security bugs and boundary hazards

### C1. TCP accepts `MSS = 1` (low-MSS packet amplification / CVE-2019-11479 class)

- **Where to look:**
  - [tcp_options.c](../src/system/greenfield/tcp_options.c) (`tcp_options_parse`, `case 2`)
  - [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) (`cookie_mss[]`, `init_sender`, `shrink_path`, `icmp`, `ipv6_too_big`)
- **Claimed issue:**
  - `tcp_options_parse()` rejects only `o->mss == 0`, allowing a remote peer to advertise `MSS = 1` (or other tiny values).
  - `cookie_mss[]` starts at `{1, 64, 256, 536, ...}`, so SYN cookies also preserve `MSS = 1` or `64`.
  - A remote attacker can force the server to slice responses into 1-byte TCP segments, causing extreme packet/CPU amplification.
- **Verify independently first:**
  - Check every path that sets `c->peer_mss` and `c->path_mss` (active open, passive open, SYN-cookie open, ICMPv4 Fragmentation Needed, ICMPv6 Packet Too Big, and timeout-driven MTU fallback).
  - Check whether any existing test in `src/projects/kernel/tests/` intentionally uses an MSS smaller than 536 (e.g., PMTUD or low-MSS fixtures) before choosing the clamp floor.
- **Target fix & done when:**
  - Clamp negotiated `peer_mss` and `cookie_mss[]` to a safe minimum (e.g., `536` for IPv4, `1220` for IPv6—or document and test the exact floor chosen if a test requires lower) and ensure `path_mss` cannot be driven below that floor by ICMP or timeout fallback.
  - Add a host TCP/fuzz assertion verifying that a `SYN` advertising `MSS = 1` or `MSS = 64` cannot force sub-floor outbound segments.

### C2. Audit `user_range()` + `copy_from_user()` / DMA-loan lifetimes under shared-VA SMP

- **Where to look:**
  - [kernel.c](../src/projects/kernel/kernel.c) (`call_locked`)
  - [net.c](../src/projects/kernel/net.c) (`BOOT_NET_BATCH` DMA loan path, `net_range_busy`)
  - [vm.c](../src/projects/kernel/vm.c) (`vm_change`, `user_range`, `copy_from_user`, `copy_to_user`)
- **Claimed issue:**
  - Today `big_kernel_lock` serializes syscalls, which hides races between `user_range()` checks and concurrent `BOOT_VM_DECOMMIT` / `BOOT_VM_RELEASE` from another thread in the same `VmSpace`.
  - Even with BKL, verify whether a zero-copy TX DMA loan (`BOOT_NET_BATCH` with `tail_len > 0`) can race with another thread mutating the loaned buffer or attempting to unmap/recommit its pages, and whether any remaining syscall still reads/writes raw user pointers instead of using `copy_from_user`/`copy_to_user`.
- **Verify independently first:**
  - Audit every `case BOOT_*` in `kernel.c`, `process.c`, `scheduler.c`, `thread.c`, `net.c`, `query.c`, and `vm.c` for raw casts of `arg` or user-provided pointers.
  - Trace what happens if Thread A submits a loaned TX packet in `BOOT_NET_BATCH` and Thread B immediately calls `BOOT_VM_DECOMMIT` or `BOOT_VM_RELEASE` on the same range before NIC completion.
- **Target fix & done when:**
  - Zero raw user-pointer dereferences remain anywhere in kernel C code.
  - `BOOT_VM_DECOMMIT` / `BOOT_VM_RELEASE` on DMA-loaned user pages is verified safe under multi-threaded stress (either rejected cleanly with `BOOT_NO_SPACE`/busy or safely pinned/quarantined until DMA completes).

### C3. Audit kernel CSPRNG locking and hardware-entropy behavior under SMP and bare metal

- **Where to look:**
  - [random.c](../src/projects/kernel/random.c)
- **Claimed issue:**
  - `random_user()` uses a single global spinlock (`locked`) around ChaCha20 state, and `random_init()` currently runs once at boot with no periodic reseeding or per-CPU state.
  - Verify whether `RDSEED` / `RDRAND` retry counts and failure handling behave properly on physical AMD/Intel CPUs (e.g., known AMD Ryzen `RDRAND` suspend/resume errata or transient `RDSEED` underflow under load).
- **Verify independently first:**
  - Review `random.c` and its callers (both boot-time kernel consumers and `BOOT_RANDOM` syscall callers).
  - Check whether `random_user()` can be called concurrently once `big_kernel_lock` is decomposed, and whether `wipe()` cannot be optimized away by Clang `-O2`.
- **Target fix & done when:**
  - Confirm `wipe()` generates actual zeroing stores in disassembled `random.o`.
  - Document or implement per-CPU ChaCha20 state (keyed from the boot root CSPRNG) if `BOOT_RANDOM` moves off the BKL, and ensure boot checks reject constant all-ones (`~0ull`) `RDRAND` outputs as well as equal words.

---

## 2. Concurrency, SMP, and correctness bugs

### C4. Synchronous `block_read()` in NVMe and VirtIO-blk spins while holding `big_kernel_lock`

- **Where to look:**
  - [nvme.c](../src/projects/kernel/drivers/nvme.c) (`block_read`)
  - [virtio_blk.c](../src/projects/kernel/drivers/virtio_blk.c) (`block_read`)
  - [kernel.c](../src/projects/kernel/kernel.c) (`kernel_call`, `call_locked`, `interrupt_wait`)
- **Claimed issue:**
  - `BOOT_BLOCK_READ` calls `block_read()` inside `call_locked()`, which holds `big_kernel_lock`.
  - Both `nvme.c` and `virtio_blk.c` spin in `while (...) __asm__ volatile("sti; nop; cli" ::: "memory");` without releasing `big_kernel_lock`.
  - On real hardware (or slow block storage), one CPU waiting for a synchronous block read stalls *every other CPU* attempting any syscall or ring-3 preemption.
- **Verify independently first:**
  - Trace the call stack from `syscall_entry` → `kernel_call` → `call_locked` → `BOOT_BLOCK_READ` → `block_read()`.
  - Verify what happens if CPU 1 calls `BOOT_CPU_ID` or `BOOT_WAKE_ONE` while CPU 0 is stalled inside `block_read()`.
  - Also check whether kernel-mode interrupts arriving during `sti; nop; cli` can re-enter any driver state shared with `block_read()`.
- **Target fix & done when:**
  - Either release `big_kernel_lock` cleanly around waiting (making sure driver queue state is protected by a dedicated block lock, not BKL, and cannot race with `block_detach`/`block_shutdown`), or block the calling thread/task properly until completion IRQ wakes it.
  - Add a multi-vCPU test confirming another CPU's syscalls/threads continue making progress while a block read is pending.

### C5. `vm_switch_space()` sets `active_cpus` *after* `switch_root()` and uses non-atomic bit ops

- **Where to look:**
  - [vm.c](../src/projects/kernel/vm.c) (`vm_switch_space`, `tlb_shootdown` callers, `vm_destroy`)
  - [kernel.c](../src/projects/kernel/kernel.c) (`tlb_shootdown`, `tlb_local`)
- **Claimed issue:**
  - `vm_switch_space()` calls `switch_root(space ? space->root : kernel_root)` *before* updating `space->active_cpus |= bit` (and uses plain non-atomic `|=` / `&=`).
  - Today `big_kernel_lock` hides this race. The moment BKL is decomposed, CPU B can load `CR3` (caching stale TLB entries) before CPU A observes CPU B in `active_cpus` during `tlb_shootdown()`, leading to cross-core use-after-free.
- **Verify independently first:**
  - Inspect all reads and writes to `VmSpace.active_cpus` across the kernel.
  - Trace the exact memory-ordering protocol between `vm_switch_space()`, page-table unmapping, `tlb_shootdown()`, and `page_free()`.
- **Target fix & done when:**
  - Set the CPU's bit in `space->active_cpus` with `__atomic_fetch_or(..., __ATOMIC_SEQ_CST)` *before* loading `space->root` into `CR3`, and clear the old space's bit with `__atomic_fetch_and(..., __ATOMIC_SEQ_CST)` *after* switching `CR3` away from `old->root`.
  - Ensure `tlb_shootdown()` reads `active_cpus` with acquire/seq_cst after publishing PTE unmap stores (`__ATOMIC_SEQ_CST` fence before reading `active_cpus`).

### C6. Potential lost wakeup in `thread_stop_space()`

- **Where to look:**
  - [thread.c](../src/projects/kernel/thread.c) (`thread_stop_space`, `thread_exit`, `thread_preempt`)
  - [kernel.c](../src/projects/kernel/kernel.c) (`interrupt_wait`, `thread_kick`)
- **Claimed issue:**
  - `thread_stop_space()` loops `while (t->state == RUNNING_THREAD) interrupt_wait();` after sending `thread_kick(t->cpu)`.
  - `interrupt_wait()` unlocks `big_kernel_lock` and then executes `sti; hlt; cli`. If the remote thread finishes and sends `thread_kick(0)` *after* `kernel_unlock()` and *before* `hlt`, the wakeup IPI can arrive while IF is still clear (or be consumed before `hlt`), leaving the waiting CPU halted with no guaranteed timer wakeup.
- **Verify independently first:**
  - Check whether `thread_stop_space()` always runs with an active LAPIC timer armed on the calling CPU, and trace the exact instruction window between `kernel_unlock()` and `sti; hlt` in `interrupt_wait()`.
  - Note: on x86-64, `sti; hlt` inhibits interrupts for the one instruction after `sti` (so an IPI pending before `sti` fires *after* `hlt`? No—an interrupt pending when `sti` runs is delivered *after* the instruction following `sti`, wait: verify Intel SDM Vol. 2 `STI` + `HLT` behavior carefully, AND check what happens if an IPI arrives *between* `kernel_unlock()` and `sti` vs. during `kernel_unlock()`).
- **Target fix & done when:**
  - Verify the exact interrupt-window semantics and ensure `thread_stop_space()` either uses a bounded `pause` / short LAPIC timer fallback or checks `load_acquire(&t->state)` with a guaranteed wake invariant so teardown can never hang indefinitely under SMP load.
  - Add a stress test repeatedly starting threads across 4+ CPUs and exiting/faulting the owning process immediately.

### C7. Audit block queue error/abandonment paths in `nvme.c` and `virtio_blk.c`

- **Where to look:**
  - [nvme.c](../src/projects/kernel/drivers/nvme.c) (`available`, `block_submit`, `block_collect`, `block_read`, `block_detach`)
  - [virtio_blk.c](../src/projects/kernel/drivers/virtio_blk.c) (`acquire_queue`, `block_submit`, `block_collect`, `block_read`)
- **Claimed issue:**
  - Verify what happens in `virtio_blk.c` `block_read()` if `completion(q)` returns `< 0` (does `fail()` always permanently disable the device, or can a queue stay unretired?) and in `nvme.c` if `copy_to_user()` fails in `block_collect()` or if a process exits with in-flight writes/flushes (`block_detach` clears `owner = 0` so `available()` reaps them later).
- **Verify independently first:**
  - Trace every non-zero return path in both drivers (`BOOT_INVALID`, `BOOT_BLOCK_BUSY`, `BOOT_BLOCK_ERROR`, device status errors, `copy_from_user`/`copy_to_user` failures).
- **Target fix & done when:**
  - Every error path leaves queue ownership, deadlines, leases, and DMA buffers in a provably consistent state, with unit/QEMU fault checks covering `copy_to_user` failure and abrupt process exit with an in-flight block request.

---

## 3. Big Kernel Lock (`big_kernel_lock`) and SMP scaling bottlenecks

### C8. Decompose `big_kernel_lock` into fine-grained subsystem locks

- **Where to look:**
  - [kernel.c](../src/projects/kernel/kernel.c) (`big_kernel_lock`, `kernel_lock`, `kernel_unlock`, `kernel_call`)
  - [scheduler.c](../src/projects/kernel/scheduler.c) (`scheduler_interrupt`)
  - [thread.c](../src/projects/kernel/thread.c) (`queues[]`, `futexes[]`, `threads[]`)
  - [vm.c](../src/projects/kernel/vm.c) (`VmSpace` page tables vs. already-locked `PageCache`/`pool_lock`)
  - [net.c](../src/projects/kernel/net.c) (`endpoints[]`, virtio queue pairs)
- **Remaining issue:**
  - CPU 0 scheduling, device I/O and mutable-mapping futexes still take the BKL. Native heap mutations in processes without network, block or shared-query capabilities can use an address-space lock. Device-capable processes retain the BKL while the DMA and mapping lifetime protocol is still shared.
  - Lock order is BKL (if needed), one futex bucket, then one runqueue. A blocking caller publishes its intent before rereading the user word; the empty-wake fast path orders the caller's prior stores before testing the bucket. A native AP detaches before publishing a parked state and switches to the next worker's VM before publishing a preempted worker as ready. Teardown marks the space stopping before sweeping runqueues; racing native parks, wakes and preemptions check that flag under the same runqueue lock.
- **Verify independently first:**
  - `cpuinfo` now snapshots per-CPU contended acquisitions and elapsed wait ticks. Waiters poll with shared reads before retrying the atomic acquisition; they still service TLB acknowledgements. The mixed SMP suite showed contention and passed at 1, 4 and 16 vCPUs, including six mixed teardown runs per SMP topology. The isolated AP preemption probe still acquired no BKL.
  - The direct-Ethernet Docs load gate served all 1,800 requests at 600/s with 1, 2 and 4 vCPUs (healthy-client p99: 0.88, 0.94 and 0.91 ms). All BKL acquisitions were on CPU 0; none contended. This is a fixed-rate baseline, not a capacity measurement. Profile a workload with concurrent AP I/O before attributing HTTP limits to the lock.
  - Map out every global variable currently protected implicitly by `big_kernel_lock` before removing it from any path.
- **Target fix & done when:**
  - Break `big_kernel_lock` down incrementally in lock-order-documented stages:
    1. **Per-`VmSpace` mapping lock** also for device- and query-capable spaces, after separating DMA/borrowed mappings from mutation. Compute-only native workers already use a local mapping lock, and the reservation table keeps its existing dedicated lock.
    2. **Per-bucket futex spinlocks** for `BOOT_WAIT32` / `BOOT_WAKE_ONE` / `BOOT_WAKE_ALL` (independent buckets avoid global serialization; a hot address and hash collisions still share a lock).
    3. **Per-CPU runqueue locks** in `thread.c` so timer preemptions and IPI wakeups do not contend globally.
    4. **Per-queue NIC & NVMe locks** so pinned threads on CPU *k* calling `BOOT_NET_BATCH` / `BOOT_BLOCK_SUBMIT` / `BOOT_BLOCK_COLLECT` never touch a global lock.
    5. Keep a narrow legacy lock only around the single-CPU shell/process/job/ramfs control plane.
  - Document the strict lock ordering hierarchy in code comments (and assert against lock inversion in debug/stress builds).
  - Verify multi-core HTTP/I/O throughput scales *up* when moving from 1 to 2+ pinned network/worker CPUs.

### C9. Eliminate boot-CPU interrupt and wakeup bounces for NVMe and pinned network threads

- **Verified:** `make kernel-net-ap-check` uses one VirtIO RX queue and three pinned AP threads with separate UDP endpoints. On the old path only the queue-owning AP replied in the first round; the other two slept despite queued frames. The check now verifies all 72 replies, direct remote wakeups, immediate repolls after bursts longer than one receive budget, and clean teardown.
- **Locking:** RX publication and waiter bookkeeping still hold the BKL. The destination AP can pick the already-runnable waiter from its local runqueue without going through the boot scheduler or polling the NIC first. CPU 0 still handles fallback timer and TX readiness for workers without a dedicated queue.
- **Remaining:** Driver RX/TX descriptor operations and reset still use the BKL. Physical RSS and block completions integrated into the same user event loop remain open. See [measurements](../src/projects/kernel/docs/network.md#latency-and-smp-experiments) for the scheduler and storage comparisons.

### C10. Support true NVMe queue depth > 1 per I/O queue

- **Where to look:**
  - [nvme.c](../src/projects/kernel/drivers/nvme.c) (`Queue`, `QUEUE_DEPTH`, `available`, `send`, `receive`, `block_submit`, `block_collect`)
- **Claimed issue:**
  - Although `QUEUE_DEPTH = 4` in the hardware rings, each `Queue` struct tracks only a single active `(owner, token, cid, deadline, payload, prps)` and `receive()` rejects any completion whose `entry->id != q->cid`. Effectively, each NVMe queue is depth 1 and cannot pipeline multiple outstanding reads (limiting cold GND/AGRIS throughput) or handle out-of-order NVMe completions (which the NVMe spec explicitly permits!).
- **Verify independently first:**
  - Check `nvme.c` `receive()` line `if (entry->sq_id != q->id || entry->sq_head != q->tail || entry->id != q->cid)` — note that real bare-metal NVMe controllers are also allowed to complete commands out of submission order and advance `sq_head` lazily/batched! That strict equality check (`entry->sq_head != q->tail` and `entry->id != q->cid`) can spuriously fail on real NVMe silicon even at depth 1 if the controller batches `sq_head` updates or uses arbitrary ordering.
- **Target fix & done when:**
  - Track per-slot inflight descriptors indexed by `cid` (supporting queue depth ≥ 16–32 per CPU queue), tolerate valid NVMe `sq_head` updates and out-of-order completions per the NVMe specification, and verify concurrent async reads in QEMU + physical NVMe.

---

## 4. TCP/IP capacity, WAN throughput, and conformance gaps

### C11. Lift the 23 KiB outbound WAN bottleneck (`TX_SIZE = 16 * MSS`)

- **Where to look:**
  - [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) (`TX_SIZE`, `init_sender`, `ack_data`, `cwnd`, `ssthresh`)
- **Claimed issue:**
  - RFC 7323 Window Scaling raised inbound `RX_SIZE` to 128 KiB, but `TX_SIZE` is still `16 * MSS` (~23 KiB), and `ack_data()` clamps `c->cwnd` to `TX_SIZE`.
  - On a 100 ms RTT WAN link, a 23 KiB cap limits single-connection outbound throughput to ~1.8 Mbit/s, hurting Docs asset loads and larger GND/AGRIS responses.
- **Verify independently first:**
  - Measure single-connection outbound transfer rate in the shaped 100 ms RTT host fixture (e.g., on a 10–100 Mbit/s emulated link rather than 1 Mbit/s) and verify whether `loan` sends are also capped by `c->cwnd <= TX_SIZE`.
- **Target fix & done when:**
  - Raise `TX_SIZE` (e.g., 64–128 KiB, or decouple `cwnd` cap from the small copy buffer when using zero-copy TX loans) and verify WAN-emulated outbound throughput scales appropriately with peer advertised window and link bandwidth.

### C12. Scale TCP connection, payload, and `TIME_WAIT` pools beyond lab-bench caps

- **Where to look:**
  - [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) (`CONNECTIONS = 48`, `FLOW_SLOTS = 128`, `BUFFERS = 16`, `TIME_SETS = 16`, `TIME_WAYS = 4`, `u8 flow[FLOW_SLOTS]`, `u8 free_slots[CONNECTIONS]`)
- **Claimed issue:**
  - `storage->flow` and `free_slots` use `u8` indices (hard cap 255), and the current constants allow only 48 connections, 16 active payload buffers, and 64 `TIME_WAIT` entries. That is far too small for real multi-user web traffic or crawler bursts.
- **Verify independently first:**
  - Calculate exact memory footprint of `TcpStorage` if scaled to e.g. 512–4,096 connections, 64–256 payload buffers (note `Payload` is now ~168 KiB with `RX_SIZE = 128 KiB`!), and 1,024–4,096 `TIME_WAIT` stubs.
  - Check whether `Payload` should separate small/normal RX buffers from large scaled buffers (or commit buffers lazily / size pools per profile) so 256 buffers doesn't waste 40+ MiB unnecessarily on small 64 MiB test guests.
- **Target fix & done when:**
  - Widen flow/free-slot indices to `u16`/`u32`, support configurable or profile-appropriate pool sizing backed by [memory.md](./memory.md) reservations, and verify sustained concurrency under a 200+ concurrent client / high-churn benchmark without starvation.

### C13. Close the remaining `ECONNRESET` and independent conformance items

- **Where to look:**
  - [docs/todo.md](./todo.md) (Milestone 4 unchecked items)
  - [src/projects/kernel/tests/](../src/projects/kernel/tests/)
- **Claimed issue:**
  - `libslirp 4.9.7`'s 1-entry host listen backlog explained one reproduced port-forwarded `ECONNRESET`, but not all forwarded resets or the historical AP-comparison resets.
  - Fuzzing (100.1M inputs) and protocol assertions currently run locally only, not in CI, and an independent `packetdrill`-driven runner against Greenfield's TCP API is still missing.
- **Verify independently first:**
  - Re-run the multi-client GND and Docs load/churn tests over the direct Ethernet socket fixture (bypassing `libslirp`) with 4, 8, and 16 concurrent clients to verify whether zero `ECONNRESET`s hold under sustained pressure.
- **Target fix & done when:**
  - Direct-Ethernet stress runs show zero unexplained `ECONNRESET`s across Docs and GND.
  - Host TCP unit tests and bounded ASan/UBSan fuzzing remain available locally, and a `packetdrill` (or equivalent independent external RFC test suite) runner exercises Greenfield's TCP state machine.

---

## 5. DMA, IOMMU, MSI-X, and bare-metal readiness

### C14. Wire `dma.c` to dynamic `amdvi.c` IOVA mappings and IOTLB invalidation

- **Where to look:**
  - [dma.c](../src/projects/kernel/dma.c) (`dma_map` returning `false` under `#ifdef UEFI_AMDVI`)
  - [amdvi.c](../src/projects/kernel/drivers/amdvi.c) (`amdvi_start`, `map_region`)
  - [drivers/virtio_net.c](../src/projects/kernel/drivers/virtio_net.c) (currently bypasses `dma.h`)
- **Claimed issue:**
  - Under `UEFI_AMDVI`, `dma_map()` unconditionally fails, and `amdvi.c` only supports static boot-time domains inside `PHYS_LOW_LIMIT` (64 MiB) with ≤ 2 regions per device. Consequently, NVMe + AMD-Vi cannot run together, and dynamic unmap + `INVALIDATE_IOMMU_PAGES` + `COMPLETION_WAIT` is not implemented.
- **Verify independently first:**
  - Check which drivers currently use `dma.h` vs. direct physical addresses (`virtio_blk.c`, `nvme.c`, `virtio_net.c`, `xhci.c`).
  - Verify whether `amdvi.c` needs 3-level or 4-level I/O page tables to map DMA buffers above 64 MiB (e.g., if `dma_alloc` ever allocates above `PHYS_LOW_LIMIT` or maps user-loaned TX pages).
- **Target fix & done when:**
  - `dma_map()` / `dma_unmap()` accept a device/domain handle, dynamically map/unmap pages in the device's AMD-Vi (and later VT-d) I/O page table, and execute synchronous IOTLB invalidation + `COMPLETION_WAIT` before releasing unmapped pages.
  - NVMe and `virtio-net` run cleanly under QEMU with AMD-Vi enabled, and an out-of-domain DMA write is blocked and logged.

### C15. Lift the 8-bit APIC ID ceiling (`apic_id < 255`) for MSI-X on x2APIC bare metal

- **Where to look:**
  - [pci_irq.c](../src/projects/kernel/pci_irq.c) (`pci_msix_route`: `route->apic_id >= 255`)
  - [pci.c](../src/projects/kernel/pci.c) (`pci_enable_msi`: `apic_id >= 255`)
  - [acpi.c](../src/projects/kernel/acpi.c) (IVRS / DMAR discovery)
- **Claimed issue:**
  - Milestone 0 added x2APIC support for 32-bit APIC IDs, but MSI and MSI-X routing still reject any target CPU with `apic_id >= 255` because standard x86 MSI address format only has an 8-bit Destination ID field without IOMMU Interrupt Remapping.
- **Verify independently first:**
  - Check what APIC IDs your physical bare-metal target(s) assign in MADT and whether UEFI leaves x2APIC or Interrupt Remapping enabled at boot.
- **Target fix & done when:**
  - On hosts requiring APIC IDs ≥ 255 (or firmware-active IR), implement AMD-Vi / Intel VT-d Interrupt Remapping table programming for MSI-X entries; until then, ensure `irq_allocate()` falls back to a CPU with `apic_id < 255` rather than failing device bring-up when one is available.

### C16. Ground-truth Milestones 0–3 on physical x86-64 UEFI hardware before Milestone 5

- **Where to look:**
  - [docs/todo.md](./todo.md) (remaining physical hardware checks in Milestones 0, 1, and 3)
  - [src/system/uefi/loader.c](../src/system/uefi/loader.c)
  - [src/projects/kernel/kernel.c](../src/projects/kernel/kernel.c), [acpi.c](../src/projects/kernel/acpi.c), [drivers/nvme.c](../src/projects/kernel/drivers/nvme.c)
- **Status:**
  - An initial physical UEFI smoke boot reached the shell with 16 CPUs online, a calibrated LAPIC timer, a passing SMAP self-test, USB HID input, and RTL8168H networking via DHCP. The same boot logged xHCI descriptor and controller-start failures before another controller brought up the keyboard and mouse. The screenshot does not record the build revision or establish x2APIC, DMA isolation, or NVMe operation.
  - Full captures and a second hardware configuration remain outstanding. Real firmware and silicon can still surface assumptions that QEMU hides (ACPI edge cases, firmware-active IOMMU/xHCI/NVMe state, BAR alignments, and real NVMe timeouts and completion ordering).
- **Verify independently first:**
  - Boot the current UEFI image on physical x86-64 hardware via USB and capture full console/serial logs (`lspci`, `cpuinfo`, `meminfo`, `dmesg`, ACPI/DMAR/IVRS summary, SMAP self-test, LAPIC timer stability).
- **Target fix & done when:**
  - Physical UEFI smoke boot passes Milestone 0/1 checks cleanly and logs any real-hardware discrepancies as concrete follow-up fixes before starting Milestone 5 (PIE/ASLR/KASLR).

---

## 6. Documentation & scope hygiene

### C17. Explicitly document the role of `rtl8152` / `rtl8153` vs. the bare-metal PCIe NIC track

- **Where to look:**
  - [src/projects/kernel/README.md](../src/projects/kernel/README.md)
  - [src/projects/kernel/drivers/rtl815x.c](../src/projects/kernel/drivers/rtl815x.c)
  - [docs/todo.md](./todo.md) (Milestone 3)
- **Note:**
  - The Realtek `rtl8152` / `rtl8153` USB Ethernet drivers exist as a specialized **development tool**: running the Greenfield kernel inside the in-tree emulator compiled to WebAssembly in a browser, using Zadig + WebUSB passthrough to give the kernel raw Layer 2 Internet access without CORS restrictions.
  - They are **not** the path to a high-throughput bare-metal server NIC (which remains a multi-queue MSI-X + RSS PCIe NIC in Milestone 3).
- **Target fix & done when:**
  - Add a short note in [src/projects/kernel/README.md](../src/projects/kernel/README.md) (and driver header comment) stating that `rtl8152`/`rtl8153` is a browser-Wasm/WebUSB development transport so future contributors and agents keep it cleanly separated from the bare-metal PCIe NIC work.

---

## 7. Conformance with `memory.md` and `threading.md`

### C18. Extend and validate per-core server loops

- **Production GND:** `--loops=N` now creates independently pinned TCP and I/O loops, shares the read-only index, and keeps each loop's request arena and caches private. It is an opt-in IPv4 path; the single-loop default is unchanged. The full compact snapshot served warm requests on a second loop while a throttled cold read blocked the first. Same-loop requests still wait behind its synchronous read.

- **Kernel progress:** `BOOT_NET_BIND_SHARED` takes a TCP port and an online CPU mask. One pinned worker per CPU joins from the same process, and the port starts receiving only when the full set has joined. Keyed software steering keeps each IPv4/IPv6 flow and its quoted ICMP errors on the same worker. The membership is fixed until process teardown; this is not hardware RSS or dynamic load balancing.
- **Fixture:** `make kernel-net-flow-check` serves 128 IPv4/IPv6 HTTP requests per width on one port from independent pinned workers. It checks inactive-group behavior, stable SYN retransmits, matching ICMP quotations, exclusive rebind after teardown, and page reclamation. It uses a minimal test server, not the production TCP runtime. More workers did not improve this small fixed-batch test.
- **Baseline:** GND's 8,192-search full-snapshot check yielded identical checksums on 1, 2 and 4 TCG vCPUs, taking 8.81, 9.38 and 4.88 s respectively in one run. This excludes HTTP and block reads. The direct-Ethernet Docs run in C8 confirmed that booting more vCPUs did not move any of that workload's kernel calls off CPU 0. Neither server has per-core TCP loops yet.
- **Where to look:**
  - [threading.md](./threading.md#io-patterns) ("Loop per thread")
  - [src/shared/kernel_boot.h](../src/shared/kernel_boot.h) (`BOOT_NET_QUEUE`, `BOOT_NET_BIND_SHARED`)
  - [netprobe.c](../src/projects/kernel/tests/netprobe.c) (pinned and shared-listener fixtures)
  - [docs_start.c](../src/system/greenfield/docs_start.c), [gnd_start.c](../src/projects/kernel/gnd_start.c), [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) (single static TCP state, one `tcp_pump` loop)
  - [todo.md](./todo.md) Milestone 2 ("Support shared-nothing per-core I/O pinning", marked done)
- **Claimed issue:**
  - The kernel can steer a modern virtio-net queue pair to a pinned thread, but in a 2026-11-29 review the only `BOOT_NET_QUEUE` call outside the kernel was in the `netprobe` test fixture. Docs and GND still run one TCP stack and one event loop on the boot CPU. The server pattern prescribed by threading.md (k event loops, each owning its `Io`, connection pool and request arenas, sharing nothing) is therefore not exercised by any real workload, so Milestone 2's "done" covers the mechanism only.
  - The TCP stack keeps its connection table, flow table and timers in file-scope statics, which suggests it cannot be instantiated once per loop without refactoring.
- **Verify next:**
  - Verify shared-listener IPv6 neighbor ownership and link recovery. Design the Docs journal and WebSocket fan-out ownership before enabling Docs.
  - Run longer load sweeps on physical hardware with a multiqueue NIC before changing default worker counts.
- **Target fix & done when:**
  - TCP state is an object owned by one loop, and Docs and GND can start k loops pinned to k CPUs, each with its own queue pair, without shared mutable state on the request path.
  - A multi-vCPU benchmark shows mixed HTTP throughput scaling up from one to two and four loops (this depends on C8/C9 removing the boot-CPU bottlenecks).

### C19. Kernel limits are below the `memory.md` / `threading.md` budgets, and the guest shrinks the spec to fit

- **Where to look:**
  - [elf.h](../src/projects/kernel/elf.h) (`USER_HEAP` 4 GiB, `USER_HEAP_LIMIT` 32 GiB, `USER_THREAD_SLOTS = 16`, `USER_THREAD_STACK = 512 KiB`)
  - [vm.h](../src/projects/kernel/vm.h) (`VM_REGIONS = 96`), [vm.c](../src/projects/kernel/vm.c) (`vm_reserve_range` linear scan)
  - [memory.h](../src/shared/memory.h) (`SCRATCH_RESERVE` 64 MiB under `GREENFIELD_GUEST`) and the kernel [Makefile](../src/projects/kernel/Makefile) rule defining `GREENFIELD_GUEST` for `memory.o`
  - [docs_start.c](../src/system/greenfield/docs_start.c) (1 MiB scratch arena), [gnd/server.c](../src/projects/gnd/server.c) (32 MiB `perm`)
  - [memory.md](./memory.md#address-space-budget) and [threading.md](./threading.md#constants)
- **Claimed issue:**
  - The specs say: reserve generously (M6), `perm` 64 GiB, scratch 16 GiB (two per thread), a 208 GiB heap span, `WORKERS_MAX` 256, 8 MiB stacks. The kernel offers a 28 GiB user window, at most 96 reservations per address space, 16 thread slots and 512 KiB stacks. Instead of the kernel implementing the spec's budget, the guest build and applications reduce their reservations with `#ifdef GREENFIELD_GUEST` and smaller constants.
  - Milestone 2 marks "remove tight memory ceilings" as done with the 28 GiB window, so this gap is no longer visible in [todo.md](./todo.md).
  - `par_stream` reserves one arena per window slot (up to 1024); with 96 regions shared with every other arena, the stream window on the guest may be much smaller than on Linux.
- **Verify independently first:**
  - Confirm the constants and find every guest-only override of spec constants (`grep -rn GREENFIELD_GUEST src`).
  - Measure the actual `par_stream` window reached on a four-vCPU guest versus Linux.
  - Check what limits the user window today (page-table layout, `USER_THREAD_BASE` placement, the 64 GiB physical cap) and whether reservations need any per-granule bookkeeping.
- **Target fix & done when:**
  - Reservations are tracked in a structure that scales to thousands of ranges (e.g. a sorted range set), the user window covers the spec's budget (on the order of the 128 TiB user half), thread stacks are 8 MiB with a guard granule, and the thread-slot limit matches the executor's `WORKERS_MAX` or the online CPU count by documented design.
  - `GREENFIELD_GUEST` no longer changes spec constants, and the memory.md verification tests run unchanged on the guest.

### C20. Guest programs miss hardening and baseline requirements from `memory.md`

- **Where to look:**
  - Kernel [Makefile](../src/projects/kernel/Makefile) (`CFLAGS`, `DOCS_FLAGS`)
  - [memory.md](./memory.md#hardening) and [memory.md](./memory.md#compilation-requirements)
  - [todo.md](./todo.md) Milestone 5 (already tracks stack canaries, static PIE and user ASLR, KASLR)
- **Claimed issue:**
  - memory.md calls its hardening section "requirements, not options" and requires `-march=x86-64-v2`, `-fstack-protector-strong`, `-static-pie`, `-fcf-protection=full` and shadow stacks. Guest userland, including the TLS-terminating Docs build, is compiled from `CFLAGS` with `-march=x86-64 -mgeneral-regs-only -fno-pic -fno-stack-protector` and without `-fcf-protection`.
  - Milestone 5 covers canaries and PIE/ASLR but not CET (user shadow stacks and IBT landing pads, which need kernel support for `CR4.CET`, `IA32_U_CET`/`IA32_PL3_SSP` and per-thread shadow-stack allocation) or the x86-64-v2 baseline.
- **Verify independently first:**
  - Confirm the effective flags for every guest object (`make -n` on a Docs/GND build) and check whether any profile (e.g. `KERNEL_DOCS_AES=1`) differs.
  - Check whether the QEMU CPU model (`qemu64`) is the only reason for the `x86-64` baseline, and which CET features QEMU TCG/KVM and the Lenovo test machine expose.
- **Target fix & done when:**
  - Either the guest build meets memory.md's compilation requirements (with kernel CET support and a matching QEMU CPU model), or memory.md documents each guest exception with its reason and the milestone that removes it.
  - Milestone 5 lists CET and the baseline alongside canaries and PIE.

---

## 8. Deployment readiness

### C21. No automatic DHCP renewal; IPv4 service stops at lease expiry

- **Where to look:**
  - [tcp_greenfield.c](../src/system/greenfield/tcp_greenfield.c) (`tcp_pump` lease-expiry block, `tcp_transport_error`)
  - [net_greenfield.c](../src/system/greenfield/net_greenfield.c) (`net_open`)
  - The `dhcp` userland tool and [src/projects/kernel/README.md](../src/projects/kernel/README.md) ("Network tools", "there is no background DHCP client")
- **Claimed issue:**
  - When the IPv4 lease expires, `tcp_pump` disables IPv4, closes every IPv4 connection and then polls once per second for a new configuration. Nothing renews the lease automatically; an operator has to run `dhcp`/`dhcp renew`. A DHCP-configured server therefore drops all IPv4 clients at the first expiry. Static configuration and IPv6 SLAAC are not affected.
  - The README says an expired lease "stops a running TCP listener"; the code instead suspends IPv4 and resumes automatically once a valid configuration appears.
- **Verify independently first:**
  - Confirm in the isolated Ethernet fixture (which already covers lease renewal and expiry) that established IPv4 connections are closed at expiry and that the listener resumes after a manual `dhcp`.
  - Check whether any boot profile (`BOOT_AUTO_DHCP`, the Lenovo images) renews on its own.
- **Target fix & done when:**
  - A server process (or a kernel-side or dedicated helper, by documented design) renews at T1 and rebinds at T2 without operator action, with an isolated-fixture test proving that established IPv4 connections survive a renewal.
  - The README describes the actual expiry behaviour.
