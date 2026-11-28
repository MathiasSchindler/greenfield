#include "virtio_net.h"
#include "cpu.h"
#include "kernel_boot.h"
#include "port.h"

enum {
    QUEUE = 256, RX_BUFFERS = 16, TX_BUFFERS = 16, HEADER = 10, PACKET = NET_FRAME_MAX + HEADER,
    PCI_ADDR = 0xcf8, PCI_DATA = 0xcfc,
    FEATURES = 0, DRIVER_FEATURES = 4, QUEUE_PFN = 8, QUEUE_SIZE = 12,
    QUEUE_SELECT = 14, QUEUE_KICK = 16, STATUS = 18, CONFIG = 20,
    ACK = 1, DRIVER = 2, READY = 4, FAILED = 128, DEVICE_WRITES = 2,
    FEATURE_MAC = 1 << 5, FEATURE_STATUS = 1 << 16, FEATURE_EVENT_IDX = 1u << 29,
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
               __builtin_offsetof(Ring, avail_event) == 10244,
               "legacy virtqueue layout");
_Static_assert(TX_BUFFERS * TX_CHAIN <= QUEUE, "TX chains fit in the descriptor table");

static Ring rx, tx;
static u8 buffers[RX_BUFFERS][PACKET], send_buffers[TX_BUFFERS][PACKET], address[6];
static u16 ports, rx_seen, tx_seen, rx_added, tx_added;
static u32 irq;
static int claimed_slot = -1;
static u32 generation;
static bool link_status, link_up;
static bool event_idx, tx_wait, blocked;
static bool completion_wait, completion_ready;
#ifdef NET_TX_FAULT_TEST
static bool fault_seen, fault_stall;
#endif
typedef struct TxSlot {
    bool busy;
    u32 count;
    const void *owner;
    NetDmaSpan span[TX_CHAIN - 1];
    u64 deadline;
} TxSlot;
static TxSlot pending[TX_BUFFERS];
static u32 loans, tx_depth;
static u64 loan_bytes, tx_full, tx_resets, tx_peak, observed_now;
static u64 queue_publishes, queue_frames, rx_kicks, tx_kicks;

static void zero(void *ptr, usize size) {
    __asm__ volatile("rep stosb" : "+D"(ptr), "+c"(size) : "a"(0u) : "memory");
}

static u32 pci_read(u32 dev, u32 reg) {
    out32(PCI_ADDR, 0x80000000u | (dev << 11) | reg);
    return in32(PCI_DATA);
}

static void set_interrupt(Ring *r, u16 seen, bool armed) {
    if (event_idx)
        __atomic_store_n(&r->used_event, armed ? seen : (u16)(seen - 1), __ATOMIC_RELAXED);
    else
        __atomic_store_n(&r->avail_flags, armed ? 0 : NO_INTERRUPT, __ATOMIC_RELAXED);
}

void virtio_net_arm(void) {
    if (!irq || blocked) return;
    set_interrupt(&rx, rx_seen, true);
    set_interrupt(&tx, tx_seen, tx_wait || completion_wait);
    /* Publish the thresholds before checking the used indices for a raced completion. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void virtio_net_disarm(void) {
    completion_ready = false;
    if (!irq || blocked) return;
    set_interrupt(&rx, rx_seen, false);
    set_interrupt(&tx, tx_seen, false);
}

static bool queue_init(Ring *r, u16 which) {
    out16(ports + QUEUE_SELECT, which);
    if (in16(ports + QUEUE_SIZE) != QUEUE || in32(ports + QUEUE_PFN)) return false;
    set_interrupt(r, 0, false);
    out32(ports + QUEUE_PFN, (u32)((usize)r >> 12));
    return true;
}

bool virtio_net_open(u8 *mac) {
    if (blocked) return false;
    if (!ports) {
        u32 dev = 0;
        while (dev < 32 && pci_read(dev, 0) != 0x10001af4u) dev++;
        if (dev == 32) return false;
        u32 bar = pci_read(dev, 16);
        if (!(bar & 1) || (bar & ~3u) > 0xffe0 || !(bar & ~3u)) return false;
        ports = (u16)(bar & ~3u);
        u32 interrupt = pci_read(dev, 0x3c);
        u32 pin = interrupt >> 8 & 255, line = interrupt & 255;
        /* Q35 routes root-bus slots below 25 to I/O APIC PIRQs E-H (GSIs 20-23). */
        if (dev < 25 && pin >= 1 && pin <= 4 && pci_read(31, 0) == 0x29188086u)
            irq = 20 + (dev + pin - 1) % 4;
        else if (line >= 9 && line <= 12) irq = line;
        if (!net_irq_prepare(irq)) irq = 0;
        (void)pci_read(dev, 4);
        out16(PCI_DATA, (u16)((in16(PCI_DATA) & ~0x400u) | (irq ? 5 : 0x405)));

        out8(ports + STATUS, 0);
        out8(ports + STATUS, ACK);
        out8(ports + STATUS, ACK | DRIVER);
        u32 features = in32(ports + FEATURES) & (FEATURE_MAC | FEATURE_STATUS | FEATURE_EVENT_IDX);
        event_idx = (features & FEATURE_EVENT_IDX) != 0;
        out32(ports + DRIVER_FEATURES, features);
        if (!(features & FEATURE_MAC) || !queue_init(&rx, 0) || !queue_init(&tx, 1)) {
            out8(ports + STATUS, FAILED);
            ports = 0;
            irq = 0;
            event_idx = false;
            return false;
        }
        for (u16 i = 0; i < RX_BUFFERS; i++) {
            rx.desc[i] = (Desc){(u64)buffers[i], PACKET, DEVICE_WRITES, 0};
            rx.avail[i] = i;
        }
        rx_added = RX_BUFFERS;
        __atomic_store_n(&rx.avail_index, rx_added, __ATOMIC_RELEASE);
        queue_publishes++;
        queue_frames += RX_BUFFERS;
        for (u16 i = 0; i < 6; i++) address[i] = in8((u16)(ports + CONFIG + i));
        out8(ports + STATUS, ACK | DRIVER | READY);
        link_status = (features & FEATURE_STATUS) != 0;
        link_up = !link_status || (in16(ports + CONFIG + 6) & 1);
        claimed_slot = (int)dev;
        out16(ports + QUEUE_KICK, 0);
        rx_kicks++;
    }
    for (usize i = 0; i < 6; i++) mac[i] = address[i];
    return true;
}

i64 virtio_net_rx_peek(u8 **frame) {
    if (!ports) return BOOT_INVALID;
    for (usize count = 0; count < RX_BUFFERS; count++) {
        u16 used = __atomic_load_n(&rx.used_index, __ATOMIC_ACQUIRE);
        if (rx_seen == used) break;
        if ((u16)(used - rx_seen) > RX_BUFFERS) return BOOT_INVALID;
        Used item = rx.used[rx_seen % QUEUE];
        if (item.id >= RX_BUFFERS) return BOOT_INVALID;
        usize len = item.len >= HEADER && item.len <= PACKET ? item.len - HEADER : 0;
        if (len >= 14) {
            *frame = buffers[item.id] + HEADER;
            return (i64)len;
        }
        virtio_net_rx_release();
    }
    return 0;
}

void virtio_net_rx_release(void) {
    rx.avail[rx_added++ % QUEUE] = (u16)rx.used[rx_seen++ % QUEUE].id;
}

static bool reap_tx(void) {
    u16 used = __atomic_load_n(&tx.used_index, __ATOMIC_ACQUIRE);
    if ((u16)(used - tx_seen) > TX_BUFFERS) return false;
    while (tx_seen != used) {
        u32 head = tx.used[tx_seen++ % QUEUE].id, id = head / TX_CHAIN;
        if (id >= TX_BUFFERS || head % TX_CHAIN || !pending[id].busy) return false;
        if (pending[id].count) loans--;
        pending[id].busy = false;
        tx_depth--;
        if (completion_wait) {
            completion_wait = false;
            completion_ready = true;
        }
    }
    return true;
}

i64 virtio_net_queue_loan(const u8 *frame, usize size, const NetDmaSpan *parts, u32 count, const void *owner) {
    if (!ports || blocked || size < 14 || size > NET_FRAME_MAX || count >= TX_CHAIN)
        return BOOT_INVALID;
    u32 id = 0;
    while (id < TX_BUFFERS && pending[id].busy) id++;
    tx_wait = id == TX_BUFFERS;
    if (tx_wait) { tx_full++; return BOOT_NO_SPACE; }
    for (usize i = 0; i < size; i++) send_buffers[id][HEADER + i] = frame[i];
    u32 head = id * TX_CHAIN;
    tx.desc[head] = (Desc){(u64)send_buffers[id], (u32)(size + HEADER),
                          count ? DESC_NEXT : 0, (u16)(head + 1)};
    for (u32 i = 0; i < count; i++) {
        tx.desc[head + 1 + i] = (Desc){parts[i].addr, parts[i].len,
                                      i + 1 < count ? DESC_NEXT : 0, (u16)(head + 2 + i)};
        pending[id].span[i] = parts[i];
        loan_bytes += parts[i].len;
    }
    if (count) loans++;
#ifdef NET_TX_FAULT_TEST
    if (count && !fault_seen) fault_seen = fault_stall = true;
#endif
    pending[id].count = count;
    pending[id].owner = owner;
    pending[id].deadline = observed_now + TX_TIMEOUT_NS;
    pending[id].busy = true;
    tx_peak = max_size(tx_peak, ++tx_depth);
    tx.avail[tx_added++ % QUEUE] = (u16)head;
    return (i64)size;
}

i64 virtio_net_queue(const u8 *frame, usize size) {
    return virtio_net_queue_loan(frame, size, 0, 0, 0);
}

static void reset_tx(void) {
    tx_resets++;
    out8(ports + STATUS, 0);
    /* Only the supported QEMU legacy transport is expected to reset synchronously. */
    if (in8(ports + STATUS)) {
        blocked = true;
        return;
    }
    ports = 0;
#ifdef NET_TX_FAULT_TEST
    fault_stall = false;
#endif
    irq = 0;
    rx_seen = tx_seen = rx_added = tx_added = 0;
    loans = tx_depth = 0;
    tx_wait = event_idx = false;
    completion_wait = completion_ready = false;
    zero(&rx, sizeof rx);
    zero(&tx, sizeof tx);
    zero(pending, sizeof pending);
}

u64 virtio_net_deadline(void) {
    u64 deadline = 0;
    if (tx_depth && !blocked) for (usize i = 0; i < TX_BUFFERS; i++)
        if (pending[i].busy && (!deadline || pending[i].deadline < deadline))
            deadline = pending[i].deadline;
    return deadline;
}

bool virtio_net_service(u64 now) {
    if (!ports || blocked) return false;
    observed_now = now;
    if (reap_tx()) {
        u64 deadline = virtio_net_deadline();
        if (!deadline || now < deadline) return true;
    }
    reset_tx();
    return false;
}

void virtio_net_end(const void *owner) {
    if (!ports || blocked) return;
    if (!reap_tx()) { reset_tx(); return; }
    if (loans) for (usize i = 0; i < TX_BUFFERS; i++)
        if (pending[i].busy && pending[i].owner == owner) { reset_tx(); return; }
}

void virtio_net_wait_tx(void) { completion_wait = true; }

bool virtio_net_loan_busy(u64 addr, usize size) {
    if (!loans) return false;
    for (usize i = 0; i < TX_BUFFERS; i++) {
        const TxSlot *s = &pending[i];
        if (!s->busy) continue;
        for (usize j = 0; j < s->count; j++) {
            NetDmaSpan span = s->span[j];
            if (addr < span.addr + span.len && span.addr < addr + size) return true;
        }
    }
    return false;
}

bool virtio_net_page_busy(usize page) { return virtio_net_loan_busy(page, 4096); }

u64 virtio_net_stat(usize which) {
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
    /* The device can change notification suppression as it observes the new buffers. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!event_idx) return !(r->used_flags & NO_NOTIFY);
    u16 event = r->avail_event;
    return (u16)(next - event - 1) < (u16)(next - first);
}

void virtio_net_kick(void) {
    if (publish(&rx, rx_added)) { out16(ports + QUEUE_KICK, 0); rx_kicks++; }
#ifdef NET_TX_FAULT_TEST
    if (fault_stall) return;
#endif
    if (publish(&tx, tx_added)) { out16(ports + QUEUE_KICK, 1); tx_kicks++; }
}

i64 virtio_net_write(const u8 *frame, usize size) {
    i64 n = virtio_net_queue(frame, size);
    virtio_net_kick();
    return n;
}

u32 virtio_net_irq(void) { return irq; }

static void check_link(void) {
    bool up = (in16(ports + CONFIG + 6) & 1) != 0;
    if (up != link_up) { link_up = up; generation++; }
}

bool virtio_net_link(void) {
    if (ports && link_status) check_link();
    return link_up;
}

int virtio_net_slot(void) { return blocked ? -1 : claimed_slot; }

u32 virtio_net_state(void) {
    if (virtio_net_slot() < 0) return BOOT_NET_INACTIVE;
    if (!link_status) return BOOT_NET_UNKNOWN;
    return virtio_net_link() ? BOOT_NET_UP : BOOT_NET_DOWN;
}

u32 virtio_net_generation(void) { return generation; }

bool virtio_net_ready(void) {
    return !ports || blocked || virtio_net_rx_ready() || virtio_net_tx_ready();
}

bool virtio_net_rx_ready(void) {
    return ports && !blocked && rx_seen != __atomic_load_n(&rx.used_index, __ATOMIC_ACQUIRE);
}

bool virtio_net_tx_ready(void) {
    return ports && !blocked && ((tx_wait && tx_depth < TX_BUFFERS) || completion_ready ||
           ((tx_wait || completion_wait) && tx_seen != __atomic_load_n(&tx.used_index, __ATOMIC_ACQUIRE)));
}

void virtio_net_ack(void) {
    if (ports && (in8((u16)(ports + 19)) & 2) && link_status) check_link();
}
