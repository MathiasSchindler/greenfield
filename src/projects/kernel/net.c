#include "net.h"
#include "kernel.h"
#include "process.h"
#include "vm.h"
#include "elf.h"
#include "crypto/siphash.h"
#include "drivers/virtio_net.h"
#include "drivers/rtl8168.h"
#ifdef EMU_RTL8153_NET
#include "drivers/rtl815x.h"
#include "drivers/xhci.h"
#include "emu_xhci.h"
#endif
#include "cpu.h"
#include "thread.h"
#include "kernel_boot.h"

enum { NET_ENDPOINTS = 12 + BOOT_MAX_CPUS, NET_SHARED_LISTENERS = 4,
       ENDPOINT_PAGES = 4, ENDPOINT_DEPTH = NET_RX_BUDGET,
       NET_TRAFFIC_PREFIX = 14 + 8 + 60 + 4 };
typedef struct NetFrameHeader {
    u32 len, tail_len;
    const u8 *tail;
} NetFrameHeader;
_Static_assert(sizeof(NetFrameHeader) == __builtin_offsetof(BootNetFrame, bytes), "network ABI header");
typedef struct NetFrameTiming {
    u64 delivered_ns, device_ns;
} NetFrameTiming;
_Static_assert(sizeof(NetFrameTiming) == sizeof(BootNetFrame) - __builtin_offsetof(BootNetFrame, delivered_ns),
               "network ABI timing");

typedef struct QueuedFrame {
    u16 len;
#ifdef UEFI_RTL8168_RX_LOAN
    u8 loan;
#endif
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    u64 delivered_ns, observed_ns;
#endif
    u8 bytes[NET_FRAME_MAX];
} QueuedFrame;
_Static_assert(2 * sizeof(QueuedFrame) <= PAGE, "two receive frames per page");
static struct {
    Space *owner;
    QueuedFrame *pages[ENDPOINT_PAGES];
    u32 key, head, count;
    u32 cpu;
    bool listener;
} endpoints[NET_ENDPOINTS];
static usize endpoint_limit;
typedef struct SharedListener {
    Space *owner;
    u32 port, mask, joined;
    u8 endpoint[BOOT_MAX_CPUS];
    const struct KernelThread *worker[BOOT_MAX_CPUS];
} SharedListener;
static SharedListener shared_listeners[NET_SHARED_LISTENERS];
static usize shared_count;
static u8 flow_key[16];
static u64 endpoint_drops;
static BootNetTraffic traffic;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
static u64 rx_irq_at;
#endif

static u64 net_irqs, net_timer_arms, net_irq_waits;
static BootNetConfig network_config = {
    .address = 0x0a00020fu, .mask = 0xffffff00u, .gateway = 0x0a000202u,
    .dns = 0x0a000203u, .expires = (u64)-1
};
static u32 config_generation;

#ifdef EMU_RTL8153_NET
static const NetDeviceOps *nic = &rtl8153_net_device;
#else
static const NetDeviceOps *nic = &virtio_net_device;
#endif

#ifdef UEFI_RTL8168_NET
static bool rtl_selected(void) { return nic == &rtl8168_device; }
#endif

void net_select_device(const NetDeviceOps *device) {
    nic = device;
    network_config = (BootNetConfig){0};
}

bool net_link(void) { return nic->link(); }
bool net_rx_ready(void) { return nic->rx_ready(); }
bool net_tx_ready(void) { return nic->tx_ready(); }
u64 net_deadline(void) { return nic->deadline(); }
bool net_ready(void) { return nic->ready(); }

u32 net_irq(void) {
#ifdef EMU_RTL8153_NET
    return rtl8153_net_generation() ? EMU_XHCI_IRQ : 0;
#endif
#ifdef UEFI_RTL8168_NET
    if (rtl_selected()) return 0;
#endif
    return virtio_net_irq();
}

bool net_msi(void) {
#ifdef UEFI_RTL8168_NET
    if (rtl_selected()) {
#ifdef UEFI_RTL8168_MSI
        return rtl8168_msi();
#else
        return false;
#endif
    }
#endif
    return virtio_net_msi();
}

bool net_thread_io(u64 op) {
    return nic->pin && (op == BOOT_NET_OPEN || net_msi());
}

bool net_local_wait(const Space *space, u32 cpu) {
    return cpu && nic->pinned && nic->pinned(space, cpu);
}

static u64 local_wakes, rx_handoffs, ap_repolls;

void net_note_local_wake(void) { local_wakes++; }
void net_note_ap_repoll(void) { ap_repolls++; }

#ifdef UEFI_RTL8168_MSI
bool net_msi_pending(void) { return rtl_selected() && rtl8168_irq_pending(); }

void net_msi_interrupt_ack(void) {
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    u64 now = clock_ns();
    if (rtl8168_ack() && !rx_irq_at) rx_irq_at = now;
#else
    rtl8168_ack();
#endif
    __atomic_add_fetch(&net_irqs, 1, __ATOMIC_RELAXED);
}
#endif

void net_arm(void) {
#ifdef UEFI_RTL8168_MSI
    if (rtl_selected()) { rtl8168_arm(); return; }
#endif
    virtio_net_arm();
}

void net_disarm(void) {
#ifdef UEFI_RTL8168_MSI
    if (rtl_selected()) { rtl8168_disarm(); return; }
#endif
    virtio_net_disarm();
}

BootNetInfo net_info(u32 state, u32 driver) {
    BootNetInfo info = {.state = state, .driver = driver};
    if (state >= BOOT_NET_UNKNOWN) {
        info.config = network_config;
        if (info.config.kind == BOOT_NET_DHCP &&
            (config_generation != nic->generation() || clock_ns() >= info.config.expires))
            info.config.address = 0;
    }
    return info;
}

bool net_service(u64 now) { return nic->service(now); }

bool net_link_current(const Space *space) {
    return space->link_generation == nic->generation();
}

static QueuedFrame *net_queue_slot(usize i, u32 position) {
    position %= ENDPOINT_DEPTH;
    return &endpoints[i].pages[position / 2][position % 2];
}

static void release_endpoint(usize i) {
#ifdef UEFI_RTL8168_RX_LOAN
    for (u32 n = 0; n < endpoints[i].count; n++) {
        u8 loan = net_queue_slot(i, endpoints[i].head + n)->loan;
        if (loan) rtl8168_rx_return(loan);
    }
#endif
    for (usize page = 0; page < ENDPOINT_PAGES; page++) {
        if (endpoints[i].pages[page]) page_free((u64 *)endpoints[i].pages[page]);
        endpoints[i].pages[page] = 0;
    }
    endpoints[i].owner = 0;
    endpoints[i].head = endpoints[i].count = 0;
    while (endpoint_limit && !endpoints[endpoint_limit - 1].owner) endpoint_limit--;
}

static void release_endpoints(Space *space) {
    for (usize i = 0; i < endpoint_limit; i++)
        if (endpoints[i].owner == space) release_endpoint(i);
    for (usize i = 0; i < NET_SHARED_LISTENERS; i++) {
        if (shared_listeners[i].owner != space) continue;
        shared_listeners[i].owner = 0;
        shared_count--;
    }
}

static u32 endpoint_cpu(void) {
    const Cpu *cpu = current_cpu();
    return thread_pinned(cpu) ? cpu->id : BOOT_THREAD_ANY;
}

static SharedListener *shared_listener(u32 port) {
    if (shared_count) for (usize i = 0; i < NET_SHARED_LISTENERS; i++)
        if (shared_listeners[i].owner && shared_listeners[i].port == port) return &shared_listeners[i];
    return 0;
}

static i64 allocate_endpoint(Space *space, u32 key, u32 cpu, bool listener);

static i64 net_bind(Space *space, u32 key, usize operation) {
    u32 protocol = key >> 16, id = key & 65535;
    if (((protocol == BOOT_NET_ARP || protocol == 58) && id) ||
        ((protocol == BOOT_NET_TCP || protocol == BOOT_NET_UDP) && !id) ||
        (protocol != BOOT_NET_ARP && protocol != BOOT_NET_ICMP &&
         protocol != BOOT_NET_TCP && protocol != BOOT_NET_UDP && protocol != 58) ||
        (operation == 2 && protocol != BOOT_NET_TCP) || operation > 2)
        return BOOT_INVALID;
    if (protocol == BOOT_NET_TCP && shared_listener(id)) return BOOT_NO_SPACE;
    u32 cpu = endpoint_cpu();
    for (usize i = 0; i < endpoint_limit; i++) {
        if (!endpoints[i].owner || endpoints[i].key != key) continue;
        if (endpoints[i].owner != space || endpoints[i].cpu != cpu) return BOOT_NO_SPACE;
        if (!operation) release_endpoint(i);
        return 0;
    }
    if (!operation) return BOOT_NOT_FOUND;
    i64 slot = allocate_endpoint(space, key, cpu, operation == 2);
    return slot < 0 ? slot : 0;
}

static i64 allocate_endpoint(Space *space, u32 key, u32 cpu, bool listener) {
    usize slot = 0;
    while (slot < endpoint_limit && endpoints[slot].owner) slot++;
    if (slot == NET_ENDPOINTS) return BOOT_NO_SPACE;
    for (usize i = 0; i < ENDPOINT_PAGES; i++) {
        endpoints[slot].pages[i] = (QueuedFrame *)page_try_alloc();
        if (!endpoints[slot].pages[i]) { release_endpoint(slot); return BOOT_NO_MEMORY; }
    }
    endpoints[slot].owner = space;
    endpoints[slot].cpu = cpu;
    endpoints[slot].listener = listener;
    endpoints[slot].key = key;
    if (slot == endpoint_limit) endpoint_limit++;
    return (i64)slot;
}

static i64 net_bind_shared(Space *space, usize port, usize mask) {
    const Cpu *cpu = current_cpu();
    if (!port || port > 65535 || !thread_pinned(cpu) ||
        mask >= (1u << irq_cpu_count()) || !(mask & (1u << cpu->id))) return BOOT_INVALID;
    u32 key = BOOT_NET_ENDPOINT(BOOT_NET_TCP, port), bit = 1u << cpu->id;
    SharedListener *group = shared_listener((u32)port);
    bool fresh = !group;
    if (group) {
        if (group->owner != space || group->mask != mask) return BOOT_NO_SPACE;
        if (group->joined & bit) return group->worker[cpu->id] == cpu->thread ? 0 : BOOT_NO_SPACE;
    } else {
        for (usize i = 0; i < endpoint_limit; i++)
            if (endpoints[i].owner && endpoints[i].key == key) return BOOT_NO_SPACE;
        for (usize i = 0; i < NET_SHARED_LISTENERS; i++)
            if (!shared_listeners[i].owner) { group = &shared_listeners[i]; break; }
        if (!group) return BOOT_NO_SPACE;
    }
    i64 slot = allocate_endpoint(space, key, cpu->id, false);
    if (slot < 0) return slot;
    if (fresh) {
        if (!shared_count) random_key(flow_key);
        group->owner = space;
        group->port = (u32)port;
        group->mask = (u32)mask;
        group->joined = 0;
        shared_count++;
    }
    group->endpoint[cpu->id] = (u8)slot;
    group->worker[cpu->id] = cpu->thread;
    group->joined |= bit;
    if (group->joined == group->mask)
        endpoints[group->endpoint[__builtin_ctz(group->mask)]].listener = true;
    return 0;
}

#define NET_ECHO_REQUEST ((u32)-1)

static u32 net_be16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }

static bool net_ip_shape(const u8 *ip, usize len, usize *header) {
    if (len < 20 || ip[0] >> 4 != 4 || (net_be16(ip + 6) & 0x3fffu)) return false;
    *header = (usize)(ip[0] & 15u) * 4;
    return *header >= 20 && *header <= len;
}

typedef struct TcpFlow {
    const u8 *ip, *ports;
    bool ipv6, quoted;
} TcpFlow;

static u32 tcp_packet_key(TcpFlow *flow, const u8 *ip, const u8 *ports, bool ipv6, bool quoted) {
    if (flow) *flow = (TcpFlow){ip, ports, ipv6, quoted};
    return BOOT_NET_ENDPOINT(BOOT_NET_TCP, net_be16(ports + (quoted ? 0 : 2)));
}

static usize flow_endpoint(const SharedListener *group, const TcpFlow *f) {
    if (group->joined != group->mask || !f->ip) return NET_ENDPOINTS;
    u32 cpus = group->mask;
    if (cpus & (cpus - 1)) {
        usize len = f->ipv6 ? 16 : 4;
        const u8 *addresses = f->ip + (f->ipv6 ? 8 : 12);
        u8 tuple[36];
        /* A quoted outbound segment has its endpoints reversed relative to incoming TCP. */
        for (usize i = 0; i < len; i++) {
            tuple[i] = addresses[i + (f->quoted ? len : 0)];
            tuple[len + i] = addresses[i + (f->quoted ? 0 : len)];
        }
        for (usize i = 0; i < 4; i++) tuple[2 * len + i] = f->ports[i ^ (f->quoted ? 2 : 0)];
        u64 rank = siphash24(flow_key, tuple, 2 * len + 4) % (u32)__builtin_popcount(cpus);
        while (rank) { cpus &= cpus - 1; rank--; }
    }
    return group->endpoint[__builtin_ctz(cpus)];
}

static u32 net_packet_key(const u8 *p, usize len, TcpFlow *flow) {
    u32 type = net_be16(p + 12);
    if (type == BOOT_NET_ARP)
        return len >= 42 ? BOOT_NET_ENDPOINT(BOOT_NET_ARP, 0) : 0;
    if (type == 0x86dd && len >= 54 && (p[14] >> 4) == 6) {
        usize payload = net_be16(p + 18);
        if (payload > len - 54) return 0;
        if (p[20] == BOOT_NET_TCP && payload >= 20)
            return tcp_packet_key(flow, p + 14, p + 54, true, false);
        if (p[20] == 58 && payload >= 4) {
            if (p[54] == 2 && payload >= 56 && p[68] == BOOT_NET_TCP)
                return tcp_packet_key(flow, p + 62, p + 102, true, true);
            if (p[54] >= 134 && p[54] <= 136) return BOOT_NET_ENDPOINT(58, 0);
        }
        return 0;
    }
    if (type != 0x0800) return 0;
    const u8 *ip = p + 14;
    usize header, total;
    if (!net_ip_shape(ip, len - 14, &header)) return 0;
    total = net_be16(ip + 2);
    if (total > len - 14 || total < header + 8) return 0;
    const u8 *l4 = ip + header;
    u32 protocol = ip[9];
    if (protocol == BOOT_NET_TCP) return tcp_packet_key(flow, ip, l4, false, false);
    if (protocol == BOOT_NET_UDP)
        return BOOT_NET_ENDPOINT(protocol, net_be16(l4 + 2));
    if (protocol != BOOT_NET_ICMP) return 0;
    if (l4[0] == 8) return NET_ECHO_REQUEST;
    if (!l4[0]) return BOOT_NET_ENDPOINT(BOOT_NET_ICMP, net_be16(l4 + 4));
    if (l4[0] != 3 && l4[0] != 11) return 0;
    ip = l4 + 8;
    usize quoted = total - header - 8;
    if (!net_ip_shape(ip, quoted, &header) || quoted - header < 8) return 0;
    l4 = ip + header;
    protocol = ip[9];
    if (protocol == BOOT_NET_TCP) return tcp_packet_key(flow, ip, l4, false, true);
    if (protocol == BOOT_NET_UDP)
        return BOOT_NET_ENDPOINT(protocol, net_be16(l4));
    if (protocol == BOOT_NET_ICMP && l4[0] == 8)
        return BOOT_NET_ENDPOINT(protocol, net_be16(l4 + 4));
    return 0;
}

static void net_copy(u8 *out, const u8 *in, usize len) {
    __asm__ volatile("rep movsb" : "+D"(out), "+S"(in), "+c"(len) :: "memory");
}

static usize traffic_protocol(const u8 *p, usize len) {
    enum { ETH_IPV4 = 0x0800, ETH_IPV6 = 0x86dd, VLAN = 0x8100, PROVIDER_VLAN = 0x88a8 };
    usize start = 14;
    u32 type = net_be16(p + 12);
    for (u32 tags = 0; tags < 2 && (type == VLAN || type == PROVIDER_VLAN); tags++) {
        if (len - start < 4) return BOOT_TRAFFIC_ETH_OTHER;
        type = net_be16(p + start + 2);
        start += 4;
    }
    if (type == BOOT_NET_ARP) return BOOT_TRAFFIC_ARP;
    if (type == ETH_IPV6) return BOOT_TRAFFIC_IPV6;
    if (type != ETH_IPV4) return BOOT_TRAFFIC_ETH_OTHER;
    const u8 *ip = p + start;
    usize header;
    if (!net_ip_shape(ip, len - start, &header)) return BOOT_TRAFFIC_IPV4_OTHER;
    usize size = net_be16(ip + 2);
    if (size > len - start || size < header) return BOOT_TRAFFIC_IPV4_OTHER;
    usize payload = size - header;
    if (ip[9] == BOOT_NET_ICMP && payload >= 8) return BOOT_TRAFFIC_ICMP4;
    bool udp = ip[9] == BOOT_NET_UDP;
    if ((udp && payload < 8) || (!udp && (ip[9] != BOOT_NET_TCP || payload < 20)))
        return BOOT_TRAFFIC_IPV4_OTHER;
    u32 from = net_be16(ip + header), to = net_be16(ip + header + 2);
    if (udp && ((from == 67 && to == 68) || (from == 68 && to == 67))) return BOOT_TRAFFIC_DHCP;
    if (from == 53 || to == 53) return BOOT_TRAFFIC_DNS;
    return udp ? BOOT_TRAFFIC_UDP4 : BOOT_TRAFFIC_TCP4;
}

static void traffic_add(BootTrafficCount *counts, usize bucket, usize len) {
    counts[bucket].frames++;
    counts[bucket].bytes += len;
}

static void traffic_record(BootTrafficCount *counts, const u8 *head, usize len,
                           const u8 *tail, usize tail_len) {
    u8 prefix[NET_TRAFFIC_PREFIX];
    if (tail_len && len < sizeof prefix) {
        // Inspect only the headers; leave the validated TX loan in place.
        net_copy(prefix, head, len);
        net_copy(prefix + len, tail, min_size(tail_len, sizeof prefix - len));
        head = prefix;
    }
    usize total = len + tail_len;
    bool broadcast = true;
    for (usize i = 0; i < 6; i++) broadcast &= head[i] == 0xff;
    usize dest = broadcast ? BOOT_TRAFFIC_BROADCAST :
                  (head[0] & 1u) ? BOOT_TRAFFIC_MULTICAST : BOOT_TRAFFIC_UNICAST;
    traffic_add(counts, BOOT_TRAFFIC_TOTAL, total);
    traffic_add(counts, traffic_protocol(head, total), total);
    traffic_add(counts, dest, total);
}

bool net_owner_ready(const Space *space, u32 cpu) {
    for (usize i = 0; i < endpoint_limit; i++)
        if (endpoints[i].owner == space && endpoints[i].cpu == cpu && endpoints[i].count) return true;
    return false;
}

static i64 net_read(Space *space, usize out, usize capacity, usize *budget, bool stop_on_delivery,
                    NetFrameTiming *timing, u32 rx_cpu) {
    u32 receiver = space ? endpoint_cpu() : BOOT_THREAD_ANY;
#ifndef GREENFIELD_DOCS_BENCH_TRACE
    (void)timing;
#endif
    if (out) for (usize i = 0; i < endpoint_limit; i++) {
        if (endpoints[i].owner != space || endpoints[i].cpu != receiver || !endpoints[i].count) continue;
        QueuedFrame *frame = net_queue_slot(i, endpoints[i].head++);
        endpoints[i].count--;
        const u8 *bytes = frame->bytes;
#ifdef UEFI_RTL8168_RX_LOAN
        if (frame->loan) bytes = rtl8168_rx_data(frame->loan);
#endif
        bool copied = frame->len <= capacity && copy_to_user(&space->vm, out, bytes, frame->len);
#ifdef UEFI_RTL8168_RX_LOAN
        if (frame->loan) rtl8168_rx_return(frame->loan);
#endif
        if (frame->len > capacity) continue;
        if (!copied) return BOOT_INVALID;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        if (timing) {
            timing->delivered_ns = frame->delivered_ns;
            timing->device_ns = frame->observed_ns;
        }
#endif
        return frame->len;
    }
    while (*budget) {
        u8 *p;
        i64 n = rx_cpu == BOOT_THREAD_ANY ? nic->rx_peek(&p) : nic->rx_peek_on(rx_cpu, &p);
        if (n <= 0) {
#ifdef GREENFIELD_DOCS_BENCH_TRACE
            rx_irq_at = 0;
#endif
            return n;
        }
        (*budget)--;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        u64 observed = clock_ns();
#endif
        traffic_record(traffic.rx, p, (usize)n, 0, 0);
        TcpFlow flow = {0};
        u32 key = net_packet_key(p, (usize)n, shared_count ? &flow : 0);
        const SharedListener *group = (key >> 16) == BOOT_NET_TCP ? shared_listener(key & 65535) : 0;
        usize selected = group ? flow_endpoint(group, &flow) : NET_ENDPOINTS;
        bool arp_request = key == BOOT_NET_ENDPOINT(BOOT_NET_ARP, 0) && net_be16(p + 20) == 1;
        bool echo_request = key == NET_ECHO_REQUEST || key == BOOT_NET_ENDPOINT(58, 0);
        usize control = NET_ENDPOINTS;
        if (arp_request || echo_request) for (usize i = 0; i < endpoint_limit; i++) {
            Space *owner = endpoints[i].owner;
            if (!owner || !net_link_current(owner)) continue;
            if (key == BOOT_NET_ENDPOINT(58, 0) && endpoints[i].key == key) { control = i; break; }
            if (control == NET_ENDPOINTS) control = i;
            if (endpoints[i].listener) { control = i; break; }
        }
        bool direct = false, delivered = false, released = false, copy_failed = false;
        for (usize i = group ? selected : 0, end = group ? min_size(selected + 1, endpoint_limit) : endpoint_limit;
             key && i < end; i++) {
            Space *owner = endpoints[i].owner;
            if (!owner || !net_link_current(owner)) continue;
            if (endpoints[i].key != key && i != control) continue;
            if (i == control && !endpoints[i].listener && arp_request) {
                /* An active ARP lookup or address probe handles these requests. */
                bool bound = false;
                for (usize j = 0; j < endpoint_limit; j++)
                    if (endpoints[j].owner && net_link_current(endpoints[j].owner) &&
                        endpoints[j].key == key) { bound = true; break; }
                if (bound && endpoints[i].key != key) continue;
            }
            if (owner == space && endpoints[i].cpu == receiver && out && !direct && !copy_failed &&
                (usize)n <= capacity) {
                if (!copy_to_user(&space->vm, out, p, (usize)n)) {
                    copy_failed = true;
                    continue;
                }
#ifdef GREENFIELD_DOCS_BENCH_TRACE
                if (timing) {
                    timing->delivered_ns = clock_ns();
                    timing->device_ns = observed;
                }
#endif
                direct = true;
            } else if (endpoints[i].count == ENDPOINT_DEPTH) endpoint_drops++;
            else {
                u32 target = endpoints[i].cpu == BOOT_THREAD_ANY ? 0 : endpoints[i].cpu;
                bool was_empty = !endpoints[i].count;
                QueuedFrame *frame = net_queue_slot(i, endpoints[i].head + endpoints[i].count++);
                frame->len = (u16)n;
#ifdef UEFI_RTL8168_RX_LOAN
                frame->loan = 0;
                // Only TCP port bindings have exactly one eligible recipient here.
                if (rtl_selected() && (key >> 16) == BOOT_NET_TCP) {
                    frame->loan = rtl8168_rx_take();
                    released = frame->loan != 0;
                    if (released) traffic.rx_endpoint_loans++;
                    else traffic.rx_endpoint_loan_fallbacks++;
                }
#endif
                if (!released) net_copy(frame->bytes, p, (usize)n);
#ifdef GREENFIELD_DOCS_BENCH_TRACE
                frame->delivered_ns = clock_ns();
                frame->observed_ns = observed;
#endif
                delivered = true;
                if (was_empty && target != current_cpu()->id) {
                    if (target && thread_network_rx_ready(owner, target)) rx_handoffs++;
                    thread_kick(target);
                }
            }
        }
        if (!released) nic->rx_release();
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        if (rx_irq_at && (direct || delivered) && (key >> 16) == BOOT_NET_TCP) {
            boot_net_latency_record(&traffic.irq_to_endpoint, clock_ns() - rx_irq_at);
            rx_irq_at = 0;
        } else if (rx_irq_at && !net_rx_ready()) rx_irq_at = 0;
#endif
        if (copy_failed) return BOOT_INVALID;
        if (direct) return n;
        if (stop_on_delivery && delivered) break;
    }
    return 0;
}

void net_distribute(usize budget, bool stop_on_delivery) {
    traffic.polls++;
    if (!net_rx_ready()) {
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        rx_irq_at = 0;
#endif
        traffic.empty_polls++;
        return;
    }
    (void)net_read(0, 0, 0, &budget, stop_on_delivery, 0, BOOT_THREAD_ANY);
    if (!budget && net_rx_ready()) traffic.budget_hits++;
    nic->kick();
}

bool net_poll_pinned_rx(u32 cpu) {
    if (!nic->rx_ready_on || !nic->rx_peek_on || !nic->arm_on)
        panic("network: pinned queue has no polling operations");
    traffic.polls++;
    usize budget = NET_RX_BUDGET;
    if (nic->rx_ready_on(cpu)) {
        (void)net_read(0, 0, 0, &budget, false, 0, cpu);
        nic->kick();
    } else traffic.empty_polls++;
    nic->arm_on(cpu);
    bool stale = nic->rx_ready_on(cpu);
    if (!budget && stale) traffic.budget_hits++;
    return stale;
}

void net_interrupt_ack(void) {
#ifdef EMU_RTL8153_NET
    xhci_rtl8153_ack();
#else
    virtio_net_ack();
#endif
    __atomic_add_fetch(&net_irqs, 1, __ATOMIC_RELAXED);
}

void net_space_destroy(Space *space) {
    release_endpoints(space);
#ifdef UEFI_RTL8168_TX_SG
    if (rtl_selected()) { rtl8168_end(space); return; }
#endif
    virtio_net_end(space);
}

bool net_range_busy(usize address, usize size) {
#ifdef UEFI_RTL8168_TX_SG
    if (rtl_selected()) return rtl8168_loan_busy(address, size);
#endif
    return virtio_net_loan_busy(address, size);
}

#if !defined(EMU_RTL8153_NET) && !defined(UEFI_AMDVI)
static u32 net_tail_spans(const VmSpace *vm, const NetFrameHeader *p, NetDmaSpan span[2]) {
    u32 spans = 0, left = p->tail_len;
    usize addr = (usize)p->tail;
    /* Keep range validation, translation and loan publication under the same lock as unmap. */
    if (!current_cpu()->kernel_locked) panic("DMA loan translation without kernel lock");
    while (left) {
        usize offset = addr % PAGE;
        u32 size = (u32)min_size(left, PAGE - offset);
        span[spans++] = (NetDmaSpan){user_physical(vm, addr) + offset, size};
        addr += size;
        left -= size;
    }
    return spans;
}
#endif

#ifndef EMU_RTL8153_NET
static i64 net_queue_packet(Space *space, const NetFrameHeader *p, u8 *bytes) {
    usize head = p->len - p->tail_len;
#ifndef UEFI_AMDVI
    NetDmaSpan span[2];
#endif
#ifdef UEFI_RTL8168_NET
    if (rtl_selected()) {
#ifdef UEFI_RTL8168_TX_SG
        if (user_image_readonly(&space->vm, (usize)p->tail, p->tail_len)) {
            u32 spans = net_tail_spans(&space->vm, p, span);
            i64 status = rtl8168_queue_loan(bytes, head, 0, p->tail_len, span, spans, space);
            if (status != BOOT_UNSUPPORTED) return status;
        }
#endif
        if (!copy_from_user(&space->vm, bytes + head, (usize)p->tail, p->tail_len)) return BOOT_INVALID;
        return rtl8168_queue(bytes, head, bytes + head, p->tail_len);
    }
#endif
    if (!p->tail_len) return virtio_net_queue(bytes, head);
#ifdef UEFI_AMDVI
    /* The restricted domain maps driver buffers, never mutable user pages. */
    if (!copy_from_user(&space->vm, bytes + head, (usize)p->tail, p->tail_len)) return BOOT_INVALID;
    return virtio_net_queue(bytes, p->len);
#else
    u32 spans = net_tail_spans(&space->vm, p, span);
    return virtio_net_queue_loan(bytes, head, span, spans, space);
#endif
}
#endif

void net_note_wait(bool timer) {
    if (timer) net_timer_arms++;
    else net_irq_waits++;
}

void net_note_timer_wake(bool polling) {
    traffic.timer_wakes++;
    if (polling) traffic.polling_wakes++;
}

void net_note_service(u64 start) { traffic.service_ns += clock_ns() - start; }

i64 net_call(Space *current, u64 op, usize arg, usize len) {
    i64 status = 0;
    switch (op) {
    case BOOT_NET_OPEN: {
        u8 mac[6];
        if (!current->may_net || len != 6 || !user_range(&current->vm, arg, len, true)) break;
#ifdef UEFI_RTL8168_NET
        if (rtl_selected() && current->may_configure_net) rtl8168_retry_stopped_tx();
#endif
        if (nic->open(mac)) {
            if (!copy_to_user(&current->vm, arg, mac, sizeof mac)) break;
            bool up = net_link();
            u32 generation = nic->generation();
            if (config_generation != generation) {
                if (network_config.kind == BOOT_NET_DHCP) network_config.address = 0;
                config_generation = generation;
            }
            if (!up) return BOOT_NET_LINK_CHANGED;
            current->link_generation = generation;
            current->net_opened = true;
            status = 0;
        } else status = BOOT_NOT_FOUND;
        return status;
    }
    case BOOT_NET_CONFIG:
    case BOOT_NET_SET_CONFIG: {
        bool set = op == BOOT_NET_SET_CONFIG;
        if (!current->may_net || (set && !current->may_configure_net) ||
            len != sizeof(BootNetConfig) || arg % _Alignof(BootNetConfig) ||
            !user_range(&current->vm, arg, len, !set)) break;
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        if (set) {
            BootNetConfig config;
            if (!copy_from_user(&current->vm, &config, arg, len)) break;
            network_config = config;
        } else if (!copy_to_user(&current->vm, arg, &network_config, len)) break;
        return 0;
    }
    case BOOT_NET_BIND:
        if (!current->net_opened || arg > (u32)-1) break;
        if (len && !net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        return net_bind(current, (u32)arg, len);
    case BOOT_NET_BIND_SHARED:
        if (!current->net_opened) break;
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        return net_bind_shared(current, arg, len);
    case BOOT_NET_QUEUE:
        if (len || !current->net_opened || !thread_pinned(current_cpu())) break;
        return nic->pin ? nic->pin(current, current_cpu()->id, arg) : BOOT_UNSUPPORTED;
    case BOOT_NET_READ:
    case BOOT_NET_WRITE: {
        bool read = op == BOOT_NET_READ;
        u8 bytes[NET_FRAME_MAX];
        if (!current->may_net || len < 14 || len > NET_FRAME_MAX ||
            !user_range(&current->vm, arg, len, read)) break;
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        if (!read && !copy_from_user(&current->vm, bytes, arg, len)) break;
        if (!net_service(clock_ns())) return BOOT_NOT_FOUND;
#ifdef EMU_RTL8153_NET
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
#endif
        if (read) {
            usize budget = 16;
            status = net_read(current, arg, len, &budget, false, 0, BOOT_THREAD_ANY);
            nic->kick();
        } else {
            status = nic->write(bytes, len);
            if (status > 0) traffic_record(traffic.tx, bytes, len, 0, 0);
        }
        return status;
    }
    case BOOT_NET_BATCH: {
        bool read = (len & 0x100u) != 0;
        usize count = len & ~0x100u;
        if (!current->may_net || !count || count > BOOT_NET_BATCH_MAX ||
            arg % _Alignof(BootNetFrame) || !user_range(&current->vm, arg, count * sizeof(BootNetFrame), read))
            break;
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        NetFrameHeader headers[BOOT_NET_BATCH_MAX];
#ifdef GREENFIELD_DOCS_BENCH_TRACE
        bool trace_tx[BOOT_NET_BATCH_MAX];
#endif
        if (!read) for (usize i = 0; i < count; i++) {
            NetFrameHeader *p = &headers[i];
            usize slot = arg + i * sizeof(BootNetFrame);
            if (!copy_from_user(&current->vm, p, slot, sizeof *p))
                return BOOT_INVALID;
            u32 size = p->len, tail = p->tail_len;
            if (size < 14 || size > NET_FRAME_MAX || tail > size - 14 ||
                (tail && !user_range(&current->vm, (usize)p->tail, tail, false)))
                return BOOT_INVALID;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
            u64 requested;
            if (!copy_from_user(&current->vm, &requested, slot + __builtin_offsetof(BootNetFrame, delivered_ns),
                                sizeof requested) ||
                (requested && !user_range(&current->vm, slot + __builtin_offsetof(BootNetFrame, device_ns),
                                           sizeof requested, true))) return BOOT_INVALID;
            trace_tx[i] = requested != 0;
#endif
        }
        if (!net_service(clock_ns())) return BOOT_NOT_FOUND;
#ifdef EMU_RTL8153_NET
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
#endif
        usize done = 0;
        usize budget = 16;
        i64 result = 0;
        u8 bytes[NET_FRAME_MAX];
        while (done < count) {
            usize slot = arg + done * sizeof(BootNetFrame);
            usize payload = slot + __builtin_offsetof(BootNetFrame, bytes);
            if (read) {
                NetFrameTiming timing = {0};
                result = net_read(current, payload, sizeof bytes, &budget, false, &timing, BOOT_THREAD_ANY);
                if (result <= 0) break;
                u32 received = (u32)result;
                if (!copy_to_user(&current->vm, slot, &received, sizeof received)) {
                    result = BOOT_INVALID;
                    break;
                }
#ifdef GREENFIELD_DOCS_BENCH_TRACE
                if (!copy_to_user(&current->vm, slot + __builtin_offsetof(BootNetFrame, delivered_ns),
                                  &timing, sizeof timing)) { result = BOOT_INVALID; break; }
#endif
            } else {
                const NetFrameHeader *p = &headers[done];
                usize head = p->len - p->tail_len;
                usize tail_copy = p->tail_len;
#ifndef EMU_RTL8153_NET
                tail_copy = head < NET_TRAFFIC_PREFIX ? min_size(tail_copy, NET_TRAFFIC_PREFIX - head) : 0;
#endif
                if (!copy_from_user(&current->vm, bytes, payload, head) ||
                    !copy_from_user(&current->vm, bytes + head, (usize)p->tail, tail_copy)) {
                    result = BOOT_INVALID;
                    break;
                }
#ifdef EMU_RTL8153_NET
                result = rtl8153_net_queue(bytes, head, bytes + head, p->tail_len);
#else
                result = net_queue_packet(current, p, bytes);
#endif
                if (result <= 0) break;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
                if (trace_tx[done]) {
                    u64 queued_at = clock_ns();
                    if (!copy_to_user(&current->vm, slot + __builtin_offsetof(BootNetFrame, device_ns),
                                      &queued_at, sizeof queued_at)) { result = BOOT_INVALID; break; }
                }
#endif
                traffic_record(traffic.tx, bytes, head, bytes + head, p->tail_len);
            }
            done++;
        }
#ifdef EMU_RTL8153_NET
        if (!read && !rtl8153_net_flush()) return BOOT_NOT_FOUND;
#endif
        nic->kick();
        return result < 0 && result != BOOT_NO_SPACE ? result : (i64)done;
    }
    case BOOT_NET_TX_PENDING: {
        if (!current->may_net || !len || len > VM_GRANULE || !user_range(&current->vm, arg, len, false)) break;
        /* Outstanding DMA loans remain owned by the NIC even if its reset fails. */
        (void)net_service(clock_ns());
#ifdef EMU_RTL8153_NET
        return 0;
#endif
#ifdef UEFI_RTL8168_NET
#ifndef UEFI_RTL8168_TX_SG
        if (rtl_selected()) return 0;
#endif
#endif
        while (len) {
            usize offset = arg % PAGE, n = min_size(len, PAGE - offset);
            usize phys = user_physical(&current->vm, arg) + offset;
#ifdef UEFI_RTL8168_TX_SG
            if (rtl_selected()) {
                if (rtl8168_loan_busy(phys, n)) {
                    rtl8168_wait_loan();
                    return 1;
                }
            } else
#endif
            if (virtio_net_loan_busy(phys, n)) {
                virtio_net_wait_tx();
                return 1;
            }
            arg += n;
            len -= n;
        }
        return 0;
    }
    case BOOT_NET_STATS:
        if (!current->may_net || arg >= BOOT_NET_STAT_COUNT || len) break;
#ifdef EMU_RTL8153_NET
        if (arg == BOOT_NET_GIGABIT) return rtl8153_net_gigabit();
#endif
        if (arg == BOOT_NET_TIMER_ARMS) return (i64)net_timer_arms;
        if (arg == BOOT_NET_IRQ_WAITS) return (i64)net_irq_waits;
        if (arg == BOOT_NET_LOCAL_WAKES) return (i64)local_wakes;
        if (arg == BOOT_NET_RX_HANDOFFS) return (i64)rx_handoffs;
        if (arg == BOOT_NET_AP_REPOLLS) return (i64)ap_repolls;
        if (arg == BOOT_NET_ENDPOINT_DROPS) return (i64)endpoint_drops;
        if (arg == BOOT_NET_IRQS) return (i64)(load_relaxed(&net_irqs) + virtio_net_stat(BOOT_NET_IRQS));
        return (i64)nic->stat(arg);
    case BOOT_NET_TRAFFIC:
        if (!current->may_net || len != sizeof traffic || arg % _Alignof(BootNetTraffic) ||
            !user_range(&current->vm, arg, len, true)) break;
        traffic.timer_waits = net_timer_arms;
        traffic.irq_waits = net_irq_waits;
        traffic.interrupts = load_relaxed(&net_irqs) + virtio_net_stat(BOOT_NET_IRQS);
        traffic.endpoint_drops = endpoint_drops;
        if (!copy_to_user(&current->vm, arg, &traffic, sizeof traffic)) break;
        return 0;
    default:
        break;
    }
    return BOOT_INVALID;
}
