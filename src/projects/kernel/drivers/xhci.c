#include "xhci.h"
#include "pci_irq.h"
#include "kernel.h"
#ifdef GREENFIELD_UEFI
#include "vm.h"
#endif
#ifdef UEFI_RTL815X_TEST
#include "rtl815x.h"
#endif
#ifdef EMU_RTL8153_NET
#include "net.h"
#endif

enum {
    RING_SIZE = 64, MAX_SLOTS = 8, MAX_DESCRIPTOR = 512, MAX_HUB_DEPTH = 5, MAX_PROBES = 64,
    MAX_SCRATCHPADS = 32,
    NORMAL = 1, SETUP = 2, DATA = 3, STATUS = 4, LINK = 6,
    ENABLE_SLOT = 9, DISABLE_SLOT = 10, ADDRESS_DEVICE = 11, CONFIGURE_EP = 12, EVALUATE_CONTEXT = 13,
    TRANSFER_EVENT = 32, COMMAND_EVENT = 33,
    TRB_CYCLE = 1, ISP = 1 << 2, IOC = 1 << 5, IDT = 1 << 6, DIR_IN = 1 << 16,
    PORT_CHANGE = 0xfe0000, PORT_POWER = 1 << 9,
    IMAN = 0, ERSTSZ = 8, ERSTBA = 16, ERDP = 24,
    USB_FULL = 1, USB_LOW = 2, USB_HIGH = 3, USB_SUPER = 4, USB_HUB = 9,
    HUB_PORT_CONNECTION = 1, HUB_PORT_ENABLED = 1 << 1, HUB_PORT_RESETTING = 1 << 4,
    HUB_RESET = 4, HUB_PORT_POWER = 8, HUB_C_PORT_CONNECTION = 16, HUB_C_PORT_RESET = 20,
    HUB_PORT_LOW_SPEED = 1 << 9, HUB_PORT_HIGH_SPEED = 1 << 10,
};

typedef struct Trb { u64 ptr; u32 status, control; } Trb;
typedef struct Ring { Trb *trb; u32 at, cycle; } Ring;
typedef struct Erst { u64 addr; u32 size, reserved; } Erst;
typedef struct Device {
    _Alignas(4096) Trb control[RING_SIZE];
    _Alignas(64) u32 context[32 * 16];
} Device;
typedef struct UsbPath {
    u32 root, route, depth, speed, tt_slot, tt_port;
    bool multi_tt;
} UsbPath;
_Static_assert(sizeof(Trb) == 16 && sizeof(Erst) == 16, "xHCI DMA layout");

/* These buffers are supervisor-only, physically contiguous and identity mapped. */
#ifdef UEFI_AMDVI
#define USB_DMA __attribute__((section(".dma.xhci")))
#else
#define USB_DMA
#endif
typedef struct XhciDma {
    _Alignas(4096) Trb command_trbs[RING_SIZE], keyboard_trbs[RING_SIZE], mouse_trbs[RING_SIZE], events[RING_SIZE];
    Device devices[MAX_SLOTS];
    _Alignas(64) Erst erst;
    _Alignas(64) u64 dcbaa[MAX_SLOTS + 1], scratchpad_table[MAX_SCRATCHPADS];
    _Alignas(4096) u8 scratchpads[MAX_SCRATCHPADS][4096];
    _Alignas(4096) u32 input[33 * 16];
    _Alignas(64) u8 descriptors[MAX_DESCRIPTOR], key_report[8], mouse_report[8];
} XhciDma;
_Static_assert(sizeof(XhciDma) % 4096 == 0, "xHCI DMA domains use whole pages");

typedef struct HidInput {
    Ring ring;
    BootUsbInfo info;
    u64 pending;
    u32 slot, endpoint, bytes;
} HidInput;

typedef struct Xhci {
    XhciDma *dma;
    Ring commands, control_rings[MAX_SLOTS];
    HidInput keyboard, mouse;
    volatile u8 *cap, *op, *intr, *bells;
    const PciDevice *pci;
    usize aperture;
    u32 event_at, event_cycle, context_words, probes;
    u16 stopped_command;
    PciInterrupt irq;
    u8 usb2_speed_ids[256][4];
    bool scan_fatal;
} Xhci;

static USB_DMA XhciDma first_dma;
static Xhci hosts[XHCI_CONTROLLERS] = {{.dma = &first_dma, .event_cycle = 1}};
static Xhci *hc = &hosts[0];
static Xhci *key_host, *mouse_host;
static u64 mouse_reports;
static i64 mouse_x, mouse_y;
static u8 mouse_buttons;
static bool caps_lock;
static u8 previous[6], keys[32];
static u32 read_at, write_at;

#ifdef UEFI_RTL815X_TEST
typedef struct RtlUsb {
    Ring rings[2];
    u32 slot, endpoint[2];
    bool control_failed;
} RtlUsb;
static RtlUsb rtl[2];
static USB_DMA _Alignas(4096) Trb bulk_trbs[2][2][RING_SIZE];
static USB_DMA _Alignas(64) u8 rtl_control[2][64];
static USB_DMA _Alignas(RTL815X_BULK_BYTES) u8 bulk_buffer[RTL815X_BULK_BYTES];
static bool bulk_failed;
static u8 usb3_speed_id[256];
#endif
#ifdef EMU_RTL8153_NET
enum { RX_COUNT = 2 };
static _Alignas(RTL815X_BULK_BYTES) u8 rx_buffer[RX_COUNT][RTL815X_BULK_BYTES];
static struct { u64 trb; int size; } receive[RX_COUNT];
static u32 rx_head;
static bool rx_interrupts;

static bool consume_rx(Trb event) {
    if ((event.control >> 10 & 63) != TRANSFER_EVENT ||
        (event.control >> 24) != rtl[1].slot || (event.control >> 16 & 31) != rtl[1].endpoint[1]) return false;
    u32 code = event.status >> 24, rest = event.status & 0xffffffu;
    for (u32 i = 0; i < RX_COUNT; i++) {
        if (!receive[i].trb || event.ptr != receive[i].trb) continue;
        receive[i].size = (code == 1 || code == 13) && rest <= RTL815X_BULK_BYTES ?
            (int)(RTL815X_BULK_BYTES - rest) : -1;
        receive[i].trb = 0;
        return true;
    }
    return false;
}
#endif

bool xhci_prepare(u32 index) {
    if (index >= XHCI_CONTROLLERS) return false;
    Xhci *host = &hosts[index];
    if (host->dma) return true;
#ifdef GREENFIELD_UEFI
    host->dma = vm_reserve_low_pages(sizeof(XhciDma) / PAGE);
#endif
    host->event_cycle = 1;
    return host->dma != 0;
}

#ifdef UEFI_AMDVI
void xhci_dma_range(u32 index, const u8 **start, const u8 **end) {
    *start = (const u8 *)hosts[index].dma;
    *end = *start + sizeof(XhciDma);
}
#endif

static bool dma_buffer(const void *buffer, usize size, usize align) {
    extern const u8 __bss_start[], __bss_end[];
    usize addr = (usize)buffer, bank = (usize)hc->dma, end = (usize)__bss_end;
    bool known = (addr >= bank && addr - bank < sizeof(XhciDma) && size <= sizeof(XhciDma) - (addr - bank)) ||
                 (addr >= (usize)__bss_start && addr < end && size <= end - addr);
    return known && addr % align == 0 && addr < 0x100000000ull && size <= 65536 - addr % 65536;
}

static u32 get(const volatile u8 *base, usize reg) {
    return *(const volatile u32 *)(base + reg);
}

static void put(volatile u8 *base, usize reg, u32 value) {
    *(volatile u32 *)(base + reg) = value;
}

static void put64(volatile u8 *base, usize reg, u64 value) {
    put(base, reg, (u32)value);
    put(base, reg + 4, (u32)(value >> 32));
}

static bool wait_bits(const volatile u8 *base, usize reg, u32 mask, u32 want, u64 budget) {
    u64 start = clock_ns();
    do {
        if ((get(base, reg) & mask) == want) return true;
        cpu_relax();
    } while (clock_ns() - start < budget);
    return false;
}

static bool claim_controller(u32 offset) {
    for (u32 n = 0; offset && n < 64; n++) {
        if (offset > hc->aperture - 8) return false;
        u32 value = get(hc->cap, offset);
        if ((value & 255) == 1) {
            put(hc->cap, offset, value | (1u << 24));
            if (!wait_bits(hc->cap, offset, 1u << 16, 0, 1000000000)) return false;
            put(hc->cap, offset + 4, 0);
            return true;
        }
        u32 next = (value >> 8) & 255;
        offset = next ? offset + next * 4 : 0;
    }
    return offset == 0;
}

static bool discover_usb2(u32 offset, u32 ports) {
    bool found = false;
    for (u32 n = 0; offset && n < 64; n++) {
        if (offset > hc->aperture - 4) return false;
        u32 value = get(hc->cap, offset);
        if ((value & 255) == 2 && value >> 24 == 2) {
            if (offset > hc->aperture - 16 || get(hc->cap, offset + 4) != 0x20425355u) return false;
            u32 desc = get(hc->cap, offset + 8);
            u32 first = desc & 255, count = desc >> 8 & 255, speeds = desc >> 28;
            if (!first || !count || first + count - 1 > ports ||
                offset + 16 + speeds * 4 > hc->aperture) return false;
            u8 ids[4] = {0, USB_FULL, USB_LOW, USB_HIGH};
            if (speeds) {
                for (u32 i = 1; i < 4; i++) ids[i] = 0;
                for (u32 i = 0; i < speeds; i++) {
                    u32 psi = get(hc->cap, offset + 16 + i * 4), id = psi & 15;
                    if (!id || (psi & 0xc0)) return false;
                    u64 rate = psi >> 16;
                    for (u32 p = (psi >> 4) & 3; p; p--) rate *= 1000;
                    u32 speed = rate == 12000000 ? USB_FULL : rate == 1500000 ? USB_LOW :
                                rate == 480000000 ? USB_HIGH : 0;
                    if (!speed || ids[speed]) return false;
                    for (u32 j = 1; j < 4; j++) if (ids[j] == id) return false;
                    ids[speed] = (u8)id;
                }
            }
            for (u32 port = first; port < first + count; port++) {
                if (hc->usb2_speed_ids[port][0]) return false;
                hc->usb2_speed_ids[port][0] = 1;
                for (u32 speed = 1; speed < 4; speed++) hc->usb2_speed_ids[port][speed] = ids[speed];
            }
            found = true;
        }
#ifdef UEFI_RTL815X_TEST
        if ((value & 255) == 2 && value >> 24 == 3) {
            if (offset > hc->aperture - 16 || get(hc->cap, offset + 4) != 0x20425355u) return false;
            u32 desc = get(hc->cap, offset + 8);
            u32 first = desc & 255, count = desc >> 8 & 255, speeds = desc >> 28;
            if (!first || !count || first + count - 1 > ports ||
                offset + 16 + speeds * 4 > hc->aperture) return false;
            u8 id = speeds ? 0 : USB_SUPER;
            for (u32 i = 0; i < speeds; i++) {
                u32 psi = get(hc->cap, offset + 16 + i * 4);
                u64 rate = psi >> 16;
                for (u32 exp = (psi >> 4) & 3; exp; exp--) rate *= 1000;
                if (rate == 5000000000ull && !(psi & 0xc0)) id = (u8)(psi & 15);
            }
            for (u32 port = first; port < first + count; port++) usb3_speed_id[port] = id;
        }
#endif
        u32 next = value >> 8 & 255;
        offset = next ? offset + next * 4 : 0;
    }
    return found && !offset;
}

static Trb *push(Ring *ring, u64 ptr, u32 size, u32 control) {
    Trb *trb = &ring->trb[ring->at++];
    trb->ptr = ptr;
    trb->status = size;
    store_release(&trb->control, control | ring->cycle);
    if (ring->at == RING_SIZE - 1) {
        Trb *link = &ring->trb[RING_SIZE - 1];
        link->ptr = (usize)ring->trb;
        store_release(&link->control, LINK << 10 | 2 | ring->cycle);
        ring->at = 0;
        ring->cycle ^= 1;
    }
    return trb;
}

static bool next_event(Trb *event) {
    Trb *entry = &hc->dma->events[hc->event_at];
    u32 control = load_acquire(&entry->control);
    if ((control & TRB_CYCLE) != hc->event_cycle) return false;
    *event = (Trb){entry->ptr, entry->status, control};
    if (++hc->event_at == RING_SIZE) {
        hc->event_at = 0;
        hc->event_cycle ^= 1;
    }
    return true;
}

static void acknowledge_events(bool enabled) {
#ifdef EMU_RTL8153_NET
    enabled |= rx_interrupts;
#endif
    put(hc->op, 4, 1 << 3);
    put(hc->intr, IMAN, enabled ? 3 : 1);
    put64(hc->intr, ERDP, (usize)&hc->dma->events[hc->event_at] | 8);
}

static bool wait_event_for(u32 type, const Trb *target, Trb *event, u64 budget) {
    u64 start = clock_ns();
    do {
        if (next_event(event)) {
            acknowledge_events(false);
#ifdef EMU_RTL8153_NET
            if (consume_rx(*event)) continue;
#endif
            if ((event->control >> 10 & 63) == type && event->ptr == (usize)target)
                return true;
        } else cpu_relax();
    } while (clock_ns() - start < budget);
    return false;
}

static bool wait_event(u32 type, const Trb *target, Trb *event) {
    return wait_event_for(type, target, event, 1000000000);
}

static u32 command_slot(u32 kind, u64 address, u32 id) {
    Trb *trb = push(&hc->commands, address, 0, kind << 10 | id << 24), event;
    put(hc->bells, 0, 0);
    return wait_event(COMMAND_EVENT, trb, &event) && (event.status >> 24) == 1 ?
        event.control >> 24 : 0;
}

static bool command(u32 kind, u64 address, u32 id) {
    return id && command_slot(kind, address, id) == id;
}

static int control(u32 id, u8 request_type, u8 request, u32 value, u32 index, u32 length) {
    u64 packet = request_type | (u64)request << 8 | (u64)value << 16 |
                 (u64)index << 32 | (u64)length << 48;
    Ring *ep0 = &hc->control_rings[id - 1];
    Trb *setup = push(ep0, packet, 8, SETUP << 10 | IDT | (length ? 3u << 16 : 0));
    Trb *data = length ? push(ep0, (usize)hc->dma->descriptors, length, DATA << 10 | DIR_IN | ISP) : 0;
    Trb *status = push(ep0, 0, 0, STATUS << 10 | IOC | (length ? 0 : DIR_IN));
    put(hc->bells, id * 4, 1);
    u64 start = clock_ns();
    bool exact = true;
    do {
        Trb event;
        if (!next_event(&event)) { cpu_relax(); continue; }
        acknowledge_events(false);
        if ((event.control >> 10 & 63) != TRANSFER_EVENT ||
            (event.control >> 24) != id || (event.control >> 16 & 31) != 1) continue;
        u32 code = event.status >> 24;
        if (event.ptr == (usize)status) return code == 1 && exact ? 0 : -1;
        if (data && event.ptr == (usize)data && code == 13) exact = false;
        else if (event.ptr == (usize)setup || (data && event.ptr == (usize)data)) break;
    } while (clock_ns() - start < 1000000000);
    return -1;
}

static void endpoint_context(u32 *ctx, Ring *ring, u32 type, u32 packet, u32 interval) {
    ctx[0] = interval << 16;
    ctx[1] = 3u << 1 | type << 3 | packet << 16;
    ctx[2] = (u32)(usize)ring->trb | 1;
    ctx[3] = 0;
    ctx[4] = type == 4 ? 8 : type == 2 || type == 6 ? packet : packet | packet << 16;
}

typedef enum HidProbe { PROBE_ERROR, PROBE_SKIP, PROBE_READY } HidProbe;
static void clear_context(void *p, usize size);

static void copy_slot_context(u32 id) {
    u32 *context = hc->dma->input + hc->context_words;
    for (u32 i = 0; i < 3; i++) context[i] = hc->dma->devices[id - 1].context[i];
    context[3] = 0;
}

static HidProbe configure_hid(u32 id, BootUsbInfo info, u32 len) {
    if (len > MAX_DESCRIPTOR) return PROBE_SKIP;
    if (len < 9 || control(id, 0x80, 6, 0x200, 0, len) ||
        hc->dma->descriptors[0] != 9 || hc->dma->descriptors[1] != 2 || !hc->dma->descriptors[5]) return PROBE_ERROR;
    enum { KEYBOARD = 1, MOUSE = 2 };
    struct { u32 iface, ep, packet, interval; } found[3] = {0};
    u32 config = hc->dma->descriptors[5], iface = 0, protocol = 0, speed = info.speed;
    for (u32 at = 9; at < len;) {
        const u8 *p = hc->dma->descriptors + at;
        if (len - at < 2 || p[0] < 2 || p[0] > len - at) return PROBE_ERROR;
        if (p[1] == 4) {
            protocol = 0;
            if (p[0] >= 9 && !p[3] && p[5] == 3 && p[6] == 1 &&
                ((p[7] == KEYBOARD && !key_host && !hc->keyboard.slot) ||
                 (p[7] == MOUSE && !mouse_host && !hc->mouse.slot))) {
                protocol = p[7];
                iface = p[2];
            }
        }
        if (protocol && !found[protocol].ep && p[1] == 5 && p[0] >= 7 && (p[2] & 0xf0) == 0x80 &&
            (p[2] & 15) && (p[3] & 3) == 3) {
            u32 packet = p[4] | (u32)p[5] << 8;
            if (packet < (protocol == KEYBOARD ? 8u : 3u) ||
                packet > (speed == USB_LOW ? 8u : speed == USB_FULL ? 64u : 1024u) ||
                !p[6] || (speed == USB_HIGH && p[6] > 16)) return PROBE_ERROR;
            found[protocol].ep = 2u * (p[2] & 15) + 1;
            found[protocol].iface = iface;
            found[protocol].packet = packet;
            found[protocol].interval = speed == USB_HIGH ? (u32)p[6] - 1 :
                3 + (31u - (u32)__builtin_clz((u32)p[6]));
        }
        at += p[0];
    }
    u32 last = (u32)max_size(found[KEYBOARD].ep, found[MOUSE].ep);
    if (!last) return PROBE_SKIP;
    if (found[KEYBOARD].ep == found[MOUSE].ep) return PROBE_ERROR;
    clear_context(hc->dma->input, sizeof hc->dma->input);
    hc->dma->input[1] = 1;
    copy_slot_context(id);
    u32 *context = hc->dma->input + hc->context_words;
    context[0] = (context[0] & 0x07ffffffu) | last << 27;
    for (u32 kind = KEYBOARD; kind <= MOUSE; kind++) {
        u32 ep = found[kind].ep;
        if (!ep) continue;
        HidInput *hid = kind == KEYBOARD ? &hc->keyboard : &hc->mouse;
        hc->dma->input[1] |= 1u << ep;
        endpoint_context(hc->dma->input + (ep + 1) * hc->context_words, &hid->ring, 7,
                         found[kind].packet, found[kind].interval);
    }
    if (!command(CONFIGURE_EP, (usize)hc->dma->input, id) || control(id, 0, 9, config, 0, 0))
        return PROBE_ERROR;
    for (u32 kind = KEYBOARD; kind <= MOUSE; kind++) {
        if (!found[kind].ep) continue;
        if (control(id, 0x21, 11, 0, found[kind].iface, 0)) return PROBE_ERROR;
        HidInput *hid = kind == KEYBOARD ? &hc->keyboard : &hc->mouse;
        hid->slot = id;
        hid->endpoint = found[kind].ep;
        hid->bytes = (u32)min_size(found[kind].packet, 8);
        hid->info = info;
        hid->info.interface_class = 3;
        hid->info.subclass = 1;
        hid->info.protocol = (u8)kind;
    }
    return PROBE_READY;
}

static void arm_report(HidInput *hid, u8 *bytes) {
    hid->pending = (usize)push(&hid->ring, (usize)bytes, hid->bytes, NORMAL << 10 | IOC | ISP);
    put(hc->bells, hid->slot * 4, hid->endpoint);
}

static void clear_context(void *p, usize size) {
    __asm__ volatile("rep stosb" : "+D"(p), "+c"(size) : "a"(0u) : "memory");
}

#ifdef UEFI_RTL815X_TEST
static RtlUsb *realtek_slot(u32 id) {
    if (id && rtl[0].slot == id) return &rtl[0];
    if (id && rtl[1].slot == id) return &rtl[1];
    return 0;
}

bool xhci_rtl815x_control(u32 id, u8 type, u8 request, u16 value, u16 index, void *data, u32 length) {
    RtlUsb *nic = realtek_slot(id);
    if (!nic || nic->control_failed || !length || length > sizeof rtl_control[0])
        return false;
    u8 *buffer = rtl_control[nic - rtl];
    bool in = (type & 0x80) != 0;
    if (!in) memcpy(buffer, data, length);
    u64 packet = type | (u64)request << 8 | (u64)value << 16 |
                 (u64)index << 32 | (u64)length << 48;
    Ring *ep0 = &hc->control_rings[id - 1];
    Trb *setup = push(ep0, packet, 8, SETUP << 10 | IDT | (in ? 3u : 2u) << 16);
    Trb *payload = push(ep0, (usize)buffer, length, DATA << 10 | ISP | (in ? DIR_IN : 0));
    Trb *status = push(ep0, 0, 0, STATUS << 10 | IOC | (in ? 0 : DIR_IN));
    put(hc->bells, id * 4, 1);
    u64 start = clock_ns();
    bool exact = true;
    do {
        Trb event;
        if (!next_event(&event)) { cpu_relax(); continue; }
        acknowledge_events(false);
#ifdef EMU_RTL8153_NET
        if (consume_rx(event)) continue;
#endif
        if ((event.control >> 10 & 63) != TRANSFER_EVENT ||
            (event.control >> 24) != id || (event.control >> 16 & 31) != 1) continue;
        u32 code = event.status >> 24;
        if (event.ptr == (usize)status) {
            if (code != 1 || !exact) break;
            if (in) memcpy(data, buffer, length);
            return true;
        }
        if (event.ptr == (usize)payload && code == 13) exact = false;
        else if (event.ptr == (usize)setup || event.ptr == (usize)payload) break;
    } while (clock_ns() - start < 1000000000);
    nic->control_failed = true;
    return false;
}

static int realtek_bulk(u32 id, bool in, const void *data, u32 length, u64 timeout) {
    RtlUsb *nic = realtek_slot(id);
    if (!nic || bulk_failed || !length || length > sizeof bulk_buffer)
        return -1;
    if (!in) memcpy(bulk_buffer, data, length);
    Trb *trb = push(&nic->rings[in], (usize)bulk_buffer, length, NORMAL << 10 | IOC | ISP), event;
    put(hc->bells, id * 4, nic->endpoint[in]);
    if (wait_event_for(TRANSFER_EVENT, trb, &event, timeout) &&
        (event.control >> 24) == id && (event.control >> 16 & 31) == nic->endpoint[in]) {
        u32 code = event.status >> 24, remaining = event.status & 0xffffffu;
        if ((code == 1 || (in && code == 13)) && remaining <= length)
            return (int)(length - remaining);
    }
    // On failure or timeout do not reuse the buffer before disabling the slot.
    bulk_failed = true;
    return -1;
}

int xhci_rtl815x_send(u32 id, const void *data, u32 length, u64 timeout) {
    return realtek_bulk(id, false, data, length, timeout);
}

int xhci_rtl815x_receive(u32 id, const u8 **data, u64 timeout) {
    int bytes = realtek_bulk(id, true, 0, sizeof bulk_buffer, timeout);
    if (bytes >= 0) *data = bulk_buffer;
    return bytes;
}

#ifdef EMU_RTL8153_NET
static void arm_rx(u32 id, u32 index) {
    receive[index].trb = (usize)push(&rtl[1].rings[1], (usize)rx_buffer[index],
                                    RTL815X_BULK_BYTES, NORMAL << 10 | IOC | ISP);
    put(hc->bells, id * 4, rtl[1].endpoint[1]);
}

bool xhci_rtl8153_rx_start(u32 id) {
    if (!id || id != rtl[1].slot || rx_interrupts) return false;
    rx_interrupts = true;
    acknowledge_events(true);
    put(hc->op, 0, 5);
    for (u32 i = 0; i < RX_COUNT; i++) arm_rx(id, i);
    return true;
}

int xhci_rtl8153_rx_poll(const u8 **buffer) {
    Trb event;
    for (u32 n = 0; n < RING_SIZE && next_event(&event); n++) {
        acknowledge_events(false);
        (void)consume_rx(event);
    }
    if (receive[rx_head].trb) return -2;
    *buffer = rx_buffer[rx_head];
    return receive[rx_head].size;
}

bool xhci_rtl8153_rx_release(u32 id) {
    if (!id || id != rtl[1].slot || !rx_interrupts || receive[rx_head].trb) return false;
    arm_rx(id, rx_head);
    rx_head = (rx_head + 1) % RX_COUNT;
    return true;
}

void xhci_rtl8153_ack(void) {
    if (rx_interrupts) put(hc->intr, IMAN, 3);
}
#endif

static bool configure_realtek(u32 id, u32 speed, u32 len, u32 adapter) {
    if (!control(id, 0x80, 6, 0x200, 0, len) && hc->dma->descriptors[0] == 9 && hc->dma->descriptors[1] == 2 &&
        (hc->dma->descriptors[2] | (u32)hc->dma->descriptors[3] << 8) == len && hc->dma->descriptors[5] == 1) {
        u32 ep[2] = {0}, packet[2] = {0}, burst[2] = {0};
        bool vendor = false;
        for (u32 pos = 9; pos < len;) {
            const u8 *p = hc->dma->descriptors + pos;
            if (len - pos < 2 || p[0] < 2 || p[0] > len - pos) return false;
            if (p[1] == 4)
                vendor = p[0] >= 9 && !p[2] && !p[3] && p[5] == 0xff && p[6] == 0xff;
            if (vendor && p[1] == 5 && p[0] == 7 && (p[3] & 3) == 2) {
                u32 in = p[2] >> 7, number = p[2] & 15u;
                if (!number || (p[2] & 0x70) || ep[in]) return false;
                packet[in] = p[4] | (u32)p[5] << 8;
                if (packet[in] != (speed == USB_SUPER ? 1024u : 512u)) return false;
                ep[in] = number * 2 + in;
                if (speed == USB_SUPER) {
                    if (len - pos < 13 || p[7] != 6 || p[8] != 0x30 || p[9] > 15) return false;
                    burst[in] = p[9];
                }
            }
            pos += p[0];
        }
        if (!ep[0] || !ep[1]) return false;
        clear_context(hc->dma->input, sizeof hc->dma->input);
        hc->dma->input[1] = 1u | 1u << ep[0] | 1u << ep[1];
        copy_slot_context(id);
        hc->dma->input[hc->context_words] = (hc->dma->input[hc->context_words] & 0x07ffffffu) |
                               (u32)max_size(ep[0], ep[1]) << 27;
        for (u32 i = 0; i < 2; i++) {
            clear_context(bulk_trbs[adapter][i], sizeof bulk_trbs[adapter][i]);
            rtl[adapter].rings[i] = (Ring){.trb = bulk_trbs[adapter][i], .cycle = 1};
            rtl[adapter].endpoint[i] = ep[i];
            u32 *ctx = hc->dma->input + (ep[i] + 1) * hc->context_words;
            endpoint_context(ctx, &rtl[adapter].rings[i], i ? 6 : 2, packet[i], 0);
            ctx[1] |= burst[i] << 8;
        }
        return command(CONFIGURE_EP, (usize)hc->dma->input, id) && !control(id, 0, 9, 1, 0, 0);
    }
    return false;
}

static bool realtek_product(BootUsbInfo info) {
    return info.vendor == RTL815X_VENDOR &&
           (info.product == RTL8152_PRODUCT || info.product == RTL8153_PRODUCT);
}

#ifdef EMU_RTL8153_NET
static const char *run_realtek_net(void) {
    if (!rtl[1].slot) return "RTL8153 not found";
    const char *failure = rtl8153_net_start(rtl[1].slot);
    if (failure) return failure;
    net_select_device(&rtl8153_net_device);
    serial_text("kernel: USB RTL8153 ready; run dhcp\n");
    return 0;
}
#else
static bool run_realtek_test(void) {
    if (!rtl[0].slot && !rtl[1].slot) {
        serial_text("kernel: USB Realtek cable test: adapter not found\n");
        return true;
    }
    bool pair = rtl[0].slot && rtl[1].slot;
    const char *failure = pair ? rtl815x_pair_test(rtl[0].slot, rtl[1].slot) :
        rtl[0].slot ? rtl815x_packet_test(rtl[0].slot, RTL8152_PRODUCT) :
                      rtl815x_packet_test(rtl[1].slot, RTL8153_PRODUCT);
    bool disabled = true;
    for (u32 i = 0; i < 2; i++) {
        u32 slot = rtl[i].slot;
        if (!slot) continue;
        if (command(DISABLE_SLOT, 0, slot)) {
            hc->dma->dcbaa[slot] = 0;
            rtl[i].slot = 0;
        } else disabled = false;
    }
    serial_text("kernel: USB Realtek cable test: ");
    serial_text(failure ? failure : !disabled ? "could not disable USB slot" :
#ifdef EMU_RTL8152
                "matched ARP reply from 192.0.2.2");
#else
                pair ? "bidirectional traffic verified" : "matched Ethernet reply");
#endif
    console_byte('\n');
    return disabled;
}
#endif
#endif

static const char *probe_device(UsbPath path, u32 slots);

static bool scan_complete(void) {
#if defined(UEFI_RTL815X_TEST) && !defined(EMU_RTL8153_NET)
    return hc->keyboard.slot && rtl[0].slot && rtl[1].slot;
#else
    return (key_host || hc->keyboard.slot) && (mouse_host || hc->mouse.slot);
#endif
}

static void usb_delay(u64 ns) {
    u64 start = clock_ns();
    while (clock_ns() - start < ns) cpu_relax();
}

static bool hub_port_status(u32 id, u32 port, u32 *state) {
    if (control(id, 0xa3, 0, 0, port, 4)) return false;
    *state = (u32)hc->dma->descriptors[0] | (u32)hc->dma->descriptors[1] << 8 |
        (u32)hc->dma->descriptors[2] << 16 | (u32)hc->dma->descriptors[3] << 24;
    return true;
}

static bool hub_multi_tt(u32 id, u32 len) {
    if (len < 9 || len > MAX_DESCRIPTOR || control(id, 0x80, 6, 0x200, 0, len)) return false;
    for (u32 at = 9; at < len;) {
        const u8 *p = hc->dma->descriptors + at;
        if (len - at < 2 || p[0] < 2 || p[0] > len - at) return false;
        if (p[0] >= 9 && p[1] == 4 && p[3] && p[5] == USB_HUB && p[7] == 2)
            return !control(id, 1, 11, p[3], p[2], 0);
        at += p[0];
    }
    return false;
}

static void scan_failure(UsbPath path, const char *reason);

static const char *scan_hub(u32 id, UsbPath path, u32 slots, u32 config, u32 protocol, u32 len) {
    if (path.depth >= MAX_HUB_DEPTH) return "USB hub route exceeds five downstream tiers";
    if (path.speed != USB_FULL && (path.speed != USB_HIGH || (protocol != 1 && protocol != 2)))
        return "unsupported USB hub speed or transaction translator";
    if (control(id, 0, 9, config, 0, 0)) return "USB hub configuration failed";
    bool multi = path.speed == USB_HIGH && protocol == 2;
    if (multi && !hub_multi_tt(id, len)) return "USB hub multi-TT interface setup failed";
    if (control(id, 0xa0, 6, 0x2900, 0, 7))
        return "USB hub descriptor or configuration failed";
    u32 ports = hc->dma->descriptors[2], characteristics = (u32)hc->dma->descriptors[3] | (u32)hc->dma->descriptors[4] << 8;
    if (hc->dma->descriptors[1] != 0x29 || !ports || ports > 15 ||
        hc->dma->descriptors[0] < 7 + 2 * ((ports + 8) / 8))
        return "invalid or unsupported USB hub descriptor";
    u64 power_ns = (u64)hc->dma->descriptors[5] * 2000000;
    clear_context(hc->dma->input, sizeof hc->dma->input);
    hc->dma->input[1] = 1;
    copy_slot_context(id);
    u32 *ctx = hc->dma->input + hc->context_words;
    ctx[0] |= 1u << 26;
    if (multi) ctx[0] |= 1u << 25;
    ctx[1] = (ctx[1] & 0x00ffffffu) | ports << 24;
    if (path.speed == USB_HIGH) ctx[2] |= ((characteristics >> 5) & 3) << 16;
    if (!command(CONFIGURE_EP, (usize)hc->dma->input, id)) return "xHCI hub context configuration failed";

    if (!(characteristics & 2)) for (u32 port = 1; port <= ports; port++)
        if (control(id, 0x23, 3, HUB_PORT_POWER, port, 0)) return "USB hub port power failed";
    usb_delay(max_size(power_ns, 100000000));
    for (u32 port = 1; port <= ports; port++) {
        UsbPath child = path;
        child.route |= port << (path.depth * 4);
        child.depth++;
        u32 state;
        if (!hub_port_status(id, port, &state)) return "USB hub port status failed";
        if (!(state & HUB_PORT_CONNECTION)) continue;
        if ((state & (1u << HUB_C_PORT_CONNECTION)) && control(id, 0x23, 1, HUB_C_PORT_CONNECTION, port, 0))
            return "USB hub port change acknowledgement failed";
        if (control(id, 0x23, 3, HUB_RESET, port, 0)) return "USB hub port reset failed";
        u64 start = clock_ns();
        for (;;) {
            if (!hub_port_status(id, port, &state)) return "USB hub reset status failed";
            if (!(state & HUB_PORT_CONNECTION) || (state & (1u << HUB_C_PORT_RESET))) break;
            if (clock_ns() - start >= 250000000) break;
            usb_delay(10000000);
        }
        if (!(state & HUB_PORT_CONNECTION)) continue;
        if (!(state & (1u << HUB_C_PORT_RESET))) {
            scan_failure(child, "USB hub port reset timed out");
            continue;
        }
        if (control(id, 0x23, 1, HUB_C_PORT_RESET, port, 0)) return "USB hub reset acknowledgement failed";
        if ((state & (HUB_PORT_ENABLED | HUB_PORT_RESETTING)) != HUB_PORT_ENABLED) {
            scan_failure(child, "USB hub port did not enable");
            continue;
        }
        usb_delay(10000000);
        child.speed = state & HUB_PORT_LOW_SPEED ? USB_LOW :
                      state & HUB_PORT_HIGH_SPEED ? USB_HIGH : USB_FULL;
        if (path.speed == USB_HIGH) {
            child.tt_slot = id;
            child.tt_port = port;
            child.multi_tt = multi;
        }
        const char *failure = probe_device(child, slots);
        if (failure || scan_complete()) return failure;
    }
    return 0;
}

static const char *probe_slot(UsbPath path, u32 slots, u32 id, u32 speed_id) {
    Device *dev = &hc->dma->devices[id - 1];
    Ring *ep0 = &hc->control_rings[id - 1];
    *ep0 = (Ring){.trb = dev->control, .cycle = 1};
    hc->dma->dcbaa[id] = (usize)dev->context;
    clear_context(hc->dma->input, sizeof hc->dma->input);
    hc->dma->input[1] = 3;
    hc->dma->input[hc->context_words] = path.route | speed_id << 20 | 1u << 27;
    hc->dma->input[hc->context_words + 1] = path.root << 16;
    // Low/full-speed descendants use the nearest high-speed hub's translator.
    if (path.speed < USB_HIGH) {
        hc->dma->input[hc->context_words + 2] = path.tt_slot | path.tt_port << 8;
        if (path.multi_tt) hc->dma->input[hc->context_words] |= 1u << 25;
    }
    u32 initial = path.speed == USB_SUPER ? 512 : path.speed == USB_HIGH ? 64 : 8;
    endpoint_context(hc->dma->input + 2 * hc->context_words, ep0, 4, initial, 0);
    if (!command(ADDRESS_DEVICE, (usize)hc->dma->input, id)) return "USB address device failed";
    if (control(id, 0x80, 6, 0x100, 0, 18) || hc->dma->descriptors[0] != 18 || hc->dma->descriptors[1] != 1)
        return "USB device descriptor failed";
    u32 device_class = hc->dma->descriptors[4], protocol = hc->dma->descriptors[6], packet = hc->dma->descriptors[7];
    BootUsbInfo info = {
        .route = path.route, .port = (u8)path.root, .speed = (u8)path.speed,
        .vendor = (u16)(hc->dma->descriptors[8] | (u16)hc->dma->descriptors[9] << 8),
        .product = (u16)(hc->dma->descriptors[10] | (u16)hc->dma->descriptors[11] << 8),
        .bus = hc->pci->bus, .slot = hc->pci->slot, .function = hc->pci->function,
    };
    if (path.speed == USB_SUPER) {
        if (packet != 9) return "invalid SuperSpeed control endpoint packet size";
        packet = 512;
    }
    if ((packet != 8 && packet != 16 && packet != 32 && packet != 64 && packet != 512) ||
        (path.speed != USB_FULL && packet != initial)) return "USB control endpoint packet size unsupported";
    if (packet != initial) {
        hc->dma->input[1] = 2;
        hc->dma->input[2 * hc->context_words + 1] = 3u << 1 | 4u << 3 | packet << 16;
        if (!command(EVALUATE_CONTEXT, (usize)hc->dma->input, id)) return "USB control context update failed";
    }
    if (control(id, 0x80, 6, 0x200, 0, 9) || hc->dma->descriptors[0] != 9 || hc->dma->descriptors[1] != 2 || !hc->dma->descriptors[5])
        return "USB configuration descriptor failed";
    u32 len = (u32)hc->dma->descriptors[2] | (u32)hc->dma->descriptors[3] << 8;
    if (device_class == USB_HUB && path.speed != USB_SUPER)
        return scan_hub(id, path, slots, hc->dma->descriptors[5], protocol, len);
#ifdef UEFI_RTL815X_TEST
    if (path.speed >= USB_HIGH && realtek_product(info)) {
        u32 adapter = info.product == RTL8153_PRODUCT;
        if (!rtl[adapter].slot) {
            if (len >= 9 && len <= MAX_DESCRIPTOR && configure_realtek(id, path.speed, len, adapter)) {
                rtl[adapter].slot = id;
                return 0;
            }
            return "USB Realtek: vendor configuration or bulk endpoints unavailable";
        }
        return 0;
    }
#endif
    if (path.speed != USB_SUPER && !scan_complete() && configure_hid(id, info, len) == PROBE_ERROR)
        return "USB boot HID descriptor or setup failed";
    return 0;
}

static void scan_failure(UsbPath path, const char *reason) {
    serial_text("kernel: USB root ");
    console_hex(path.root, 2);
    serial_text(" route 0x");
    console_hex(path.route, 5);
    serial_text(": ");
    serial_text(reason);
    console_byte('\n');
}

static const char *probe_device(UsbPath path, u32 slots) {
    u32 speed_id = 0;
#ifdef UEFI_RTL815X_TEST
    if (path.speed == USB_SUPER) speed_id = usb3_speed_id[path.root];
    else
#endif
    speed_id = hc->usb2_speed_ids[path.root][path.speed];
    if (!speed_id) {
        scan_failure(path, "unsupported USB speed in xHCI protocol table");
        return 0;
    }
    if (++hc->probes > MAX_PROBES) {
        hc->scan_fatal = true;
        return "USB device scan limit exceeded";
    }
    u32 id = command_slot(ENABLE_SLOT, 0, 0);
    if (!id || id > slots) {
        hc->scan_fatal = true;
        return "enable USB slot failed";
    }
    u32 key = hc->keyboard.slot, mouse = hc->mouse.slot;
#ifdef UEFI_RTL815X_TEST
    u32 rtl2 = rtl[0].slot, rtl3 = rtl[1].slot;
#endif
    const char *failure = probe_slot(path, slots, id, speed_id);
    if (hc->scan_fatal) return failure;
    // A discovered child owns this slot or needs it as its parent hub.
    bool keep = hc->keyboard.slot != key || hc->mouse.slot != mouse;
#ifdef UEFI_RTL815X_TEST
    keep |= rtl[0].slot != rtl2 || rtl[1].slot != rtl3;
#endif
    if (failure) scan_failure(path, failure);
    if (keep) return 0;
    if (!command(DISABLE_SLOT, 0, id)) {
        hc->scan_fatal = true;
        return "disable unused USB slot failed";
    }
    // Nothing may reuse the slot's DMA buffers until Disable Slot completes.
    hc->dma->dcbaa[id] = 0;
    clear_context(&hc->dma->devices[id - 1], sizeof(Device));
    return 0;
}

static const char *scan_keyboards(u32 ports, u32 slots, bool serial_only) {
    for (u32 port = 1; port <= ports; port++) {
        if (!hc->usb2_speed_ids[port][0]) continue;
        usize port_reg = 0x400 + (port - 1) * 16;
        if (!(get(hc->op, port_reg) & 1)) continue;
        u64 started = boot_stamp_now();
        put(hc->op, port_reg, PORT_POWER | (1 << 4) | PORT_CHANGE);
        UsbPath path = {.root = port};
        if (!wait_bits(hc->op, port_reg, 0x13, 3, 1000000000)) {
            scan_failure(path, "USB root port reset timed out");
            continue;
        }
        u32 id = get(hc->op, port_reg) >> 10 & 15, speed = USB_FULL;
        while (speed <= USB_HIGH && hc->usb2_speed_ids[port][speed] != id) speed++;
        if (!id || speed > USB_HIGH) {
            scan_failure(path, "unrecognized USB 2 root port speed");
            continue;
        }
        put(hc->op, port_reg, PORT_POWER | PORT_CHANGE);
        usb_delay(10000000);
        boot_uefi_add(BOOT_USB_ROOT_RESET_TICKS, started);
        path.speed = speed;
        const char *failure = probe_device(path, slots);
        if (failure || scan_complete()) return failure;
    }
#ifdef UEFI_RTL815X_TEST
    for (u32 port = 1; port <= ports && (!rtl[0].slot || !rtl[1].slot); port++) {
        if (!usb3_speed_id[port]) continue;
        usize reg = 0x400 + (port - 1) * 16;
        u32 state = get(hc->op, reg);
        if (!(state & 1) || (state >> 10 & 15) != usb3_speed_id[port]) continue;
        if (!wait_bits(hc->op, reg, 3, 3, 1000000000)) return "SuperSpeed USB port did not enable";
        const char *failure = probe_device((UsbPath){.root = port, .speed = USB_SUPER}, slots);
        if (failure) return failure;
    }
#endif
    return serial_only || hc->keyboard.slot || hc->mouse.slot ? 0 : "no USB 2 boot input device found";
}

/* The console acknowledges controller events after waking. */
static void xhci_wake(void *context) { (void)context; }

static const char *start_keyboard(const PciDevice *info, u16 pci_cmd, bool *owned, bool serial_only) {
    u32 length = hc->cap[0], hcs = get(hc->cap, 4), hcs2 = get(hc->cap, 8), hcc = get(hc->cap, 16);
    u32 ports = hcs >> 24, slots = (u32)min_size(hcs & 255, MAX_SLOTS);
    u32 db = get(hc->cap, 20) & ~3u, rt = get(hc->cap, 24) & ~31u;
    u32 scratch = ((hcs2 >> 21) & 31u) << 5 | hcs2 >> 27;
    if (length < 0x20 || length % 4 || !ports || !slots ||
        length + 0x400 + ports * 16 > hc->aperture ||
        db < length || db > hc->aperture - (slots + 1) * 4 ||
        rt < length || rt > hc->aperture - 64)
        return "unsupported controller resources";
    if (scratch > MAX_SCRATCHPADS) return "too many xHCI scratchpads";
    if (!discover_usb2((hcc >> 16) * 4, ports)) return "invalid or unsupported xHCI USB 2 protocols";
    hc->op = hc->cap + length;
    hc->intr = hc->cap + rt + 32;
    hc->bells = hc->cap + db;
    hc->context_words = hcc & 4 ? 16 : 8;
    if (!claim_controller((hcc >> 16) * 4)) return "firmware did not release controller";
    *owned = true;
    put(hc->op, 0, 0);
    if (!wait_bits(hc->op, 4, 1, 1, 1000000000)) return "controller halt timed out";
    pci_write16(info, 4, pci_cmd);
    put(hc->op, 0, 2);
    if (!wait_bits(hc->op, 0, 2, 0, 1000000000) || !wait_bits(hc->op, 4, 1 << 11, 0, 1000000000))
        return "controller reset timed out";
    if (!(get(hc->op, 8) & 1)) return "4 KiB controller pages unavailable";
    if (!serial_only && !pci_interrupt_start(info, &hc->irq, true, xhci_wake, 0))
        return "MSI-X and MSI unavailable";
    if (!serial_only)
        serial_text(hc->irq.msix.capability ? "kernel: xHCI MSI-X enabled\n" : "kernel: xHCI MSI enabled\n");

    if (!dma_buffer(hc->dma->command_trbs, sizeof hc->dma->command_trbs, 64) ||
        !dma_buffer(hc->dma->keyboard_trbs, sizeof hc->dma->keyboard_trbs, 64) ||
        !dma_buffer(hc->dma->mouse_trbs, sizeof hc->dma->mouse_trbs, 64) ||
        !dma_buffer(hc->dma->events, sizeof hc->dma->events, 64) || !dma_buffer(&hc->dma->erst, sizeof hc->dma->erst, 64) ||
        !dma_buffer(hc->dma->dcbaa, sizeof hc->dma->dcbaa, 64) || !dma_buffer(hc->dma->input, sizeof hc->dma->input, 64) ||
        !dma_buffer(hc->dma->descriptors, sizeof hc->dma->descriptors, 64) ||
        !dma_buffer(hc->dma->key_report, sizeof hc->dma->key_report, 64) ||
        !dma_buffer(hc->dma->mouse_report, sizeof hc->dma->mouse_report, 64))
        return "invalid DMA buffer layout";
#ifdef UEFI_RTL815X_TEST
    if (!dma_buffer(bulk_buffer, sizeof bulk_buffer, RTL815X_BULK_BYTES))
        return "invalid USB bulk DMA buffer layout";
    for (u32 i = 0; i < 2; i++)
        if (!dma_buffer(bulk_trbs[i], sizeof bulk_trbs[i], 64) ||
            !dma_buffer(rtl_control[i], sizeof rtl_control[i], 64))
            return "invalid Realtek USB ring or control DMA buffer layout";
#endif
#ifdef EMU_RTL8153_NET
    for (u32 i = 0; i < RX_COUNT; i++)
        if (!dma_buffer(rx_buffer[i], sizeof rx_buffer[i], RTL815X_BULK_BYTES)) return "invalid RTL8153 RX DMA buffer";
#endif
    for (u32 i = 0; i < slots; i++)
        if (!dma_buffer(hc->dma->devices[i].control, sizeof hc->dma->devices[i].control, 64) ||
            !dma_buffer(hc->dma->devices[i].context, sizeof hc->dma->devices[i].context, 64))
            return "invalid USB slot DMA layout";
    if (scratch) {
        if (!dma_buffer(hc->dma->scratchpad_table, sizeof hc->dma->scratchpad_table, 64)) return "invalid scratchpad table";
        for (u32 i = 0; i < scratch; i++) {
            if (!dma_buffer(hc->dma->scratchpads[i], sizeof hc->dma->scratchpads[i], 4096)) return "invalid xHCI scratchpad page";
            hc->dma->scratchpad_table[i] = (usize)hc->dma->scratchpads[i];
        }
        hc->dma->dcbaa[0] = (usize)hc->dma->scratchpad_table;
    }
    hc->commands = (Ring){.trb = hc->dma->command_trbs, .cycle = 1};
    hc->keyboard.ring = (Ring){.trb = hc->dma->keyboard_trbs, .cycle = 1};
    hc->mouse.ring = (Ring){.trb = hc->dma->mouse_trbs, .cycle = 1};
    hc->dma->erst = (Erst){(usize)hc->dma->events, RING_SIZE, 0};
    /* The controller may fetch the segment table as soon as ERSTBA is written. */
    pci_write16(info, 4, (u16)(pci_cmd | 4));
    put64(hc->op, 0x30, (usize)hc->dma->dcbaa);
    put64(hc->op, 0x18, (usize)hc->commands.trb | 1);
    put(hc->op, 0x38, slots);
    put(hc->intr, ERSTSZ, 1);
    put64(hc->intr, ERDP, (usize)hc->dma->events);
    put64(hc->intr, ERSTBA, (usize)&hc->dma->erst);
    put(hc->op, 0, 1);
    if (!wait_bits(hc->op, 4, 1, 0, 1000000000)) return "controller start timed out";
    bool powered = false;
    for (u32 port = 1; port <= ports; port++) {
        usize reg = 0x400 + (port - 1) * 16;
        bool supported = hc->usb2_speed_ids[port][0] != 0;
#ifdef UEFI_RTL815X_TEST
        supported |= usb3_speed_id[port] != 0;
#endif
        if (supported && !(get(hc->op, reg) & PORT_POWER)) {
            put(hc->op, reg, PORT_POWER);
            powered = true;
        }
    }
    if (powered) usb_delay(100000000);

    boot_uefi_mark(BOOT_USB_CONTROLLER_READY);
    const char *failure = scan_keyboards(ports, slots, serial_only);
    if (failure) return failure;
#ifdef EMU_RTL8153_NET
    return run_realtek_net();
#else
#ifdef UEFI_RTL815X_TEST
    // Finish the polled USB cable test before posting the first keyboard transfer.
    if (!run_realtek_test()) return "could not disable Realtek USB slot";
#endif
    if (serial_only) return 0;
    acknowledge_events(true);
    put(hc->op, 0, 5);
    if (hc->keyboard.slot) {
        key_host = hc;
        arm_report(&hc->keyboard, hc->dma->key_report);
    }
    if (hc->mouse.slot) {
        mouse_host = hc;
        arm_report(&hc->mouse, hc->dma->mouse_report);
    }
    return 0;
#endif
}

static void stop_host(void) {
    if (!hc->pci) return;
    if (key_host == hc) key_host = 0;
    if (mouse_host == hc) mouse_host = 0;
#ifdef EMU_RTL8153_NET
    rx_interrupts = false;
#endif
    put(hc->op, 0, 0);
    put(hc->intr, IMAN, 1);
    pci_interrupt_stop(hc->pci, &hc->irq);
    pci_write16(hc->pci, 4, hc->stopped_command);
    if (!wait_bits(hc->op, 4, 1, 1, 1000000000) || (pci_read32(hc->pci, 4) & 4))
        serial_text("kernel: USB controller stop could not be confirmed; DMA buffers retained\n");
    hc->pci = 0;
}

static const char *start(const PciDevice *info, volatile void *bar, usize size, bool serial_only) {
    hc->cap = bar;
    hc->aperture = size;
    u16 original = (u16)pci_read32(info, 4);
    u16 command = (u16)((original & ~4u) | 0x402u);
#ifdef EMU_RTL8153_NET
    command &= (u16)~0x400u;
#endif
    bool owned = false;
    hc->pci = info;
    hc->stopped_command = (u16)(command | 0x400u);
    if (!(original & 2)) pci_write16(info, 4, (u16)(original | 2u));
    const char *failure = start_keyboard(info, command, &owned, serial_only);
    if (owned) {
        if (failure
#ifndef EMU_RTL8153_NET
            || serial_only
#endif
        ) stop_host();
    } else {
        if (!(original & 2)) pci_write16(info, 4, original);
        hc->pci = 0;
    }
    return failure;
}

const char *xhci_input_start(u32 index, const PciDevice *info, volatile void *bar, usize size) {
    if (index >= XHCI_CONTROLLERS || !hosts[index].dma) return "no controller DMA buffers";
    hc = &hosts[index];
    return start(info, bar, size, false);
}

#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
const char *xhci_emu_test(const PciDevice *info, volatile void *bar, usize size) {
    return start(info, bar, size, true);
}
#endif

void xhci_keyboard_stop(void) {
    for (u32 i = 0; i < XHCI_CONTROLLERS; i++) {
        hc = &hosts[i];
        stop_host();
    }
    hc = &hosts[0];
}

static u8 ascii(u8 key, u8 modifiers) {
    bool shift = (modifiers & 0x22) != 0, ctrl = (modifiers & 0x11) != 0;
    if (key >= 4 && key <= 29) {
        if (ctrl) {
            u8 byte = (u8)(key - 3);
            return byte == 1 || byte == 3 || byte == 4 || byte == 5 || byte == 11 || byte == 21 ? byte : 0;
        }
        return (u8)((shift != caps_lock ? 'A' : 'a') + key - 4);
    }
    static const char plain[] = "1234567890\n\0\b\t -=[]\\\0;'`,./";
    static const char upper[] = "!@#$%^&*()\n\0\b\t _+{}|\0:\"~<>?";
    _Static_assert(sizeof plain == sizeof upper, "keyboard layouts agree");
    if (key >= 30 && (usize)(key - 30) < sizeof plain - 1)
        return (u8)(shift ? upper[key - 30] : plain[key - 30]);
    return 0;
}

static void queue_key(u8 key, u8 modifiers) {
    const char *sequence;
    switch (key) {
    case 74: sequence = "\x1b[H"; break;
    case 76: sequence = "\x1b[3~"; break;
    case 77: sequence = "\x1b[F"; break;
    case 79: sequence = "\x1b[C"; break;
    case 80: sequence = "\x1b[D"; break;
    case 81: sequence = "\x1b[B"; break;
    case 82: sequence = "\x1b[A"; break;
    default: {
        u8 byte = ascii(key, modifiers);
        if (byte && write_at - read_at < sizeof keys) keys[write_at++ % sizeof keys] = byte;
        return;
    }
    }
    usize len = 0;
    while (sequence[len]) len++;
    if (len <= sizeof keys - (write_at - read_at))
        for (usize i = 0; i < len; i++) keys[write_at++ % sizeof keys] = (u8)sequence[i];
}

static void decode_report(const u8 *report) {
    for (usize i = 2; i < 8; i++)
        if (report[i] && report[i] < 4) return; /* Rollover is not a release. */
    for (usize i = 2; i < 8; i++) {
        u8 key = report[i];
        bool held = false;
        for (usize j = 0; j < sizeof previous; j++) if (previous[j] == key) held = true;
        if (!key || held) continue;
        if (key == 57) { caps_lock = !caps_lock; continue; }
        queue_key(key, report[0]);
    }
    for (usize i = 0; i < sizeof previous; i++) previous[i] = report[i + 2];
}

static bool report_for(HidInput *hid, Trb event) {
    return hid->slot && event.ptr == hid->pending && (event.control >> 24) == hid->slot &&
           (event.control >> 16 & 31) == hid->endpoint;
}

static void poll_input(void) {
    Trb event;
    bool consumed = false;
    for (u32 n = 0; n < RING_SIZE && next_event(&event); n++) {
        consumed = true;
        if ((event.control >> 10 & 63) != TRANSFER_EVENT) continue;
        u32 code = event.status >> 24, rest = event.status & 0xffffffu;
        bool ok = code == 1 || code == 13;
        if (key_host == hc && report_for(&hc->keyboard, event)) {
            if (!ok) {
                key_host = 0;
                serial_text("kernel: USB keyboard transfer failed\n");
                continue;
            }
            if (!rest) decode_report(hc->dma->key_report);
            arm_report(&hc->keyboard, hc->dma->key_report);
        } else if (mouse_host == hc && report_for(&hc->mouse, event)) {
            if (!ok) {
                mouse_host = 0;
                serial_text("kernel: USB mouse transfer failed\n");
                continue;
            }
            if (rest <= hc->mouse.bytes - 3) {
                const u8 *report = hc->dma->mouse_report;
                mouse_buttons = report[0] & 7;
                mouse_x += (signed char)report[1];
                mouse_y += (signed char)report[2];
                mouse_reports++;
            }
            arm_report(&hc->mouse, hc->dma->mouse_report);
        }
    }
    if (consumed) acknowledge_events(key_host == hc || mouse_host == hc);
}

static void poll_hosts(void) {
    Xhci *polled = key_host;
    if (polled) { hc = polled; poll_input(); }
    if (mouse_host && mouse_host != polled) { hc = mouse_host; poll_input(); }
    hc = &hosts[0];
}

int xhci_keyboard_read(void) {
    poll_hosts();
    return read_at != write_at ? keys[read_at++ % sizeof keys] : -1;
}

void xhci_input_info(BootUsbInput *out) {
    poll_hosts();
    *out = (BootUsbInput){
        .keyboard = key_host ? key_host->keyboard.info : (BootUsbInfo){0},
        .mouse = mouse_host ? mouse_host->mouse.info : (BootUsbInfo){0},
        .mouse_reports = mouse_reports, .mouse_x = mouse_x, .mouse_y = mouse_y,
        .mouse_buttons = mouse_buttons,
    };
}

bool xhci_claims(u8 bus, u8 slot, u8 function) {
    for (u32 i = 0; i < XHCI_CONTROLLERS; i++) {
        const PciDevice *dev = hosts[i].pci;
        if (dev && dev->bus == bus && dev->slot == slot && dev->function == function) return true;
    }
    return false;
}
