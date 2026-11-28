#include "net.h"
#include "kernel.h"
#include "process.h"
#include "vm.h"
#include "elf.h"
#include "drivers/virtio_net.h"
#include "cpu.h"
#include "kernel_boot.h"

enum { NET_ENDPOINTS = 12, ENDPOINT_PAGES = 4, ENDPOINT_DEPTH = NET_RX_BUDGET };
typedef struct NetFrameHeader {
    u32 len, tail_len;
    const u8 *tail;
} NetFrameHeader;
_Static_assert(sizeof(NetFrameHeader) == __builtin_offsetof(BootNetFrame, bytes), "network ABI header");

typedef struct QueuedFrame {
    u16 len;
    u8 bytes[NET_FRAME_MAX];
} QueuedFrame;
_Static_assert(2 * sizeof(QueuedFrame) <= PAGE, "two receive frames per page");
static struct {
    Space *owner;
    QueuedFrame *pages[ENDPOINT_PAGES];
    u32 key, head, count;
    bool listener;
} endpoints[NET_ENDPOINTS];
static u64 endpoint_drops;

static u64 net_irqs, net_timer_arms, net_irq_waits;
static BootNetConfig network_config = {
    .address = 0x0a00020fu, .mask = 0xffffff00u, .gateway = 0x0a000202u,
    .dns = 0x0a000203u, .expires = (u64)-1
};
static u32 config_generation;

BootNetInfo net_info(u32 state) {
    BootNetInfo info = {.state = state};
    if (state >= BOOT_NET_UNKNOWN) {
        info.config = network_config;
        if (info.config.kind == BOOT_NET_DHCP &&
            (config_generation != virtio_net_generation() || clock_ns() >= info.config.expires))
            info.config.address = 0;
    }
    return info;
}

bool net_service(u64 now) {
    u64 resets = virtio_net_stat(BOOT_NET_TX_RESETS);
    if (virtio_net_service(now)) return true;
    if (virtio_net_stat(BOOT_NET_TX_RESETS) != resets)
        serial_text("kernel: virtio TX stalled or invalid; stopped networking for this command\n");
    return false;
}

bool net_link_current(const Space *space) {
    return space->link_generation == virtio_net_generation();
}

static void release_endpoint(usize i) {
    for (usize page = 0; page < ENDPOINT_PAGES; page++) {
        if (endpoints[i].pages[page]) page_free((u64 *)endpoints[i].pages[page]);
        endpoints[i].pages[page] = 0;
    }
    endpoints[i].owner = 0;
    endpoints[i].head = endpoints[i].count = 0;
}

static void release_endpoints(Space *space) {
    for (usize i = 0; i < NET_ENDPOINTS; i++)
        if (endpoints[i].owner == space) release_endpoint(i);
}

static i64 net_bind(Space *space, u32 key, usize operation) {
    u32 protocol = key >> 16, id = key & 65535;
    if ((protocol == BOOT_NET_ARP && id) ||
        ((protocol == BOOT_NET_TCP || protocol == BOOT_NET_UDP) && !id) ||
        (protocol != BOOT_NET_ARP && protocol != BOOT_NET_ICMP &&
         protocol != BOOT_NET_TCP && protocol != BOOT_NET_UDP) ||
        (operation == 2 && protocol != BOOT_NET_TCP) || operation > 2)
        return BOOT_INVALID;
    usize slot = NET_ENDPOINTS;
    for (usize i = 0; i < NET_ENDPOINTS; i++) {
        if (!endpoints[i].owner) {
            if (slot == NET_ENDPOINTS) slot = i;
        } else if (endpoints[i].key == key) {
            if (endpoints[i].owner != space) return BOOT_NO_SPACE;
            if (!operation) release_endpoint(i);
            return 0;
        }
    }
    if (!operation) return BOOT_NOT_FOUND;
    if (slot == NET_ENDPOINTS) return BOOT_NO_SPACE;
    for (usize i = 0; i < ENDPOINT_PAGES; i++) {
        endpoints[slot].pages[i] = (QueuedFrame *)page_try_alloc();
        if (!endpoints[slot].pages[i]) { release_endpoint(slot); return BOOT_NO_MEMORY; }
    }
    endpoints[slot].owner = space;
    endpoints[slot].listener = operation == 2;
    endpoints[slot].key = key;
    return 0;
}

#define NET_ECHO_REQUEST ((u32)-1)

static u32 net_be16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }

static bool net_ip_shape(const u8 *ip, usize len, usize *header) {
    if (len < 20 || ip[0] >> 4 != 4 || (net_be16(ip + 6) & 0x3fffu)) return false;
    *header = (usize)(ip[0] & 15u) * 4;
    return *header >= 20 && *header <= len;
}

static u32 net_packet_key(const u8 *p, usize len) {
    u32 type = net_be16(p + 12);
    if (type == BOOT_NET_ARP)
        return len >= 42 ? BOOT_NET_ENDPOINT(BOOT_NET_ARP, 0) : 0;
    if (type != 0x0800) return 0;
    const u8 *ip = p + 14;
    usize header, total;
    if (!net_ip_shape(ip, len - 14, &header)) return 0;
    total = net_be16(ip + 2);
    if (total > len - 14 || total < header + 8) return 0;
    const u8 *l4 = ip + header;
    u32 protocol = ip[9];
    if (protocol == BOOT_NET_TCP || protocol == BOOT_NET_UDP)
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
    if (protocol == BOOT_NET_TCP || protocol == BOOT_NET_UDP)
        return BOOT_NET_ENDPOINT(protocol, net_be16(l4));
    if (protocol == BOOT_NET_ICMP && l4[0] == 8)
        return BOOT_NET_ENDPOINT(protocol, net_be16(l4 + 4));
    return 0;
}

static void net_copy(u8 *out, const u8 *in, usize len) {
    __asm__ volatile("rep movsb" : "+D"(out), "+S"(in), "+c"(len) :: "memory");
}

static QueuedFrame *net_queue_slot(usize i, u32 position) {
    position %= ENDPOINT_DEPTH;
    return &endpoints[i].pages[position / 2][position % 2];
}

bool net_owner_ready(const Space *space) {
    for (usize i = 0; i < NET_ENDPOINTS; i++)
        if (endpoints[i].owner == space && endpoints[i].count) return true;
    return false;
}

static i64 net_read(Space *space, u8 *out, usize capacity, usize *budget) {
    if (out) for (usize i = 0; i < NET_ENDPOINTS; i++) {
        if (endpoints[i].owner != space || !endpoints[i].count) continue;
        QueuedFrame *frame = net_queue_slot(i, endpoints[i].head++);
        endpoints[i].count--;
        if (frame->len > capacity) continue;
        net_copy(out, frame->bytes, frame->len);
        return frame->len;
    }
    while (*budget) {
        u8 *p;
        i64 n = virtio_net_rx_peek(&p);
        if (n <= 0) return n;
        (*budget)--;
        u32 key = net_packet_key(p, (usize)n);
        bool arp_request = key == BOOT_NET_ENDPOINT(BOOT_NET_ARP, 0) && net_be16(p + 20) == 1;
        bool echo_request = key == NET_ECHO_REQUEST;
        usize control = NET_ENDPOINTS;
        if (arp_request || echo_request) for (usize i = 0; i < NET_ENDPOINTS; i++) {
            Space *owner = endpoints[i].owner;
            if (!owner || !net_link_current(owner)) continue;
            if (control == NET_ENDPOINTS) control = i;
            if (endpoints[i].listener) { control = i; break; }
        }
        bool direct = false;
        for (usize i = 0; key && i < NET_ENDPOINTS; i++) {
            Space *owner = endpoints[i].owner;
            if (!owner || !net_link_current(owner)) continue;
            if (endpoints[i].key != key && i != control) continue;
            if (i == control && !endpoints[i].listener && arp_request) {
                /* An active ARP lookup or address probe handles these requests. */
                bool bound = false;
                for (usize j = 0; j < NET_ENDPOINTS; j++)
                    if (endpoints[j].owner && net_link_current(endpoints[j].owner) &&
                        endpoints[j].key == key) { bound = true; break; }
                if (bound && endpoints[i].key != key) continue;
            }
            if (owner == space && out && !direct && (usize)n <= capacity) {
                net_copy(out, p, (usize)n);
                direct = true;
            } else if (endpoints[i].count == ENDPOINT_DEPTH) endpoint_drops++;
            else {
                QueuedFrame *frame = net_queue_slot(i, endpoints[i].head + endpoints[i].count++);
                frame->len = (u16)n;
                net_copy(frame->bytes, p, (usize)n);
            }
        }
        virtio_net_rx_release();
        if (direct) return n;
    }
    return 0;
}

void net_distribute(usize budget) {
    if (!virtio_net_rx_ready()) return;
    (void)net_read(0, 0, 0, &budget);
    virtio_net_kick();
}

void net_interrupt_ack(void) {
    virtio_net_ack();
    net_irqs++;
    lapic_eoi();
}

void net_space_destroy(Space *space) {
    release_endpoints(space);
    virtio_net_end(space);
}

bool net_page_busy(usize address) { return virtio_net_page_busy(address); }

void net_note_wait(bool timer) {
    if (timer) net_timer_arms++;
    else net_irq_waits++;
}

i64 net_call(Space *current, u64 op, usize arg, usize len) {
    i64 status = 0;
    switch (op) {
    case BOOT_NET_OPEN: {
        u8 mac[6];
        if (!current->may_net || len != 6 || !user_range(&current->vm, arg, len, true)) break;
        if (virtio_net_open(mac)) {
            if (!copy_to_user(&current->vm, arg, mac, sizeof mac)) break;
            bool up = virtio_net_link();
            u32 generation = virtio_net_generation();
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
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        return net_bind(current, (u32)arg, len);
    case BOOT_NET_READ:
    case BOOT_NET_WRITE: {
        bool read = op == BOOT_NET_READ;
        u8 bytes[NET_FRAME_MAX];
        if (!current->may_net || len < 14 || len > NET_FRAME_MAX ||
            !user_range(&current->vm, arg, len, read)) break;
        if (!net_link_current(current)) return BOOT_NET_LINK_CHANGED;
        if (!read && !copy_from_user(&current->vm, bytes, arg, len)) break;
        if (!net_service(clock_ns())) return BOOT_NOT_FOUND;
        if (read) {
            usize budget = 16;
            status = net_read(current, bytes, len, &budget);
            virtio_net_kick();
            if (status > 0 && !copy_to_user(&current->vm, arg, bytes, (usize)status)) break;
        } else status = virtio_net_write(bytes, len);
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
        if (!read) for (usize i = 0; i < count; i++) {
            NetFrameHeader *p = &headers[i];
            if (!copy_from_user(&current->vm, p, arg + i * sizeof(BootNetFrame), sizeof *p))
                return BOOT_INVALID;
            u32 size = p->len, tail = p->tail_len;
            if (size < 14 || size > NET_FRAME_MAX || tail > size - 14 ||
                (tail && !user_range(&current->vm, (usize)p->tail, tail, false)))
                return BOOT_INVALID;
        }
        if (!net_service(clock_ns())) return BOOT_NOT_FOUND;
        usize done = 0;
        usize budget = 16;
        i64 result = 0;
        u8 bytes[NET_FRAME_MAX];
        while (done < count) {
            usize slot = arg + done * sizeof(BootNetFrame);
            usize payload = slot + __builtin_offsetof(BootNetFrame, bytes);
            if (read) {
                result = net_read(current, bytes, sizeof bytes, &budget);
                u32 received = (u32)result;
                if (result > 0 && (!copy_to_user(&current->vm, payload, bytes, received) ||
                    !copy_to_user(&current->vm, slot, &received, sizeof received))) result = BOOT_INVALID;
            } else {
                const NetFrameHeader *p = &headers[done];
                usize head = p->len - p->tail_len;
                if (!copy_from_user(&current->vm, bytes, payload, head)) result = BOOT_INVALID;
                else if (!p->tail_len) result = virtio_net_queue(bytes, head);
                else {
                    NetDmaSpan span[2];
                    u32 spans = 0, left = p->tail_len;
                    usize addr = (usize)p->tail;
                    /* The BSP owns the VM and pins these DMA pages until completion. */
                    while (left) {
                        usize offset = addr % PAGE;
                        u32 size = (u32)min_size(left, PAGE - offset);
                        span[spans++] = (NetDmaSpan){user_physical(&current->vm, addr) + offset, size};
                        addr += size;
                        left -= size;
                    }
                    result = virtio_net_queue_loan(bytes, head, span, spans, current);
                }
            }
            if (result <= 0) break;
            done++;
        }
        virtio_net_kick();
        return result < 0 && result != BOOT_NO_SPACE ? result : (i64)done;
    }
    case BOOT_NET_TX_PENDING: {
        if (!current->may_net || !len || len > VM_GRANULE || !user_range(&current->vm, arg, len, false)) break;
        if (!net_service(clock_ns())) return BOOT_NOT_FOUND;
        while (len) {
            usize offset = arg % PAGE, n = min_size(len, PAGE - offset);
            if (virtio_net_loan_busy(user_physical(&current->vm, arg) + offset, n)) {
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
        if (arg == BOOT_NET_TIMER_ARMS) return (i64)net_timer_arms;
        if (arg == BOOT_NET_IRQ_WAITS) return (i64)net_irq_waits;
        if (arg == BOOT_NET_ENDPOINT_DROPS) return (i64)endpoint_drops;
        return (i64)(arg == BOOT_NET_IRQS ? net_irqs : virtio_net_stat(arg));
    default:
        break;
    }
    return BOOT_INVALID;
}
