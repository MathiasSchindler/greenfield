#include "virtio_net.h"
#include "virtio_pci.h"
#include "kernel.h"
#include "port.h"
#ifdef UEFI_AMDVI
#include "amdvi.h"
#include "vm.h"
#endif

enum {
    QUEUE = 256, MAX_PAIRS = 2, RX_BUFFERS = 16, TX_BUFFERS = 16,
    LEGACY_HEADER = 10, MODERN_HEADER = 12, PACKET = NET_FRAME_MAX + MODERN_HEADER,
    FEATURES = 0, DRIVER_FEATURES = 4, QUEUE_PFN = 8, QUEUE_SIZE = 12,
    QUEUE_SELECT = 14, QUEUE_KICK = 16, STATUS = 18, CONFIG = 20,
    ACK = 1, DRIVER = 2, READY = 4, DEVICE_WRITES = 2,
    FEATURE_MAC = 1 << 5, FEATURE_STATUS = 1 << 16, FEATURE_CTRL = 1 << 17,
    FEATURE_MQ = 1 << 22, FEATURE_EVENT_IDX = 1u << 29,
    NO_INTERRUPT = 1, NO_NOTIFY = 1, DESC_NEXT = 1, TX_CHAIN = 3
};
#define TX_TIMEOUT_NS 100000000ull

typedef struct Desc { u64 addr; u32 len; u16 flags, next; } Desc;
typedef struct Used { u32 id, len; } Used;
typedef struct Ring {
    Desc desc[QUEUE];
    u16 avail_flags, avail_index, avail[QUEUE];
    u16 used_event;
    _Alignas(4096) volatile u16 used_flags;
    volatile u16 used_index;
    volatile Used used[QUEUE];
    volatile u16 avail_event;
} Ring;

_Static_assert(sizeof(Desc) == 16 && __builtin_offsetof(Ring, used_flags) == 8192 &&
               __builtin_offsetof(Ring, used_event) == 4612 &&
               __builtin_offsetof(Ring, avail_event) == 10244, "split virtqueue layout");
_Static_assert(TX_BUFFERS * TX_CHAIN <= QUEUE, "TX chains fit in the descriptor table");

typedef struct TxSlot {
    bool busy;
    u32 count;
    const void *owner;
    NetDmaSpan span[TX_CHAIN - 1];
    u64 deadline;
} TxSlot;

typedef struct PairDma {
    Ring rx, tx;
    u8 buffers[RX_BUFFERS][PACKET], send_buffers[TX_BUFFERS][PACKET];
} PairDma;

typedef struct Pair {
    PairDma *dma;
    VirtioQueue receive, transmit;
    TxSlot pending[TX_BUFFERS];
    const void *affinity_owner;
    u16 rx_seen, tx_seen, rx_added, tx_added;
    u32 tx_depth, affinity_cpu;
    bool tx_wait;
} Pair;

static Pair pairs[MAX_PAIRS];
static PairDma rings[MAX_PAIRS];
static struct Control {
    _Alignas(4096) Desc desc[4];
    u16 avail[7];
    _Alignas(4) volatile u16 used_flags, used_index;
    volatile Used used[4];
    volatile u16 avail_event;
    u8 request[4];
    volatile u8 response;
} control;
static VirtioQueue control_queue;

static VirtioPci modern;
static u64 config_interrupts, config_seen, retired_interrupts;
static u8 address[6];
static u16 ports, pair_count = 1, header, rx_selected;
static u32 irq, generation;
static int claimed_slot = -1;
static bool active, blocked, link_status, link_up, event_idx;
static bool completion_wait, completion_ready;
#ifdef UEFI_AMDVI
static bool mapped_rings, mapped_control;
static u16 requester;
#endif
#ifdef NET_TX_FAULT_TEST
static bool fault_seen, fault_stall;
#endif
static u32 loans, tx_depth;
static u64 loan_bytes, tx_full, tx_resets, tx_peak, observed_now;
static u64 queue_publishes, queue_frames, rx_kicks, tx_kicks;

static void zero(void *ptr, usize size) {
    __asm__ volatile("rep stosb" : "+D"(ptr), "+c"(size) : "a"(0u) : "memory");
}

static void set_interrupt(Ring *r, u16 seen, bool armed) {
    if (event_idx)
        __atomic_store_n(&r->used_event, armed ? seen : (u16)(seen - 1), __ATOMIC_RELAXED);
    else
        __atomic_store_n(&r->avail_flags, armed ? 0 : NO_INTERRUPT, __ATOMIC_RELAXED);
}

bool virtio_net_msi(void) { return active && modern.common; }

bool virtio_net_pinned(const void *owner, u32 cpu) {
    if (!virtio_net_msi()) return false;
    for (u16 i = 0; i < pair_count; i++)
        if (pairs[i].affinity_owner == owner && pairs[i].affinity_cpu == cpu) return true;
    return false;
}

i64 virtio_net_pin(const void *owner, u32 cpu, usize pair) {
    if (!virtio_net_msi()) return BOOT_UNSUPPORTED;
    if (pair >= pair_count) return BOOT_INVALID;
    Pair *p = &pairs[pair];
    if (p->affinity_owner == owner && p->affinity_cpu == cpu) return 0;
    if (p->affinity_owner) return BOOT_NO_SPACE;
    for (u16 i = 0; i < pair_count; i++)
        if (pairs[i].affinity_owner && pairs[i].affinity_cpu == cpu) return BOOT_NO_SPACE;
    if (!virtio_queue_affinity(&modern, &p->receive, &p->transmit, cpu)) return BOOT_NO_SPACE;
    p->affinity_owner = owner;
    p->affinity_cpu = cpu;
    return 0;
}

static bool receive_owned(const Pair *p, u32 cpu) {
    return cpu == BOOT_THREAD_ANY || (p->affinity_owner && p->affinity_cpu == cpu);
}

static void arm_on(u32 cpu) {
    if ((!irq && !virtio_net_msi()) || blocked) return;
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        if (!receive_owned(p, cpu)) continue;
        set_interrupt(&p->dma->rx, p->rx_seen, true);
        set_interrupt(&p->dma->tx, p->tx_seen, p->tx_wait || completion_wait);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void virtio_net_arm(void) { arm_on(BOOT_THREAD_ANY); }

void virtio_net_disarm(void) {
    completion_ready = false;
    if ((!irq && !virtio_net_msi()) || blocked) return;
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        if (p->affinity_owner && p->affinity_cpu) continue;
        set_interrupt(&p->dma->rx, p->rx_seen, false);
        set_interrupt(&p->dma->tx, p->tx_seen, false);
    }
}

static bool legacy_queue(Ring *r, u16 which) {
    out16(ports + QUEUE_SELECT, which);
    if (in16(ports + QUEUE_SIZE) != QUEUE || in32(ports + QUEUE_PFN)) return false;
    out32(ports + QUEUE_PFN, (u32)((usize)r >> 12));
    return true;
}

static bool modern_pair(Pair *p, u16 which) {
    u32 cpus = irq_cpu_count();
    u32 rx_cpu = (1u + 2u * which) % cpus, tx_cpu = (2u + 2u * which) % cpus;
    return virtio_queue_init(&modern, &p->receive, (u16)(2 * which), QUEUE, rx_cpu,
                             (usize)p->dma->rx.desc, (usize)&p->dma->rx.avail_flags, (usize)&p->dma->rx.used_flags) &&
           virtio_queue_init(&modern, &p->transmit, (u16)(2 * which + 1), QUEUE, tx_cpu,
                             (usize)p->dma->tx.desc, (usize)&p->dma->tx.avail_flags, (usize)&p->dma->tx.used_flags);
}

static bool enable_pairs(void) {
    control.request[0] = 4; /* VIRTIO_NET_CTRL_MQ */
    control.request[1] = 0; /* VIRTIO_NET_CTRL_MQ_VQ_PAIRS_SET */
    control.request[2] = (u8)pair_count;
    control.request[3] = 0;
    control.response = 0xff;
    control.desc[0] = (Desc){(u64)control.request, sizeof control.request, DESC_NEXT, 1};
    control.desc[1] = (Desc){(u64)&control.response, 1, DEVICE_WRITES, 0};
    __atomic_store_n(&control.avail[1], 1, __ATOMIC_RELEASE);
    virtio_notify(&control_queue);
    u64 start = clock_ns();
    while (!__atomic_load_n(&control.used_index, __ATOMIC_ACQUIRE)) {
        if (clock_ns() - start >= TX_TIMEOUT_NS) return false;
        cpu_relax();
    }
    return control.used_index == 1 && control.used[0].id == 0 &&
           control.used[0].len == 1 && control.response == 0;
}

static bool open_modern(void) {
    if (!virtio_begin(&modern)) return false;
    u64 features = virtio_features(&modern);
    if (!(features & FEATURE_MAC)) return false;
    u64 accepted = features & (FEATURE_MAC | FEATURE_STATUS | FEATURE_EVENT_IDX);
    u16 max_pairs = 1;
    if ((features & (FEATURE_MQ | FEATURE_CTRL)) == (FEATURE_MQ | FEATURE_CTRL)) {
        u8 value[2];
        if (!virtio_config_read(&modern, 8, value, sizeof value)) return false;
        max_pairs = (u16)(value[0] | (u16)value[1] << 8);
        if (max_pairs > 1 && max_pairs < 0x8000 && modern.msix.count >= 6) {
            pair_count = MAX_PAIRS;
            accepted |= FEATURE_MQ | FEATURE_CTRL;
        }
    }
    if (!virtio_negotiate(&modern, accepted) ||
        !virtio_config_read(&modern, 0, address, sizeof address) ||
        !virtio_config_irq(&modern, &config_interrupts)) return false;
    event_idx = (accepted & FEATURE_EVENT_IDX) != 0;
    link_status = (accepted & FEATURE_STATUS) != 0;
    header = MODERN_HEADER;
#ifdef UEFI_AMDVI
    _Static_assert(!(sizeof rings % PAGE) && !(sizeof control % PAGE), "VirtIO DMA uses dedicated pages");
    mapped_rings = amdvi_map(requester, (u64)rings, sizeof rings / PAGE, DMA_BIDIRECTIONAL);
    if (!mapped_rings) return false;
    if (pair_count > 1) {
        mapped_control = amdvi_map(requester, (u64)&control, sizeof control / PAGE, DMA_BIDIRECTIONAL);
        if (!mapped_control) return false;
    }
#endif
    for (u16 i = 0; i < pair_count; i++) {
        set_interrupt(&pairs[i].dma->rx, 0, false);
        set_interrupt(&pairs[i].dma->tx, 0, false);
        if (!modern_pair(&pairs[i], i)) return false;
    }
    if (pair_count > 1 && !virtio_queue_init(&modern, &control_queue, (u16)(2 * max_pairs), 4, 0,
                         (usize)control.desc, (usize)control.avail, (usize)&control.used_flags)) return false;
    if (!virtio_ready(&modern) || (pair_count > 1 && !enable_pairs())) return false;
    serial_text(pair_count > 1 ? "kernel: virtio-net modern PCI MMIO + MSI-X (2 queue pairs)\n" :
                                 "kernel: virtio-net modern PCI MMIO + MSI-X (1 queue pair)\n");
    return true;
}

static bool open_legacy(void) {
    const PciDevice *dev = &modern.dev;
    u32 bar = pci_read32(dev, 16);
    if (!(bar & 1) || (bar & ~3u) > 0xffe0 || !(bar & ~3u)) return false;
    ports = (u16)(bar & ~3u);
    u32 interrupt = pci_read32(dev, 0x3c);
    u32 pin = interrupt >> 8 & 255, line = interrupt & 255;
    const PciDevice lpc = pci_device(0, 31, 0);
    if (line != 255 && !dev->bus && dev->slot < 25 && pin >= 1 && pin <= 4 && pci_read32(&lpc, 0) == 0x29188086u)
        irq = 20 + (dev->slot + pin - 1) % 4;
    else if (line >= 9 && line <= 12) irq = line;
    if (!net_irq_prepare(irq)) irq = 0;
    pci_write16(dev, 4, (u16)((pci_read32(dev, 4) & ~0x400u) | (irq ? 5 : 0x405)));
    out8(ports + STATUS, 0);
    out8(ports + STATUS, ACK | DRIVER);
    u32 features = in32(ports + FEATURES) & (FEATURE_MAC | FEATURE_STATUS | FEATURE_EVENT_IDX);
    event_idx = (features & FEATURE_EVENT_IDX) != 0;
    link_status = (features & FEATURE_STATUS) != 0;
    header = LEGACY_HEADER;
    out32(ports + DRIVER_FEATURES, features);
    set_interrupt(&pairs[0].dma->rx, 0, false);
    set_interrupt(&pairs[0].dma->tx, 0, false);
    if (!(features & FEATURE_MAC) || !legacy_queue(&pairs[0].dma->rx, 0) || !legacy_queue(&pairs[0].dma->tx, 1))
        return false;
    for (u16 i = 0; i < 6; i++) address[i] = in8((u16)(ports + CONFIG + i));
    out8(ports + STATUS, ACK | DRIVER | READY);
    return true;
}

static u64 queue_interrupts(void) {
    u64 total = load_acquire(&config_interrupts);
    for (u16 i = 0; i < pair_count; i++)
        total += load_acquire(&pairs[i].receive.interrupts) + load_acquire(&pairs[i].transmit.interrupts);
    return total;
}

static bool reset(void) {
    if (!modern.common && !ports) return true;
    if (modern.common) {
        bool stopped = virtio_reset(&modern);
#ifdef UEFI_AMDVI
        if (mapped_rings) amdvi_unmap(requester, (u64)rings, sizeof rings / PAGE);
        if (mapped_control) amdvi_unmap(requester, (u64)&control, sizeof control / PAGE);
        mapped_rings = mapped_control = false;
#endif
        if (!stopped) return false;
    } else {
        out8(ports + STATUS, 0);
        if (in8(ports + STATUS)) return false;
    }
    ports = 0;
    irq = 0;
    retired_interrupts += queue_interrupts();
    pair_count = 1;
    rx_selected = 0;
    loans = tx_depth = 0;
    event_idx = completion_wait = completion_ready = false;
    config_interrupts = config_seen = 0;
    zero(pairs, sizeof pairs);
    zero(rings, sizeof rings);
    zero(&control, sizeof control);
    zero(&control_queue, sizeof control_queue);
    return true;
}

static bool read_link(void) {
    if (!modern.common) return (in16(ports + CONFIG + 6) & 1) != 0;
    u8 bytes[2];
    return virtio_config_read(&modern, 6, bytes, sizeof bytes) && (bytes[0] & 1);
}

bool virtio_net_open(u8 *mac) {
    if (blocked) return false;
    if (active && !modern.common && current_cpu()->id) return false;
    if (!active) {
        zero(&modern, sizeof modern);
        int mode = virtio_find(&modern, 1);
        if (mode == VIRTIO_ABSENT) return false;
#ifdef UEFI_AMDVI
        if (mode == VIRTIO_LEGACY) return false;
        if (mode == VIRTIO_MODERN) requester = pci_requester(&modern.dev);
#endif
        if (mode == VIRTIO_LEGACY && current_cpu()->id) return false;
        for (u16 i = 0; i < MAX_PAIRS; i++) pairs[i].dma = &rings[i];
        if (mode == VIRTIO_INVALID || !(mode == VIRTIO_MODERN ? open_modern() : open_legacy())) {
            serial_text("kernel: virtio-net transport setup failed\n");
            blocked = !reset();
            return false;
        }
        claimed_slot = modern.dev.slot;
        active = true;
        link_up = !link_status || read_link();
        for (u16 i = 0; i < pair_count; i++) {
            Pair *p = &pairs[i];
            for (u16 j = 0; j < RX_BUFFERS; j++) {
                p->dma->rx.desc[j] = (Desc){(u64)p->dma->buffers[j], (u32)(NET_FRAME_MAX + header), DEVICE_WRITES, 0};
                p->dma->rx.avail[j] = j;
            }
            p->rx_added = RX_BUFFERS;
        }
        virtio_net_kick();
    }
    for (usize i = 0; i < 6; i++) mac[i] = address[i];
    return true;
}

static void release_rx(Pair *p) {
    p->dma->rx.avail[p->rx_added++ % QUEUE] = (u16)p->dma->rx.used[p->rx_seen++ % QUEUE].id;
}

static i64 rx_peek_on(u32 cpu, u8 **frame) {
    if (!active) return BOOT_INVALID;
    for (u16 i = 0; i < pair_count; i++) {
        u16 which = (u16)((rx_selected + i) % pair_count);
        Pair *p = &pairs[which];
        if (!receive_owned(p, cpu)) continue;
        for (usize n = 0; n < RX_BUFFERS; n++) {
            u16 used = __atomic_load_n(&p->dma->rx.used_index, __ATOMIC_ACQUIRE);
            if (p->rx_seen == used) break;
            if ((u16)(used - p->rx_seen) > RX_BUFFERS) return BOOT_INVALID;
            Used item = p->dma->rx.used[p->rx_seen % QUEUE];
            if (item.id >= RX_BUFFERS) return BOOT_INVALID;
            usize len = item.len >= header && item.len <= (u32)(NET_FRAME_MAX + header) ? item.len - header : 0;
            if (len >= 14) {
                *frame = p->dma->buffers[item.id] + header;
                rx_selected = which;
                return (i64)len;
            }
            release_rx(p);
        }
    }
    return 0;
}

i64 virtio_net_rx_peek(u8 **frame) { return rx_peek_on(BOOT_THREAD_ANY, frame); }

void virtio_net_rx_release(void) {
    release_rx(&pairs[rx_selected]);
    rx_selected = (u16)((rx_selected + 1) % pair_count);
}

static bool reap_tx(void) {
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        u16 used = __atomic_load_n(&p->dma->tx.used_index, __ATOMIC_ACQUIRE);
        if ((u16)(used - p->tx_seen) > TX_BUFFERS) return false;
        while (p->tx_seen != used) {
            u32 head = p->dma->tx.used[p->tx_seen++ % QUEUE].id, id = head / TX_CHAIN;
            if (id >= TX_BUFFERS || head % TX_CHAIN || !p->pending[id].busy) return false;
            if (p->pending[id].count) loans--;
            p->pending[id].busy = false;
            p->tx_depth--;
            tx_depth--;
            if (completion_wait) {
                completion_wait = false;
                completion_ready = true;
            }
        }
    }
    return true;
}

static Pair *tx_pair(const u8 *frame, usize len) {
    const Cpu *cpu = current_cpu();
    for (u16 i = 0; i < pair_count; i++)
        if (pairs[i].affinity_owner == cpu->current && pairs[i].affinity_cpu == cpu->id) return &pairs[i];
    if (pair_count == 1 || len < 34 || frame[12] != 8 || frame[13] != 0) return &pairs[0];
    u32 hash = frame[29] ^ frame[33];
    usize transport = 14 + (usize)(frame[14] & 15) * 4;
    if ((frame[23] == 6 || frame[23] == 17) && len >= transport + 4)
        hash ^= frame[transport + 1] ^ frame[transport + 3];
    return &pairs[hash % pair_count];
}

i64 virtio_net_queue_loan(const u8 *frame, usize size, const NetDmaSpan *parts, u32 count, const void *owner) {
    if (!active || blocked || size < 14 || size > NET_FRAME_MAX || count >= TX_CHAIN) return BOOT_INVALID;
    Pair *p = tx_pair(frame, size);
    u32 id = 0;
    while (id < TX_BUFFERS && p->pending[id].busy) id++;
    p->tx_wait = id == TX_BUFFERS;
    if (p->tx_wait) { tx_full++; return BOOT_NO_SPACE; }
    for (usize i = 0; i < size; i++) p->dma->send_buffers[id][header + i] = frame[i];
    u32 head = id * TX_CHAIN;
    p->dma->tx.desc[head] = (Desc){(u64)p->dma->send_buffers[id], (u32)(size + header),
                             count ? DESC_NEXT : 0, (u16)(head + 1)};
    for (u32 i = 0; i < count; i++) {
        p->dma->tx.desc[head + 1 + i] = (Desc){parts[i].addr, parts[i].len,
                                          i + 1 < count ? DESC_NEXT : 0, (u16)(head + 2 + i)};
        p->pending[id].span[i] = parts[i];
        loan_bytes += parts[i].len;
    }
    if (count) loans++;
#ifdef NET_TX_FAULT_TEST
    if (count && !fault_seen) fault_seen = fault_stall = true;
#endif
    p->pending[id].count = count;
    p->pending[id].owner = owner;
    p->pending[id].deadline = observed_now + TX_TIMEOUT_NS;
    p->pending[id].busy = true;
    p->tx_depth++;
    tx_peak = max_size(tx_peak, ++tx_depth);
    p->dma->tx.avail[p->tx_added++ % QUEUE] = (u16)head;
    return (i64)size;
}

i64 virtio_net_queue(const u8 *frame, usize size) { return virtio_net_queue_loan(frame, size, 0, 0, 0); }

static void reset_tx(void) {
    tx_resets++;
    active = false;
    blocked = !reset();
#ifdef NET_TX_FAULT_TEST
    fault_stall = false;
#endif
}

u64 virtio_net_deadline(void) {
    u64 deadline = 0;
    if (tx_depth && !blocked) for (u16 p = 0; p < pair_count; p++) {
        for (usize i = 0; i < TX_BUFFERS; i++) {
            const TxSlot *s = &pairs[p].pending[i];
            if (s->busy && (!deadline || s->deadline < deadline)) deadline = s->deadline;
        }
    }
    return deadline;
}

bool virtio_net_service(u64 now) {
    if (!active || blocked) return false;
    observed_now = now;
    if (reap_tx()) {
        u64 deadline = virtio_net_deadline();
        if (!deadline || now < deadline) return true;
    }
    reset_tx();
    return false;
}

void virtio_net_end(const void *owner) {
    if (!active || blocked) return;
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        if (p->affinity_owner != owner) continue;
        if (p->affinity_cpu && !virtio_queue_affinity(&modern, &p->receive, &p->transmit, 0)) {
            reset_tx();
            return;
        }
        p->affinity_owner = 0;
    }
    if (!reap_tx()) { reset_tx(); return; }
    if (loans) for (u16 p = 0; p < pair_count; p++) {
        for (usize i = 0; i < TX_BUFFERS; i++)
            if (pairs[p].pending[i].busy && pairs[p].pending[i].owner == owner) { reset_tx(); return; }
    }
}

void virtio_net_wait_tx(void) { completion_wait = true; }

bool virtio_net_loan_busy(u64 addr, usize size) {
    if (!loans) return false;
    for (u16 p = 0; p < pair_count; p++) for (usize i = 0; i < TX_BUFFERS; i++) {
        const TxSlot *s = &pairs[p].pending[i];
        if (!s->busy) continue;
        for (usize j = 0; j < s->count; j++) {
            NetDmaSpan span = s->span[j];
            if (addr < span.addr + span.len && span.addr < addr + size) return true;
        }
    }
    return false;
}

u64 virtio_net_stat(usize which) {
    if (which == BOOT_NET_IRQS) return retired_interrupts + queue_interrupts();
    if (which == BOOT_NET_DMA_BYTES) return loan_bytes;
    if (which == BOOT_NET_TX_FULL) return tx_full;
    if (which == BOOT_NET_TX_RESETS) return tx_resets;
    if (which == BOOT_NET_TX_PEAK) return tx_peak;
    if (which == BOOT_NET_EVENT_IDX) return event_idx;
    if (which == BOOT_NET_QUEUE_PUBLISHES) return queue_publishes;
    if (which == BOOT_NET_QUEUE_FRAMES) return queue_frames;
    if (which == BOOT_NET_RX_KICKS) return rx_kicks;
    return tx_kicks;
}

static bool publish(Ring *r, u16 next) {
    u16 first = r->avail_index;
    if (first == next) return false;
    __atomic_store_n(&r->avail_index, next, __ATOMIC_RELEASE);
    queue_publishes++;
    queue_frames += (u16)(next - first);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!event_idx) return !(r->used_flags & NO_NOTIFY);
    u16 event = r->avail_event;
    return (u16)(next - event - 1) < (u16)(next - first);
}

void virtio_net_kick(void) {
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        if (publish(&p->dma->rx, p->rx_added)) {
            if (modern.common) virtio_notify(&p->receive);
            else out16(ports + QUEUE_KICK, 0);
            rx_kicks++;
        }
#ifdef NET_TX_FAULT_TEST
        if (fault_stall) continue;
#endif
        if (publish(&p->dma->tx, p->tx_added)) {
            if (modern.common) virtio_notify(&p->transmit);
            else out16(ports + QUEUE_KICK, 1);
            tx_kicks++;
        }
    }
}

i64 virtio_net_write(const u8 *frame, usize size) {
    i64 n = virtio_net_queue(frame, size);
    virtio_net_kick();
    return n;
}

u32 virtio_net_irq(void) { return irq; }

static void check_link(void) {
    bool up = read_link();
    if (up != link_up) { link_up = up; generation++; }
}

bool virtio_net_link(void) {
    if (active && link_status) check_link();
    return link_up;
}

bool virtio_net_claims(u8 bus, u8 slot, u8 function) {
    return !blocked && claimed_slot == slot && modern.dev.bus == bus && modern.dev.function == function;
}

u32 virtio_net_state(void) {
    if (!active) return BOOT_NET_INACTIVE;
    if (!link_status) return BOOT_NET_UNKNOWN;
    return virtio_net_link() ? BOOT_NET_UP : BOOT_NET_DOWN;
}

u32 virtio_net_generation(void) {
    if (virtio_net_msi()) {
        u64 events = load_acquire(&config_interrupts);
        if (events != config_seen) { config_seen = events; if (link_status) check_link(); }
    }
    return generation;
}

bool virtio_net_ready(void) { return !active || blocked || virtio_net_rx_ready() || virtio_net_tx_ready(); }

static bool rx_ready_on(u32 cpu) {
    if (!active || blocked) return false;
    for (u16 i = 0; i < pair_count; i++) {
        const Pair *p = &pairs[i];
        if (receive_owned(p, cpu) && p->rx_seen != load_acquire(&p->dma->rx.used_index)) return true;
    }
    return false;
}

bool virtio_net_rx_ready(void) { return rx_ready_on(BOOT_THREAD_ANY); }

bool virtio_net_tx_ready(void) {
    if (!active || blocked) return false;
    if (completion_ready) return true;
    for (u16 i = 0; i < pair_count; i++) {
        Pair *p = &pairs[i];
        if ((p->tx_wait && p->tx_depth < TX_BUFFERS) ||
            ((p->tx_wait || completion_wait) && p->tx_seen != load_acquire(&p->dma->tx.used_index))) return true;
    }
    return false;
}

void virtio_net_ack(void) {
    if (ports && (in8((u16)(ports + 19)) & 2) && link_status) check_link();
}

static bool service_device(u64 now) {
    u64 resets = virtio_net_stat(BOOT_NET_TX_RESETS);
    if (virtio_net_service(now)) return true;
    if (virtio_net_stat(BOOT_NET_TX_RESETS) != resets)
        serial_text("kernel: virtio TX stalled or invalid; stopped networking for this command\n");
    return false;
}

const NetDeviceOps virtio_net_device = {
    .open = virtio_net_open, .link = virtio_net_link, .generation = virtio_net_generation,
    .service = service_device, .ready = virtio_net_ready, .rx_ready = virtio_net_rx_ready,
    .tx_ready = virtio_net_tx_ready, .deadline = virtio_net_deadline, .rx_peek = virtio_net_rx_peek,
    .rx_release = virtio_net_rx_release, .write = virtio_net_write, .kick = virtio_net_kick,
    .stat = virtio_net_stat, .pin = virtio_net_pin, .pinned = virtio_net_pinned,
    .rx_ready_on = rx_ready_on, .rx_peek_on = rx_peek_on, .arm_on = arm_on,
};
