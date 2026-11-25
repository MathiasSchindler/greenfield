#include "xhci.h"
#include "kernel.h"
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
} UsbPath;
_Static_assert(sizeof(Trb) == 16 && sizeof(Erst) == 16, "xHCI DMA layout");

/* These buffers are supervisor-only, physically contiguous and identity mapped. */
#ifdef UEFI_AMDVI
#define USB_DMA __attribute__((section(".dma.xhci")))
#else
#define USB_DMA
#endif
static USB_DMA _Alignas(4096) Trb command_trbs[RING_SIZE], keyboard_trbs[RING_SIZE], events[RING_SIZE];
static USB_DMA Device devices[MAX_SLOTS];
static USB_DMA _Alignas(64) Erst erst;
static USB_DMA _Alignas(64) u64 dcbaa[MAX_SLOTS + 1];
static USB_DMA _Alignas(64) u64 scratchpad_table[MAX_SCRATCHPADS];
static USB_DMA _Alignas(4096) u8 scratchpads[MAX_SCRATCHPADS][4096];
static USB_DMA _Alignas(4096) u32 input[33 * 16];
static USB_DMA _Alignas(64) u8 descriptors[MAX_DESCRIPTOR], report[8];
static Ring commands, keyboard, control_rings[MAX_SLOTS];
static volatile u8 *cap, *op, *intr, *bells;
static const PciDevice *controller;
static u16 stopped_command;
static usize aperture;
static u8 usb2_speed_ids[256][4];
static u32 event_at, event_cycle = 1, context_words, keyboard_slot, endpoint, probes;
static u64 pending_report;
static bool ready, caps_lock;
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

static bool dma_buffer(const void *buffer, usize size, usize align) {
    extern const u8 __bss_start[], __bss_end[];
    usize start = (usize)buffer, end = (usize)__bss_end;
    return start >= (usize)__bss_start && start < end && size <= end - start &&
           start % align == 0 && end <= 0x100000000ull &&
           size <= 65536 - start % 65536;
}

static bool msi_program(const PciDevice *info, u32 apic_id, u8 vector) {
    if (!(pci_read32(info, 4) & (1u << 20)) || apic_id > 255) return false;
    u32 offset = pci_read32(info, 0x34) & 0xfcu, msi = 0, msix = 0;
    for (u32 n = 0; n < 48 && offset >= 0x40; n++) {
        u32 value = pci_read32(info, offset);
        if ((value & 255) == 5) msi = offset;
        if ((value & 255) == 0x11) msix = offset;
        offset = (value >> 8) & 0xfcu;
    }
    if (offset || !msi) return false;
    u16 cfg = (u16)(pci_read32(info, msi) >> 16);
    bool wide = (cfg & 0x80) != 0, maskable = (cfg & 0x100) != 0;
    u32 mask = wide ? 16 : 12;
    if (msi + (maskable ? mask : wide ? 12u : 8u) > 0xfc) return false;
    if (msix) pci_write16(info, msix + 2, (u16)((pci_read32(info, msix) >> 16) & 0x7fffu));
    pci_write16(info, msi + 2, (u16)(cfg & ~0x71u));
    pci_write32(info, msi + 4, 0xfee00000u | apic_id << 12);
    if (wide) pci_write32(info, msi + 8, 0);
    pci_write16(info, msi + (wide ? 12 : 8), vector);
    if (maskable) pci_write32(info, msi + mask, pci_read32(info, msi + mask) & ~1u);
    pci_write16(info, msi + 2, (u16)((cfg & ~0x70u) | 1));
    return true;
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
        if (offset > aperture - 8) return false;
        u32 value = get(cap, offset);
        if ((value & 255) == 1) {
            put(cap, offset, value | (1u << 24));
            if (!wait_bits(cap, offset, 1u << 16, 0, 1000000000)) return false;
            put(cap, offset + 4, 0);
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
        if (offset > aperture - 4) return false;
        u32 value = get(cap, offset);
        if ((value & 255) == 2 && value >> 24 == 2) {
            if (offset > aperture - 16 || get(cap, offset + 4) != 0x20425355u) return false;
            u32 desc = get(cap, offset + 8);
            u32 first = desc & 255, count = desc >> 8 & 255, speeds = desc >> 28;
            if (!first || !count || first + count - 1 > ports ||
                offset + 16 + speeds * 4 > aperture) return false;
            u8 ids[4] = {0, USB_FULL, USB_LOW, USB_HIGH};
            if (speeds) {
                for (u32 i = 1; i < 4; i++) ids[i] = 0;
                for (u32 i = 0; i < speeds; i++) {
                    u32 psi = get(cap, offset + 16 + i * 4), id = psi & 15;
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
                if (usb2_speed_ids[port][0]) return false;
                usb2_speed_ids[port][0] = 1;
                for (u32 speed = 1; speed < 4; speed++) usb2_speed_ids[port][speed] = ids[speed];
            }
            found = true;
        }
#ifdef UEFI_RTL815X_TEST
        if ((value & 255) == 2 && value >> 24 == 3) {
            if (offset > aperture - 16 || get(cap, offset + 4) != 0x20425355u) return false;
            u32 desc = get(cap, offset + 8);
            u32 first = desc & 255, count = desc >> 8 & 255, speeds = desc >> 28;
            if (!first || !count || first + count - 1 > ports ||
                offset + 16 + speeds * 4 > aperture) return false;
            u8 id = speeds ? 0 : USB_SUPER;
            for (u32 i = 0; i < speeds; i++) {
                u32 psi = get(cap, offset + 16 + i * 4);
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
    Trb *entry = &events[event_at];
    u32 control = load_acquire(&entry->control);
    if ((control & TRB_CYCLE) != event_cycle) return false;
    *event = (Trb){entry->ptr, entry->status, control};
    if (++event_at == RING_SIZE) {
        event_at = 0;
        event_cycle ^= 1;
    }
    return true;
}

static void acknowledge_events(bool enabled) {
#ifdef EMU_RTL8153_NET
    enabled |= rx_interrupts;
#endif
    put(op, 4, 1 << 3);
    put(intr, IMAN, enabled ? 3 : 1);
    put64(intr, ERDP, (usize)&events[event_at] | 8);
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
    Trb *trb = push(&commands, address, 0, kind << 10 | id << 24), event;
    put(bells, 0, 0);
    return wait_event(COMMAND_EVENT, trb, &event) && (event.status >> 24) == 1 ?
        event.control >> 24 : 0;
}

static bool command(u32 kind, u64 address, u32 id) {
    return id && command_slot(kind, address, id) == id;
}

static int control(u32 id, u8 request_type, u8 request, u32 value, u32 index, u32 length) {
    u64 packet = request_type | (u64)request << 8 | (u64)value << 16 |
                 (u64)index << 32 | (u64)length << 48;
    Ring *ep0 = &control_rings[id - 1];
    push(ep0, packet, 8, SETUP << 10 | IDT | (length ? 3u << 16 : 0));
    if (length) push(ep0, (usize)descriptors, length, DATA << 10 | DIR_IN);
    Trb *status = push(ep0, 0, 0, STATUS << 10 | IOC | (length ? 0 : DIR_IN)), event;
    put(bells, id * 4, 1);
    if (!wait_event(TRANSFER_EVENT, status, &event) || (event.status >> 24) != 1) return -1;
    return 0;
}

static void endpoint_context(u32 *ctx, Ring *ring, u32 type, u32 packet, u32 interval) {
    ctx[0] = interval << 16;
    ctx[1] = 3u << 1 | type << 3 | packet << 16;
    ctx[2] = (u32)(usize)ring->trb | 1;
    ctx[3] = 0;
    ctx[4] = type == 4 ? 8 : type == 2 || type == 6 ? packet : packet | packet << 16;
}

static BootUsbInfo keyboard_info;

bool xhci_keyboard_info(BootUsbInfo *out) {
    if (!ready) return false;
    *out = keyboard_info;
    return true;
}

typedef enum KeyboardProbe { PROBE_ERROR, PROBE_SKIP, PROBE_READY } KeyboardProbe;

static void copy_slot_context(u32 id) {
    u32 *context = input + context_words;
    for (u32 i = 0; i < 3; i++) context[i] = devices[id - 1].context[i];
    context[3] = 0;
}

static KeyboardProbe configure_keyboard(u32 id, BootUsbInfo info, u32 len) {
    if (len < 9 || len > MAX_DESCRIPTOR || control(id, 0x80, 6, 0x200, 0, len) ||
        descriptors[0] != 9 || descriptors[1] != 2 || !descriptors[5]) return PROBE_ERROR;
    u32 config = descriptors[5], iface = 0, interval = 0, packet = 0, speed = info.speed, ep = 0;
    bool boot_interface = false;
    for (u32 at = 9; at < len;) {
        const u8 *p = descriptors + at;
        if (len - at < 2 || p[0] < 2 || p[0] > len - at) return PROBE_ERROR;
        if (p[1] == 4) {
            boot_interface = p[0] >= 9 && !p[3] && p[5] == 3 && p[6] == 1 && p[7] == 1;
            if (boot_interface) {
                iface = p[2];
                info.interface_class = p[5];
                info.subclass = p[6];
                info.protocol = p[7];
            }
        }
        if (boot_interface && p[1] == 5 && p[0] >= 7 && (p[2] & 0xf0) == 0x80 &&
            (p[2] & 15) && (p[3] & 3) == 3) {
            packet = p[4] | (u32)p[5] << 8;
            if (packet < 8 || packet > (speed == USB_LOW ? 8u : speed == USB_FULL ? 64u : 1024u) ||
                !p[6] || (speed == USB_HIGH && p[6] > 16)) return PROBE_ERROR;
            ep = 2u * (p[2] & 15) + 1;
            interval = speed == USB_HIGH ? (u32)p[6] - 1 : 3 + (31u - (u32)__builtin_clz((u32)p[6]));
            break;
        }
        at += p[0];
    }
    if (!ep) return PROBE_SKIP;
    input[1] = 1u | 1u << ep;
    copy_slot_context(id);
    u32 *context = input + context_words;
    context[0] = (context[0] & 0x07ffffffu) | ep << 27;
    endpoint_context(input + (ep + 1) * context_words, &keyboard, 7, packet, interval);
    if (!command(CONFIGURE_EP, (usize)input, id) || control(id, 0, 9, config, 0, 0) ||
        control(id, 0x21, 11, 0, iface, 0)) return PROBE_ERROR;
    keyboard_slot = id;
    endpoint = ep;
    keyboard_info = info;
    return PROBE_READY;
}

static void arm_report(void) {
    pending_report = (usize)push(&keyboard, (usize)report, sizeof report, NORMAL << 10 | IOC | 4);
    put(bells, keyboard_slot * 4, endpoint);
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
    Ring *ep0 = &control_rings[id - 1];
    Trb *setup = push(ep0, packet, 8, SETUP << 10 | IDT | (in ? 3u : 2u) << 16);
    Trb *payload = push(ep0, (usize)buffer, length, DATA << 10 | ISP | (in ? DIR_IN : 0));
    Trb *status = push(ep0, 0, 0, STATUS << 10 | IOC | (in ? 0 : DIR_IN));
    put(bells, id * 4, 1);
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
    put(bells, id * 4, nic->endpoint[in]);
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
    put(bells, id * 4, rtl[1].endpoint[1]);
}

bool xhci_rtl8153_rx_start(u32 id) {
    if (!id || id != rtl[1].slot || rx_interrupts) return false;
    rx_interrupts = true;
    acknowledge_events(true);
    put(op, 0, 5);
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
    if (rx_interrupts) put(intr, IMAN, 3);
}
#endif

static bool configure_realtek(u32 id, u32 speed, u32 len, u32 adapter) {
    if (!control(id, 0x80, 6, 0x200, 0, len) && descriptors[0] == 9 && descriptors[1] == 2 &&
        (descriptors[2] | (u32)descriptors[3] << 8) == len && descriptors[5] == 1) {
        u32 ep[2] = {0}, packet[2] = {0}, burst[2] = {0};
        bool vendor = false;
        for (u32 pos = 9; pos < len;) {
            const u8 *p = descriptors + pos;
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
        clear_context(input, sizeof input);
        input[1] = 1u | 1u << ep[0] | 1u << ep[1];
        copy_slot_context(id);
        input[context_words] = (input[context_words] & 0x07ffffffu) |
                               (u32)max_size(ep[0], ep[1]) << 27;
        for (u32 i = 0; i < 2; i++) {
            clear_context(bulk_trbs[adapter][i], sizeof bulk_trbs[adapter][i]);
            rtl[adapter].rings[i] = (Ring){.trb = bulk_trbs[adapter][i], .cycle = 1};
            rtl[adapter].endpoint[i] = ep[i];
            u32 *ctx = input + (ep[i] + 1) * context_words;
            endpoint_context(ctx, &rtl[adapter].rings[i], i ? 6 : 2, packet[i], 0);
            ctx[1] |= burst[i] << 8;
        }
        return command(CONFIGURE_EP, (usize)input, id) && !control(id, 0, 9, 1, 0, 0);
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
    net_select_rtl8153();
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
            dcbaa[slot] = 0;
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
    return keyboard_slot && rtl[0].slot && rtl[1].slot;
#else
    return keyboard_slot != 0;
#endif
}

static void usb_delay(u64 ns) {
    u64 start = clock_ns();
    while (clock_ns() - start < ns) cpu_relax();
}

static bool hub_port_status(u32 id, u32 port, u32 *state) {
    if (control(id, 0xa3, 0, 0, port, 4)) return false;
    *state = (u32)descriptors[0] | (u32)descriptors[1] << 8 |
        (u32)descriptors[2] << 16 | (u32)descriptors[3] << 24;
    return true;
}

static const char *scan_hub(u32 id, UsbPath path, u32 slots, u32 config, u32 protocol) {
    if (path.depth >= MAX_HUB_DEPTH) return "USB hub route exceeds five downstream tiers";
    if (path.speed != USB_FULL && (path.speed != USB_HIGH || protocol != 1))
        return "unsupported USB hub speed or transaction translator";
    if (control(id, 0, 9, config, 0, 0) || control(id, 0xa0, 6, 0x2900, 0, 7))
        return "USB hub descriptor or configuration failed";
    u32 ports = descriptors[2], characteristics = (u32)descriptors[3] | (u32)descriptors[4] << 8;
    if (descriptors[1] != 0x29 || !ports || ports > 15 ||
        descriptors[0] < 7 + 2 * ((ports + 8) / 8))
        return "invalid or unsupported USB hub descriptor";
    u64 power_ns = (u64)descriptors[5] * 2000000;
    clear_context(input, sizeof input);
    input[1] = 1;
    copy_slot_context(id);
    u32 *ctx = input + context_words;
    ctx[0] |= 1u << 26;
    ctx[1] = (ctx[1] & 0x00ffffffu) | ports << 24;
    if (path.speed == USB_HIGH) ctx[2] |= ((characteristics >> 5) & 3) << 16;
    if (!command(CONFIGURE_EP, (usize)input, id)) return "xHCI hub context configuration failed";

    if (!(characteristics & 2)) for (u32 port = 1; port <= ports; port++)
        if (control(id, 0x23, 3, HUB_PORT_POWER, port, 0)) return "USB hub port power failed";
    usb_delay(max_size(power_ns, 100000000));
    for (u32 port = 1; port <= ports; port++) {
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
            if (clock_ns() - start >= 250000000) return "USB hub port reset timed out";
            usb_delay(10000000);
        }
        if (!(state & HUB_PORT_CONNECTION)) continue;
        if ((state & (HUB_PORT_ENABLED | HUB_PORT_RESETTING)) != HUB_PORT_ENABLED ||
            control(id, 0x23, 1, HUB_C_PORT_RESET, port, 0)) return "USB hub port did not enable";
        usb_delay(10000000);
        UsbPath child = path;
        child.route |= port << (path.depth * 4);
        child.depth++;
        child.speed = state & HUB_PORT_LOW_SPEED ? USB_LOW :
                      state & HUB_PORT_HIGH_SPEED ? USB_HIGH : USB_FULL;
        if (path.speed == USB_HIGH) {
            child.tt_slot = id;
            child.tt_port = port;
        }
        const char *failure = probe_device(child, slots);
        if (failure || scan_complete()) return failure;
    }
    return 0;
}

static const char *probe_device(UsbPath path, u32 slots) {
    u32 speed_id = 0;
#ifdef UEFI_RTL815X_TEST
    if (path.speed == USB_SUPER) speed_id = usb3_speed_id[path.root];
    else
#endif
    speed_id = usb2_speed_ids[path.root][path.speed];
    if (!speed_id) return "unsupported USB 2 speed in xHCI protocol table";
    if (++probes > MAX_PROBES) return "USB device scan limit exceeded";
    u32 id = command_slot(ENABLE_SLOT, 0, 0);
    if (!id || id > slots) return "enable USB slot failed";
    Device *dev = &devices[id - 1];
    Ring *ep0 = &control_rings[id - 1];
    *ep0 = (Ring){.trb = dev->control, .cycle = 1};
    dcbaa[id] = (usize)dev->context;
    clear_context(input, sizeof input);
    input[1] = 3;
    input[context_words] = path.route | speed_id << 20 | 1u << 27;
    input[context_words + 1] = path.root << 16;
    // Low/full-speed descendants use the nearest high-speed hub's translator.
    if (path.speed < USB_HIGH) input[context_words + 2] = path.tt_slot | path.tt_port << 8;
    u32 initial = path.speed == USB_SUPER ? 512 : path.speed == USB_HIGH ? 64 : 8;
    endpoint_context(input + 2 * context_words, ep0, 4, initial, 0);
    if (!command(ADDRESS_DEVICE, (usize)input, id)) return "USB address device failed";
    if (control(id, 0x80, 6, 0x100, 0, 18) || descriptors[0] != 18 || descriptors[1] != 1)
        return "USB device descriptor failed";
    u32 device_class = descriptors[4], protocol = descriptors[6], packet = descriptors[7];
    BootUsbInfo info = {
        .route = path.route, .port = (u8)path.root, .speed = (u8)path.speed,
        .vendor = (u16)(descriptors[8] | (u16)descriptors[9] << 8),
        .product = (u16)(descriptors[10] | (u16)descriptors[11] << 8),
    };
    if (path.speed == USB_SUPER) {
        if (packet != 9) return "invalid SuperSpeed control endpoint packet size";
        packet = 512;
    }
    if ((packet != 8 && packet != 16 && packet != 32 && packet != 64 && packet != 512) ||
        (path.speed != USB_FULL && packet != initial)) return "USB control endpoint packet size unsupported";
    if (packet != initial) {
        input[1] = 2;
        input[2 * context_words + 1] = 3u << 1 | 4u << 3 | packet << 16;
        if (!command(EVALUATE_CONTEXT, (usize)input, id)) return "USB control context update failed";
    }
    if (control(id, 0x80, 6, 0x200, 0, 9) || descriptors[0] != 9 || descriptors[1] != 2 || !descriptors[5])
        return "USB configuration descriptor failed";
    if (device_class == USB_HUB && path.speed != USB_SUPER) {
        u32 previous_keyboard = keyboard_slot;
#ifdef UEFI_RTL815X_TEST
        u32 previous_8152 = rtl[0].slot, previous_8153 = rtl[1].slot;
#endif
        const char *failure = scan_hub(id, path, slots, descriptors[5], protocol);
        if (failure || keyboard_slot != previous_keyboard) return failure;
#ifdef UEFI_RTL815X_TEST
        if (rtl[0].slot != previous_8152 || rtl[1].slot != previous_8153) return 0;
#endif
    } else {
        u32 len = (u32)descriptors[2] | (u32)descriptors[3] << 8;
#ifdef UEFI_RTL815X_TEST
        if (path.speed >= USB_HIGH && realtek_product(info)) {
            u32 adapter = info.product == RTL8153_PRODUCT;
            if (!rtl[adapter].slot) {
                if (len >= 9 && len <= MAX_DESCRIPTOR && configure_realtek(id, path.speed, len, adapter)) {
                    rtl[adapter].slot = id;
                    return 0;
                }
                serial_text("kernel: USB Realtek: vendor configuration or bulk endpoints unavailable\n");
            }
        } else
#endif
        if (!keyboard_slot && path.speed != USB_SUPER) {
            KeyboardProbe result = configure_keyboard(id, info, len);
            if (result == PROBE_READY) return 0;
            if (result == PROBE_ERROR) return "USB keyboard descriptor or setup failed";
        }
    }
    if (!command(DISABLE_SLOT, 0, id)) return "disable unused USB slot failed";
    // Nothing may reuse the slot's DMA buffers until Disable Slot completes.
    dcbaa[id] = 0;
    clear_context(dev, sizeof *dev);
    return 0;
}

static const char *scan_keyboards(u32 ports, u32 slots, bool serial_only) {
    for (u32 port = 1; port <= ports; port++) {
        if (!usb2_speed_ids[port][0]) continue;
        usize port_reg = 0x400 + (port - 1) * 16;
        if (!(get(op, port_reg) & 1)) continue;
        u64 started = boot_stamp_now();
        put(op, port_reg, PORT_POWER | (1 << 4) | PORT_CHANGE);
        if (!wait_bits(op, port_reg, 0x13, 3, 1000000000)) return "USB port reset timed out";
        u32 id = get(op, port_reg) >> 10 & 15, speed = USB_FULL;
        if (!id) return "missing USB 2 root port speed";
        while (speed <= USB_HIGH && usb2_speed_ids[port][speed] != id) speed++;
        if (speed > USB_HIGH) return "unexpected USB 2 root port speed";
        put(op, port_reg, PORT_POWER | PORT_CHANGE);
        usb_delay(10000000);
        boot_uefi_add(BOOT_USB_ROOT_RESET_TICKS, started);
        const char *failure = probe_device((UsbPath){.root = port, .speed = speed}, slots);
        if (failure || scan_complete()) return failure;
    }
#ifdef UEFI_RTL815X_TEST
    for (u32 port = 1; port <= ports && (!rtl[0].slot || !rtl[1].slot); port++) {
        if (!usb3_speed_id[port]) continue;
        usize reg = 0x400 + (port - 1) * 16;
        u32 state = get(op, reg);
        if (!(state & 1) || (state >> 10 & 15) != usb3_speed_id[port]) continue;
        if (!wait_bits(op, reg, 3, 3, 1000000000)) return "SuperSpeed USB port did not enable";
        const char *failure = probe_device((UsbPath){.root = port, .speed = USB_SUPER}, slots);
        if (failure) return failure;
    }
#endif
    return serial_only || keyboard_slot ? 0 : "no USB 2 boot keyboard found";
}

static const char *start_keyboard(const PciDevice *info, u16 pci_cmd, bool *owned, u32 apic_id, u8 vector,
                                  bool serial_only) {
    u32 length = cap[0], hcs = get(cap, 4), hcs2 = get(cap, 8), hcc = get(cap, 16);
    u32 ports = hcs >> 24, slots = (u32)min_size(hcs & 255, MAX_SLOTS);
    u32 db = get(cap, 20) & ~3u, rt = get(cap, 24) & ~31u;
    u32 scratch = ((hcs2 >> 21) & 31u) << 5 | hcs2 >> 27;
    if (length < 0x20 || length % 4 || !ports || !slots ||
        length + 0x400 + ports * 16 > aperture ||
        db < length || db > aperture - (slots + 1) * 4 ||
        rt < length || rt > aperture - 64)
        return "unsupported controller resources";
    if (scratch > MAX_SCRATCHPADS) return "too many xHCI scratchpads";
    if (!discover_usb2((hcc >> 16) * 4, ports)) return "invalid or unsupported xHCI USB 2 protocols";
    op = cap + length;
    intr = cap + rt + 32;
    bells = cap + db;
    context_words = hcc & 4 ? 16 : 8;
    if (!claim_controller((hcc >> 16) * 4)) return "firmware did not release controller";
    *owned = true;
    put(op, 0, 0);
    if (!wait_bits(op, 4, 1, 1, 1000000000)) return "controller halt timed out";
    pci_write16(info, 4, pci_cmd);
    put(op, 0, 2);
    if (!wait_bits(op, 0, 2, 0, 1000000000) || !wait_bits(op, 4, 1 << 11, 0, 1000000000))
        return "controller reset timed out";
    if (!(get(op, 8) & 1) || (!serial_only && !msi_program(info, apic_id, vector)))
        return "4 KiB pages or MSI unavailable";

    if (!dma_buffer(command_trbs, sizeof command_trbs, 64) ||
        !dma_buffer(keyboard_trbs, sizeof keyboard_trbs, 64) ||
        !dma_buffer(events, sizeof events, 64) || !dma_buffer(&erst, sizeof erst, 64) ||
        !dma_buffer(dcbaa, sizeof dcbaa, 64) || !dma_buffer(input, sizeof input, 64) ||
        !dma_buffer(descriptors, sizeof descriptors, 64) || !dma_buffer(report, sizeof report, 64))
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
        if (!dma_buffer(devices[i].control, sizeof devices[i].control, 64) ||
            !dma_buffer(devices[i].context, sizeof devices[i].context, 64))
            return "invalid USB slot DMA layout";
    if (scratch) {
        if (!dma_buffer(scratchpad_table, sizeof scratchpad_table, 64)) return "invalid scratchpad table";
        for (u32 i = 0; i < scratch; i++) {
            if (!dma_buffer(scratchpads[i], sizeof scratchpads[i], 4096)) return "invalid xHCI scratchpad page";
            scratchpad_table[i] = (usize)scratchpads[i];
        }
        dcbaa[0] = (usize)scratchpad_table;
    }
    commands = (Ring){.trb = command_trbs, .cycle = 1};
    keyboard = (Ring){.trb = keyboard_trbs, .cycle = 1};
    erst = (Erst){(usize)events, RING_SIZE, 0};
    /* The controller may fetch the segment table as soon as ERSTBA is written. */
    pci_write16(info, 4, (u16)(pci_cmd | 4));
    put64(op, 0x30, (usize)dcbaa);
    put64(op, 0x18, (usize)commands.trb | 1);
    put(op, 0x38, slots);
    put(intr, ERSTSZ, 1);
    put64(intr, ERDP, (usize)events);
    put64(intr, ERSTBA, (usize)&erst);
    put(op, 0, 1);
    if (!wait_bits(op, 4, 1, 0, 1000000000)) return "controller start timed out";
    bool powered = false;
    for (u32 port = 1; port <= ports; port++) {
        usize reg = 0x400 + (port - 1) * 16;
        bool supported = usb2_speed_ids[port][0] != 0;
#ifdef UEFI_RTL815X_TEST
        supported |= usb3_speed_id[port] != 0;
#endif
        if (supported && !(get(op, reg) & PORT_POWER)) {
            put(op, reg, PORT_POWER);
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
    ready = true;
    acknowledge_events(true);
    put(op, 0, 5);
    arm_report();
    return 0;
#endif
}

static const char *start(const PciDevice *info, volatile void *bar, usize size,
                         u32 apic_id, u8 vector, bool serial_only) {
    cap = bar;
    aperture = size;
    u16 original = (u16)pci_read32(info, 4);
    u16 command = (u16)((original & ~4u) | 0x402u);
#ifdef EMU_RTL8153_NET
    command &= (u16)~0x400u;
#endif
    bool owned = false;
    if (!(original & 2)) pci_write16(info, 4, (u16)(original | 2u));
    const char *failure = start_keyboard(info, command, &owned, apic_id, vector, serial_only);
    if (owned) {
        controller = info;
        stopped_command = (u16)(command | 0x400u);
        if (failure
#ifndef EMU_RTL8153_NET
            || serial_only
#endif
        ) xhci_keyboard_stop();
    } else if (!(original & 2)) pci_write16(info, 4, original);
    return failure;
}

const char *xhci_keyboard_start(const PciDevice *info, volatile void *bar, usize size,
                                u32 apic_id, u8 vector) {
    return start(info, bar, size, apic_id, vector, false);
}

#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
const char *xhci_emu_test(const PciDevice *info, volatile void *bar, usize size) {
    return start(info, bar, size, 0, 0, true);
}
#endif

void xhci_keyboard_stop(void) {
    if (!controller) return;
    ready = false;
#ifdef EMU_RTL8153_NET
    rx_interrupts = false;
#endif
    put(op, 0, 0);
    put(intr, IMAN, 1);
    pci_write16(controller, 4, stopped_command);
    controller = 0;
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

static void decode_report(void) {
    for (usize i = 2; i < sizeof report; i++)
        if (report[i] && report[i] < 4) return; /* Rollover is not a release. */
    for (usize i = 2; i < sizeof report; i++) {
        u8 key = report[i];
        bool held = false;
        for (usize j = 0; j < sizeof previous; j++) if (previous[j] == key) held = true;
        if (!key || held) continue;
        if (key == 57) { caps_lock = !caps_lock; continue; }
        queue_key(key, report[0]);
    }
    for (usize i = 0; i < sizeof previous; i++) previous[i] = report[i + 2];
}

int xhci_keyboard_read(void) {
    if (!ready) return -1;
    Trb event;
    bool consumed = false;
    for (u32 n = 0; n < RING_SIZE && next_event(&event); n++) {
        consumed = true;
        if ((event.control >> 10 & 63) != TRANSFER_EVENT || event.ptr != pending_report ||
            (event.control >> 24) != keyboard_slot || (event.control >> 16 & 31) != endpoint) continue;
        u32 code = event.status >> 24;
        if (code != 1 && code != 13) {
            ready = false;
            acknowledge_events(false);
            return -2;
        }
        if (!(event.status & 0xffffffu)) decode_report();
        arm_report();
    }
    if (consumed) acknowledge_events(true);
    return read_at != write_at ? keys[read_at++ % sizeof keys] : -1;
}
