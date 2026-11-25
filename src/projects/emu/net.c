#include "pc.h"
#ifdef __wasm64__
#include "usb_xhci.h"
#endif

enum { QUEUE = 256, DESC_BYTES = 16, VNET_HEADER = 10, IO_PORT = 0xc000 };
enum { MAC = 1u << 5, LINK = 1u << 16, NEXT = 1, DEVICE_WRITE = 2 };
static const u8 mac[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};

typedef struct NetSpan { u64 at; u32 len; } NetSpan;
typedef struct NetRing { u64 table, avail, used; } NetRing;

static bool range(const X86 *x, u64 at, u64 n) { return at <= x->ram_size && n <= x->ram_size - at; }

static bool ring(const X86 *x, const NetQueue *q, NetRing *r) {
    u64 table = (u64)q->pfn << 12;
    *r = (NetRing){table, table + QUEUE * DESC_BYTES, table + 8192};
    return q->pfn && range(x, table, 8192 + 4 + 8 * QUEUE);
}

static bool net_chain(const X86 *x, u64 table, u32 head, bool write, NetSpan out[QUEUE], u32 *count, u64 *total) {
    *total = 0;
    *count = 0;
    while (*count < QUEUE && head < QUEUE) {
        const u8 *d = x->ram + table + DESC_BYTES * head;
        NetSpan item = {little_get(d, 8), (u32)little_get(d + 8, 4)};
        u32 flags = (u32)little_get(d + 12, 2);
        if ((flags & ~(u32)NEXT) != (write ? DEVICE_WRITE : 0) || !range(x, item.at, item.len)) return false;
        out[(*count)++] = item;
        *total += item.len;
        if (!(flags & NEXT)) return true;
        head = (u32)little_get(d + 14, 2);
    }
    return false;
}

static void net_irq(Pc *pc) {
    VirtioNet *net = &pc->net;
    pc_irq_line(pc, net->irq, net->isr && !(net->command & 0x400));
}

static bool service_queue(Pc *pc, u32 index) {
    VirtioNet *net = &pc->net;
    X86 *x = pc->cpu;
    NetQueue *q = &net->queue[index];
    NetRing r;
    if (!ring(x, q, &r)) return false;
    u32 pending = (u16)(little_get(x->ram + r.avail + 2, 2) - q->available);
    if (pending > QUEUE) return false;
    bool completed = false, irq = !(x->ram[r.avail] & 1);
    for (u32 i = 0; i < pending; i++) {
        u32 head = (u32)little_get(x->ram + r.avail + 4 + 2 * (q->available % QUEUE), 2);
        NetSpan spans[QUEUE];
        u32 count;
        u64 total;
        if (!net_chain(x, r.table, head, index == 0, spans, &count, &total)) return false;
        u8 frame[VNET_HEADER + PC_FRAME_MAX];
        u32 length;
        if (!index) {
            length = net->receive(net->arg, frame + VNET_HEADER);
            if (!length) break;
            if (length < PC_FRAME_MIN || length > PC_FRAME_MAX || total < length + VNET_HEADER) return false;
            memset(frame, 0, VNET_HEADER);
            length += VNET_HEADER;
            u32 sent = 0;
            for (u32 j = 0; j < count && sent < length; j++) {
                u32 n = (u32)min_size(spans[j].len, length - sent);
                if (!x86_dma_write(x, spans[j].at, frame + sent, n)) return false;
                sent += n;
            }
            net->received++;
        } else {
            if (total < VNET_HEADER + PC_FRAME_MIN || total > sizeof frame) return false;
            u32 offset = 0;
            for (u32 j = 0; j < count; j++) {
                memcpy(frame + offset, x->ram + spans[j].at, spans[j].len);
                offset += spans[j].len;
            }
            if (frame[0] || frame[1]) return false;
            if (!net->send(net->arg, frame + VNET_HEADER, offset - VNET_HEADER)) break;
            net->sent++;
            length = 0;
        }
        u8 used[8], next[2];
        little_put(used, 4, head);
        little_put(used + 4, 4, length);
        little_put(next, 2, (u16)(q->used + 1));
        if (!x86_dma_write(x, r.used + 4 + 8 * (q->used % QUEUE), used, sizeof used) ||
            !x86_dma_write(x, r.used + 2, next, sizeof next)) return false;
        q->used++;
        q->available++;
        completed = true;
    }
    if (completed && irq) { net->isr |= 1; net_irq(pc); }
    return true;
}

bool pc_net_service(Pc *pc) {
    VirtioNet *net = &pc->net;
    if (!net->send || !(net->command & 4) || !(net->status & 4) || (net->status & 0xc0)) return true;
    return service_queue(pc, 1) && service_queue(pc, 0);
}

void pc_attach_net(Pc *pc, PcNetSend *send, PcNetReceive *receive, void *arg) {
    if (!send || !receive || pc->net.send) die("emu: invalid or duplicate network backend");
    pc->net = (VirtioNet){.send = send, .receive = receive, .arg = arg, .port = IO_PORT, .irq = IRQ_NET};
}

bool pc_net_register(Pc *pc, u32 offset, u32 width, bool write, u32 *value) {
    VirtioNet *net = &pc->net;
    NetQueue *q = net->selected < 2 ? &net->queue[net->selected] : 0;
    if (offset == 0 && width == 4 && !write) { *value = MAC | LINK; return true; }
    if (offset == 4 && width == 4) {
        if (!write) *value = net->features;
        else if (*value & ~(u32)(MAC | LINK)) return false;
        else net->features = *value;
        return true;
    }
    if (offset == 8 && width == 4) {
        if (!write) *value = q ? q->pfn : 0;
        else {
            if (!q || (*value && (q->pfn || !range(pc->cpu, (u64)*value << 12, 8192 + 4 + 8 * QUEUE)))) return false;
            *q = (NetQueue){.pfn = *value};
        }
        return true;
    }
    if (offset == 12 && width == 2 && !write) { *value = q ? QUEUE : 0; return true; }
    if (offset == 14 && width == 2) {
        if (write) net->selected = (u16)*value;
        else *value = net->selected;
        return true;
    }
    if (offset == 16 && width == 2 && write) return *value < 2 && pc_net_service(pc);
    if (offset == 18 && width == 1) {
        if (!write) *value = net->status;
        else if (!*value) {
            net->features = net->selected = net->status = net->isr = 0;
            net->queue[0] = net->queue[1] = (NetQueue){0};
            net_irq(pc);
        } else {
            if ((*value & 4) && (!(net->features & MAC) || !net->queue[0].pfn || !net->queue[1].pfn)) return false;
            net->status = (u8)*value;
        }
        return true;
    }
    if (offset == 19 && width == 1 && !write) {
        *value = net->isr;
        net->isr = 0;
        net_irq(pc);
        return true;
    }
    if (offset >= 20 && offset < 28 && !write && width <= 28 - offset) {
        u8 config[8] = {0};
        memcpy(config, mac, sizeof mac);
        config[6] = 1;
        *value = (u32)little_get(config + offset - 20, width);
        return true;
    }
    return false;
}

bool pc_pci_config(Pc *pc, u32 byte, u32 width, bool write, u32 *value) {
#ifdef __wasm64__
    if (pc->pci_mode && usb_xhci_pci(pc->pci_address, byte, width, write, value)) return true;
#endif
    VirtioNet *net = &pc->net;
    u32 mask = width == 4 ? 0xffffffffu : (1u << (8 * width)) - 1;
    u32 shift = byte * 8, address = pc->pci_address;
    if (!net->send || !pc->pci_mode || (address & ~0x8fcu) != 0x80000000u) {
        if (!write) *value = mask;
        return true;
    }
    u32 reg = address & 0xfc;
    bool bridge = !(address & 0x800);
    u32 data = 0;
    switch (reg) {
    case 0: data = bridge ? 0x10ff1af4u : 0x10001af4u; break;
    case 4:
        if (!bridge) {
            if (write) {
                net->command = (u16)(((net->command & ~(mask << shift)) | ((*value & mask) << shift)) & 0x405);
                net_irq(pc);
            }
            data = net->command;
        }
        break;
    case 8: data = bridge ? 0x06000000u : 0x02000000u; break;
    case 0x10:
        if (!bridge) {
            if (write && width == 4) {
                net->sizing = *value == 0xffffffffu;
                u32 port = *value & ~31u;
                if (!net->sizing && port) {
                    if (port < 0x1000 || port > 0xffe0 || (port >> 8) == 0xcf) return false;
                    net->port = (u16)port;
                } else if (!net->sizing) net->port = 0;
            }
            data = net->sizing ? 0xffffffe1u : (u32)net->port | 1u;
        }
        break;
    case 0x2c: if (!bridge) data = 0x00011af4; break;
    case 0x3c: if (!bridge) data = 0x100 | net->irq; break;
    default: break;
    }
    if (!write) *value = (data >> shift) & mask;
    return true;
}
