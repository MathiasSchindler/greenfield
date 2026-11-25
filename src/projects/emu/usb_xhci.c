#include "usb_xhci.h"
#include "emu_xhci.h"

enum {
    OP = 0x20, PORT = OP + 0x400, RT = 0x800, DB = 0x1000,
    CRCR = OP + 0x18, DCBAA = OP + 0x30, ERSTBA = RT + 0x30,
    TR_NORMAL = 1, TR_SETUP = 2, TR_DATA = 3, TR_STATUS = 4, TR_LINK = 6,
    ENABLE_SLOT = 9, DISABLE_SLOT = 10, ADDRESS_DEVICE = 11, CONFIGURE_EP = 12,
    TRANSFER = 32, COMMAND = 33,
    SUCCESS = 1, USB_ERROR = 4, TRB_ERROR = 5, STALL = 6, SHORT = 13,
    CONTROL = 1, BULK = 2, MAX_TRANSFER = 16 * KiB,
};

typedef struct Ring { u64 next; bool cycle; } Ring;
typedef struct Trb { u64 addr, ptr; u32 status, control; } Trb;
typedef struct Request { u64 setup, addr, event; u32 endpoint, size, kind; bool in; } Request;
static struct {
    X86 *cpu;
    Ring commands, ep[32];
    Request request;
    u32 regs[DB / 4], event_count, event_next;
    u64 events;
    u16 pci_command;
    bool slot, port_enabled, event_cycle;
    u8 payload[MAX_TRANSFER];
} xhci;

static const u8 *dma(u64 addr, usize size) {
    X86 *x = xhci.cpu;
    return addr <= x->ram_size && size <= x->ram_size - addr ? x->ram + addr : 0;
}

static u64 reg64(u32 reg) {
    return xhci.regs[reg / 4] | (u64)xhci.regs[reg / 4 + 1] << 32;
}

static bool event(u64 ptr, u32 code, u32 size, u32 type, u32 ep, u32 slot) {
    if (!xhci.event_count) {
        const u8 *table = dma(reg64(ERSTBA) & ~63ull, 16);
        if (!table || xhci.regs[(RT + 0x28) / 4] != 1) return false;
        xhci.events = little_get(table, 8);
        u64 count = little_get(table + 8, 4);
        if (!xhci.events || count < 16 || count > 4096 || !dma(xhci.events, (usize)count * 16))
            return false;
        xhci.event_count = (u32)count;
    }
    u8 out[16];
    little_put(out, 8, ptr);
    little_put(out + 8, 4, code << 24 | size);
    little_put(out + 12, 4, slot << 24 | ep << 16 | type << 10 | xhci.event_cycle);
    if (!x86_dma_write(xhci.cpu, xhci.events + (u64)xhci.event_next * 16, out, sizeof out)) return false;
    if (++xhci.event_next == xhci.event_count) {
        xhci.event_next = 0;
        xhci.event_cycle = !xhci.event_cycle;
    }
    return true;
}

static bool take(Ring *ring, Trb *trb) {
    for (u32 n = 0; n < 2; n++) {
        if (!ring->next || ring->next % 16) return false;
        const u8 *p = dma(ring->next, 16);
        if (!p) return false;
        u32 flags = (u32)little_get(p + 12, 4);
        if ((flags & 1) != (u32)ring->cycle) return false;
        u64 ptr = little_get(p, 8);
        if ((flags >> 10 & 63) != TR_LINK) {
            *trb = (Trb){ring->next, ptr, (u32)little_get(p + 8, 4), flags};
            ring->next += 16;
            return true;
        }
        ring->next = ptr & ~15ull;
        ring->cycle ^= (flags & 2) != 0;
    }
    return false;
}

static bool contexts(u64 addr, bool address) {
    const u8 *in = dma(addr, 33 * 32);
    const u8 *table = dma(reg64(DCBAA) & ~63ull, 16);
    if (!in || !table) return false;
    u64 out = little_get(table + 8, 8);
    u32 add = (u32)little_get(in + 4, 4);
    if (!out || !dma(out, 32 * 32) || (out < addr + 33 * 32 && addr < out + 32 * 32) ||
        !(add & 1) || (address && (add != 3 || !xhci.port_enabled ||
        (little_get(in + 36, 4) >> 16 & 255) != 1))) return false;
    if (!x86_dma_write(xhci.cpu, out, in + 32, 32)) return false;
    for (u32 ep = 1; ep < 32; ep++) {
        if (!(add & (1u << ep))) continue;
        const u8 *ctx = in + (ep + 1) * 32;
        u32 type = (u32)little_get(ctx + 4, 4) >> 3 & 7;
        if ((ep == 1 && type != 4) || (ep > 1 && type != (ep & 1 ? 6u : 2u))) return false;
        u64 dequeue = little_get(ctx + 8, 8);
        xhci.ep[ep] = (Ring){dequeue & ~15ull, (dequeue & 1) != 0};
        if (!x86_dma_write(xhci.cpu, out + ep * 32, ctx, 32)) return false;
    }
    return true;
}

static bool command(void) {
    Trb trb;
    if (!take(&xhci.commands, &trb)) return false;
    u32 slot = trb.control >> 24, code = TRB_ERROR;
    switch (trb.control >> 10 & 63) {
    case ENABLE_SLOT:
        if (!xhci.slot && (xhci.regs[(OP + 0x38) / 4] & 255)) {
            xhci.slot = true;
            slot = SUCCESS;
            code = SUCCESS;
        }
        break;
    case DISABLE_SLOT:
        if (slot == 1 && xhci.slot) {
            xhci.slot = false;
            memset(xhci.ep, 0, sizeof xhci.ep);
            code = SUCCESS;
        }
        break;
    case ADDRESS_DEVICE:
    case CONFIGURE_EP:
        if (slot == 1 && xhci.slot && contexts(trb.ptr & ~15ull, (trb.control >> 10 & 63) == ADDRESS_DEVICE))
            code = SUCCESS;
        break;
    default: break;
    }
    return event(trb.addr, code, 0, COMMAND, 0, slot);
}

static bool transfer(u32 ep) {
    Trb trb, data;
    if (!xhci.slot || !ep || ep >= 32 || xhci.request.kind || !take(&xhci.ep[ep], &trb)) return false;
    Request request = {.endpoint = ep, .event = trb.addr};
    u32 type = trb.control >> 10 & 63;
    if (ep == 1) {
        if (type != TR_SETUP || !(trb.control & 64) || (trb.status & 0x1ffff) != 8) return false;
        request.kind = CONTROL;
        request.setup = trb.ptr;
        request.in = (trb.ptr & 128) != 0;
        request.size = (u32)(trb.ptr >> 48);
        if (request.size) {
            if (!take(&xhci.ep[1], &data) || (data.control >> 10 & 63) != TR_DATA ||
                ((data.control & (1u << 16)) != 0) != request.in ||
                (data.status & 0x1ffff) != request.size) return false;
            request.addr = data.ptr;
        }
        if (!take(&xhci.ep[1], &trb) || (trb.control >> 10 & 63) != TR_STATUS) return false;
        request.event = trb.addr;
    } else {
        if (type != TR_NORMAL) return false;
        request.kind = BULK;
        request.in = (ep & 1) != 0;
        request.size = trb.status & 0x1ffff;
        request.addr = trb.ptr;
    }
    const u8 *buffer = dma(request.addr, request.size);
    if (request.size > sizeof xhci.payload || !buffer) return false;
    if (!request.in && request.size) memcpy(xhci.payload, buffer, request.size);
    xhci.request = request;
    // Yield to JavaScript before the guest polls the completion ring again.
    xhci.cpu->event_at = 0;
    return true;
}

static void reset(void) {
    memset(xhci.regs, 0, sizeof xhci.regs);
    memset(xhci.ep, 0, sizeof xhci.ep);
    xhci.commands = (Ring){0};
    xhci.event_count = xhci.event_next = 0;
    xhci.event_cycle = true;
    xhci.port_enabled = xhci.slot = false;
}

static bool mmio(void *bus, u32 offset, u32 width, bool write, u64 *value) {
    (void)bus;
    if (!(xhci.pci_command & 2)) return false;
    if (!write && !offset && width == 1) { *value = OP; return true; }
    if (width != 4 || offset % 4) return false;
    if (offset >= DB) {
        if (!write || !(xhci.pci_command & 4) || !(xhci.regs[OP / 4] & 1)) return false;
        if (offset == DB && !*value) return command();
        return offset == DB + 4 && *value < 32 && transfer((u32)*value);
    }
    if (write) {
        if (offset < OP) return false;
        if (offset == OP && (*value & 2)) { reset(); return true; }
        if (offset == PORT) {
            if (*value & 16) xhci.port_enabled = true;
            return true;
        }
        xhci.regs[offset / 4] = (u32)*value;
        if (offset == CRCR + 4) {
            u64 crcr = reg64(CRCR);
            xhci.commands = (Ring){crcr & ~63ull, (crcr & 1) != 0};
        }
        return true;
    }
    switch (offset) {
    case 0: *value = 0x01000000u | OP; break;
    case 4: *value = 0x01000101; break; // One root port, interrupter and slot.
    case 0x10: *value = 0x00100001; break; // 32-byte contexts; protocol capability at 0x40.
    case 0x14: *value = DB; break;
    case 0x18: *value = RT; break;
    case 0x40: *value = 0x02000002; break;
    case 0x44: *value = 0x20425355; break;
    case 0x48: *value = 0x101; break;
    case OP + 4: *value = !(xhci.regs[OP / 4] & 1); break;
    case OP + 8: *value = 1; break;
    case PORT: *value = 1u | 1u << 9 | 3u << 10 | (xhci.port_enabled ? 2u : 0u); break;
    default: *value = xhci.regs[offset / 4]; break;
    }
    return true;
}

bool usb_xhci_attach(X86 *cpu) {
    if (xhci.cpu || cpu->mmio) return false;
    xhci.cpu = cpu;
    reset();
    cpu->mmio = mmio;
    cpu->mmio_base = EMU_XHCI_BAR;
    cpu->mmio_size = EMU_XHCI_SIZE;
    return true;
}

bool usb_xhci_pci(u32 addr, u32 byte, u32 width, bool write, u32 *value) {
    if (!xhci.cpu || (addr & ~0xfcu) != (0x80000000u | EMU_XHCI_PCI_SLOT << 11)) return false;
    u32 mask = width == 4 ? 0xffffffffu : (1u << (width * 8)) - 1;
    u32 shift = byte * 8, data = 0;
    switch (addr & 0xfc) {
    case 0: data = EMU_XHCI_PCI_ID; break;
    case 4:
        if (write) xhci.pci_command = (u16)((xhci.pci_command & ~(mask << shift)) | ((*value & mask) << shift));
        data = xhci.pci_command;
        break;
    case 8: data = 0x0c033000; break;
    case 0x10: data = EMU_XHCI_BAR; break;
    default: break;
    }
    if (!write) *value = (data >> shift) & mask;
    return true;
}

bool usb_xhci_pending(void) { return xhci.request.kind != 0; }

#define EXPORT(name) __attribute__((export_name(#name)))
EXPORT(usb_kind) u32 usb_kind(void) { return xhci.request.kind; }
EXPORT(usb_setup) u64 usb_setup(void) { return xhci.request.setup; }
EXPORT(usb_pipe) u32 usb_pipe(void) { return xhci.request.endpoint >> 1 | (xhci.request.in ? 0x80u : 0); }
EXPORT(usb_size) u32 usb_size(void) { return xhci.request.size; }
EXPORT(usb_buffer) u32 usb_buffer(void) { return (u32)(usize)xhci.payload; }

EXPORT(usb_complete) bool usb_complete(u32 result, u32 size) {
    Request request = xhci.request;
    if (!request.kind || result > 2 || size > request.size || (result && size)) return false;
    u32 code = result == 1 ? STALL : result == 2 ? USB_ERROR : SUCCESS;
    if (!result && size != request.size)
        code = request.kind == BULK && request.in ? SHORT : USB_ERROR;
    if (!result && request.in && size && !x86_dma_write(xhci.cpu, request.addr, xhci.payload, size)) return false;
    if (!event(request.event, code, request.size - size, TRANSFER, request.endpoint, 1)) return false;
    xhci.request = (Request){0};
    x86_set_bus_deadline(xhci.cpu, xhci.cpu->bus_deadline);
    return true;
}
