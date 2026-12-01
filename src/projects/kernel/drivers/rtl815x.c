/* RTL8152/RTL8153 are the browser-Wasm WebUSB development transport, not the
   multi-queue PCIe server NIC. */
#include "rtl815x.h"
#include "xhci.h"
#include "kernel.h"

enum {
    VENDOR_REG = 5, TCR1 = 0xe612, PHY_BANK = 0xe86c,
    RESET = 0x10, TX_RX_ENABLE = 0x0c, PHY_STATUS = 0xe908,
    FRAME_BYTES = 60, RX_HEADER = 24, TX_HEADER = 8, FCS_BYTES = 4,
};

static u32 le32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

bool rtl815x_read(u32 slot, u16 bank, u16 reg, u32 width, u32 *value) {
    u8 data[4];
    if (!width || width > 4 - (reg & 3u)) return false;
    if (!xhci_rtl815x_control(slot, 0xc0, VENDOR_REG, reg & 0xfffcu, bank, data, sizeof data))
        return false;
    *value = le32(data) >> ((reg & 3u) * 8);
    if (width < 4) *value &= (1u << (width * 8)) - 1;
    return true;
}

bool rtl815x_write(u32 slot, u16 bank, u16 reg, u32 width, u32 value) {
    u32 offset = reg & 3u;
    if (!width || width > 4 - offset) return false;
    u32 lanes = ((1u << width) - 1) << offset;
    u8 data[4] = {0};
    for (u32 i = 0; i < width; i++) data[offset + i] = (u8)(value >> (i * 8));
    return xhci_rtl815x_control(slot, 0x40, VENDOR_REG, reg & 0xfffcu,
                               (u16)(bank | lanes | lanes << 4), data, sizeof data);
}

bool rtl815x_change(u32 slot, u16 bank, u16 reg, u32 width, u32 clear, u32 set) {
    u32 value;
    return rtl815x_read(slot, bank, reg, width, &value) &&
           rtl815x_write(slot, bank, reg, width, (value & ~clear) | set);
}

bool rtl815x_wait(u32 slot, u16 bank, u16 reg, u32 width, u32 mask, u32 expected, u64 timeout) {
    u64 start = clock_ns();
    do {
        u32 value;
        if (!rtl815x_read(slot, bank, reg, width, &value)) return false;
        if ((value & mask) == expected) return true;
        u64 delay = clock_ns();
        while (clock_ns() - delay < 1000000) cpu_relax();
    } while (clock_ns() - start < timeout);
    return false;
}

bool rtl815x_phy_read(u32 slot, u16 reg, u32 *value) {
    if (reg & 1u) return false;
    u16 addr = (reg & 0xffcu) | 0xb000u;
    u32 offset = reg & 2u;
    u16 index = (u16)(RTL815X_PLA | 0x33u << offset);
    u8 data[4];
    // The PHY window needs the requested word's byte enables on reads as well as writes.
    if (!rtl815x_write(slot, RTL815X_PLA, PHY_BANK, 2, reg & 0xf000u) ||
        !xhci_rtl815x_control(slot, 0xc0, VENDOR_REG, addr, index, data, sizeof data)) return false;
    *value = le32(data) >> (offset * 8) & 0xffffu;
    return true;
}

bool rtl815x_phy_change(u32 slot, u16 reg, u32 clear, u32 set) {
    u32 value;
    return rtl815x_phy_read(slot, reg, &value) && value != 0xffffu &&
           rtl815x_write(slot, RTL815X_PLA, (reg & 0xfffu) | 0xb000u, 2, (value & ~clear) | set);
}

bool rtl815x_reset(u32 slot) {
    return rtl815x_change(slot, RTL815X_PLA, RTL815X_CR, 1, 0, RESET) &&
           rtl815x_wait(slot, RTL815X_PLA, RTL815X_CR, 1, RESET, 0, 2000000000);
}

bool rtl815x_leave_oob(u32 slot) {
    enum { OOB = 0xe84f, LINK_LIST = 0xe8de, LIST_READY = 2 };
    return rtl815x_change(slot, RTL815X_PLA, OOB, 1, 0x80, 0) &&
           rtl815x_wait(slot, RTL815X_PLA, OOB, 1, LIST_READY, LIST_READY, 2000000000) &&
           rtl815x_change(slot, RTL815X_PLA, LINK_LIST, 2, 0x4000, 0x8000) &&
           rtl815x_wait(slot, RTL815X_PLA, OOB, 1, LIST_READY, LIST_READY, 2000000000);
}

static bool unicast(const u8 *p) {
    return !(p[0] & 1) && (p[0] | p[1] | p[2] | p[3] | p[4] | p[5]);
}

static const char *start_mac(u32 slot, u16 xid) {
    enum { FILTER = 0xc0b4, CPCR = 0xe854, RX_VLAN = 0x0040, USB_RX_DMA_OWNER = 0xd437 };
    if (!rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_MAX, 2, 1518) ||
        !rtl815x_change(slot, RTL815X_PLA, CPCR, 2, RX_VLAN, 0) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_TX_CTRL, 2, 0, 0x80) ||
        !rtl815x_change(slot, RTL815X_USB, RTL815X_USB_CTRL, 2, 0x90, 0) ||
        !rtl815x_change(slot, RTL815X_PLA, FILTER, 2, 1, 0) ||
        !rtl815x_change(slot, RTL815X_PLA, FILTER, 2, 0, 1) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_CR, 1, 0, TX_RX_ENABLE) ||
        ((xid == 0x6000 || xid == 0x6010) &&
         !rtl815x_write(slot, RTL815X_USB, USB_RX_DMA_OWNER, 1, 3)) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_RX_GATE, 2, 8, 0) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_RCR, 4, 0xf, 0xa))
        return "Realtek MAC enable failed";
    return 0;
}

static bool matches(const u8 *reply, const u8 *request) {
#ifdef EMU_RTL8152
    // Match the ARP reply's Ethernet and protocol addresses, not just its operation.
    if (!unicast(reply + 6) || reply[20] || reply[21] != 2) return false;
    for (u32 i = 0; i < 6; i++)
        if (reply[i] != request[i + 6] || reply[22 + i] != reply[6 + i] ||
            reply[32 + i] != request[22 + i]) return false;
    for (u32 i = 12; i < 20; i++) if (reply[i] != request[i]) return false;
    for (u32 i = 0; i < 4; i++)
        if (reply[28 + i] != request[38 + i] || reply[38 + i] != request[28 + i]) return false;
    return true;
#else
    if (!unicast(reply + 6) || reply[20] != 2) return false;
    for (u32 i = 0; i < 6; i++)
        if (reply[i] != request[i + 6]) return false;
    for (u32 i = 12; i < FRAME_BYTES; i++)
        if (i != 20 && reply[i] != request[i]) return false;
    return true;
#endif
}

static const char *exchange(u32 slot, const u8 *mac) {
    u8 tx[TX_HEADER + FRAME_BYTES] = {FRAME_BYTES, 0, 0, 0xc0};
    u8 *frame = tx + TX_HEADER;
    for (u32 i = 0; i < 6; i++) frame[i] = 0xff;
    memcpy(frame + 6, mac, 6);
#ifdef EMU_RTL8152
    // ARP lets an ordinary Windows adapter answer on the isolated cable.
    memcpy(frame + 12, "\x08\x06\x00\x01\x08\x00\x06\x04\x00\x01", 10);
    memcpy(frame + 22, mac, 6);
    memcpy(frame + 28, "\xc0\x00\x02\x01", 4);
    memcpy(frame + 38, "\xc0\x00\x02\x02", 4);
#else
    memcpy(frame + 12, "\x88\xb5" "GFRTL1\x01", 9);
    u64 nonce = clock_ns();
    for (u32 i = 0; i < 8; i++) frame[21 + i] = (u8)(nonce >> (i * 8));
#endif

    if (xhci_rtl815x_send(slot, tx, sizeof tx, 1000000000) != (int)sizeof tx)
        return "Realtek bulk TX failed";
    u64 deadline = clock_ns() + 3000000000;
    u64 now;
    while ((now = clock_ns()) < deadline) {
        const u8 *rx;
        int bytes = xhci_rtl815x_receive(slot, &rx, deadline - now);
        if (bytes < 0) return "Realtek bulk RX failed or no reply before timeout";
        usize len = (usize)bytes;
        for (usize offset = 0; offset < len;) {
            if (len - offset < RX_HEADER) return "truncated Realtek RX header";
            u32 status = le32(rx + offset), wire_len = status & 0x7fff;
            if (wire_len < 14 + FCS_BYTES || wire_len > len - offset - RX_HEADER)
                return "invalid Realtek RX length";
            if (!(status & 0x8000) &&
#ifdef EMU_RTL8152
                wire_len >= 42 + FCS_BYTES &&
#else
                wire_len == FRAME_BYTES + FCS_BYTES &&
#endif
                matches(rx + offset + RX_HEADER, frame))
                return 0;
            offset = (offset + RX_HEADER + wire_len + 7) & ~(usize)7;
        }
    }
    return "no matching Realtek cable reply";
}

static const char *prepare_adapter(u32 slot, u16 product, u8 mac[8], u16 *xid) {
    if (product != RTL8152_PRODUCT && product != RTL8153_PRODUCT) return "unsupported Realtek USB product";
    u32 version;
    if (!rtl815x_read(slot, RTL815X_PLA, TCR1, 2, &version)) return "could not read Realtek XID";
    *xid = (u16)(version & 0x7cf0);
    serial_text("kernel: USB Realtek 0bda:");
    console_hex(product, 4);
    serial_text(" XID=0x");
    console_hex(*xid, 4);
    console_byte('\n');

    if (!xhci_rtl815x_control(slot, 0xc0, VENDOR_REG, 0xc000, RTL815X_PLA, mac, 8) ||
        !unicast(mac))
        return "invalid Realtek MAC address";
    const char *failure = product == RTL8152_PRODUCT ? rtl8152_start(slot, *xid) : rtl8153_start(slot, *xid);
    if (failure || product == RTL8153_PRODUCT) return failure;
    u32 phy;
    if (!rtl815x_read(slot, RTL815X_PLA, PHY_STATUS, 1, &phy) ||
        (!(phy & 2) && !rtl815x_phy_change(slot, 0xa400, 0x0c00, 0x1200)))
        return "Realtek PHY autonegotiation setup failed";
    return 0;
}

static bool carrier(u32 slot) {
    return rtl815x_wait(slot, RTL815X_PLA, PHY_STATUS, 1, 2, 2, 5000000000ull);
}

static const char *stop_mac(u32 slot, const char *failure) {
    if (!rtl815x_change(slot, RTL815X_PLA, RTL815X_CR, 1, TX_RX_ENABLE, 0)) {
        if (failure) {
            serial_text("kernel: USB Realtek: ");
            serial_text(failure);
            console_byte('\n');
        }
        return "could not disable Realtek MAC";
    }
    return failure;
}

const char *rtl815x_packet_test(u32 slot, u16 product) {
    u8 mac[8];
    u16 xid;
    const char *failure = prepare_adapter(slot, product, mac, &xid);
    if (failure) return failure;
    if (!carrier(slot)) return "Realtek PHY did not establish carrier";
    failure = start_mac(slot, xid);
    if (!failure) failure = exchange(slot, mac);
    return stop_mac(slot, failure);
}

#ifdef EMU_RTL8153_NET
static u32 net_slot, generation;
static u8 net_mac[8];
static const u8 *net_batch;
static usize net_at, net_end, net_current;
static u64 net_counts[BOOT_NET_STAT_COUNT];
static u64 next_link_check;
static bool link_up;
static u8 tx_batch[BOOT_NET_BATCH_MAX * (TX_HEADER + BOOT_NET_FRAME_MAX + 3)];
static usize tx_end, tx_last, tx_frames;
_Static_assert(sizeof tx_batch <= RTL815X_BULK_BYTES, "RTL8153 TX aggregate fits a USB transfer");

static bool update_link(u32 slot) {
    u32 phy;
    if (!rtl815x_read(slot, RTL815X_PLA, PHY_STATUS, 1, &phy) || phy == 0xff) return false;
    bool up = (phy & 2) != 0;
    net_counts[BOOT_NET_LINK_MBPS] = !up ? 0 : (phy & 0x10) ? 1000 : (phy & 8) ? 100 : (phy & 4) ? 10 : 0;
    if (link_up != up) {
        if (net_slot) {
            generation++;
            net_counts[BOOT_NET_LINK_CHANGES]++;
            serial_text(up ? "kernel: RTL8153 link up; rerun dhcp\n" : "kernel: RTL8153 link down\n");
        }
        link_up = up;
    }
    next_link_check = clock_ns() + 1000000000;
    return true;
}

const char *rtl8153_net_start(u32 slot) {
    u16 xid;
    const char *failure = prepare_adapter(slot, RTL8153_PRODUCT, net_mac, &xid);
    if (failure) return failure;
    if (!update_link(slot)) return "RTL8153 could not read carrier";
    failure = start_mac(slot, xid);
    if (failure) return stop_mac(slot, failure);
    if (!xhci_rtl8153_rx_start(slot)) return stop_mac(slot, "RTL8153 could not arm bulk RX");
    net_slot = slot;
    generation++;
    return 0;
}

bool rtl8153_net_open(u8 *mac) {
    if (!rtl8153_net_refresh()) return false;
    memcpy(mac, net_mac, 6);
    return true;
}

static void net_fail(const char *reason) {
    net_slot = 0;
    link_up = false;
    net_counts[BOOT_NET_LINK_MBPS] = 0;
    generation++;
    serial_text(reason);
    console_byte('\n');
    xhci_keyboard_stop();
}

bool rtl8153_net_refresh(void) {
    if (!net_slot) return false;
    if (update_link(net_slot)) return true;
    net_fail("kernel: RTL8153 link status read failed; reboot to reconnect");
    return false;
}

bool rtl8153_net_service(u64 now) {
    if (!net_slot) return false;
    if (now >= next_link_check && !rtl8153_net_refresh()) return false;
    if (net_at == net_end) {
        int size = xhci_rtl8153_rx_poll(&net_batch);
        if (size == -2) return true;
        if (size < 0) {
            net_fail("kernel: RTL8153 bulk RX stopped");
            return false;
        }
        net_at = 0;
        net_end = (usize)size;
        net_counts[BOOT_NET_USB_RX_TRANSFERS]++;
        if (!size && !xhci_rtl8153_rx_release(net_slot)) {
            net_fail("kernel: RTL8153 could not rearm empty bulk RX");
            return false;
        }
    }
    return true;
}

bool rtl8153_net_link(void) { return link_up; }
i64 rtl8153_net_gigabit(void) {
    enum { MII_BMSR = 0xa402, MII_CTRL1000 = 0xa412, MII_STAT1000 = 0xa414 };
    u32 control, status, partner;
    if (!net_slot) return BOOT_NOT_FOUND;
    if (!rtl815x_phy_read(net_slot, MII_CTRL1000, &control) ||
        !rtl815x_phy_read(net_slot, MII_BMSR, &status) ||
        !rtl815x_phy_read(net_slot, MII_BMSR, &status) ||
        !rtl815x_phy_read(net_slot, MII_STAT1000, &partner) ||
        control == 0xffff || status == 0xffff || partner == 0xffff) {
        serial_text("kernel: RTL8153 gigabit negotiation status read failed\n");
        return BOOT_NOT_FOUND;
    }
    return ((control & 0x0200) ? BOOT_NET_GIGABIT_LOCAL : 0) |
           ((status & 0x0020) && link_up ? BOOT_NET_GIGABIT_PEER_VALID : 0) |
           ((partner & 0x0800) ? BOOT_NET_GIGABIT_PEER : 0) |
           ((partner & 0x8000) ? BOOT_NET_GIGABIT_FAULT : 0);
}

bool rtl8153_net_rx_ready(void) { return rtl8153_net_service(0) && net_at < net_end; }
bool rtl8153_net_tx_ready(void) { return false; }
u64 rtl8153_net_deadline(void) { return net_slot ? next_link_check : (u64)-1; }
u32 rtl8153_net_generation(void) { return generation; }
u64 rtl8153_net_stat(usize which) { return which < BOOT_NET_STAT_COUNT ? net_counts[which] : 0; }

void rtl8153_net_kick(void) {
    if (!net_slot || net_at != net_end || !net_end) return;
    net_at = net_end = 0;
    if (!xhci_rtl8153_rx_release(net_slot)) net_fail("kernel: RTL8153 could not rearm bulk RX");
}

i64 rtl8153_net_rx_peek(u8 **frame) {
    if (!rtl8153_net_service(0)) return BOOT_NOT_FOUND;
    while (net_at < net_end) {
        usize left = net_end - net_at;
        const u8 *entry = net_batch + net_at;
        u32 status = left >= RX_HEADER ? le32(entry) : 0;
        u32 size = status & 0x7fff;
        if (left < RX_HEADER || size < 14 + FCS_BYTES || size > left - RX_HEADER) {
            net_counts[BOOT_NET_RX_RING_FAULTS]++;
            serial_text("kernel: malformed RTL8153 RX aggregate\n");
            net_at = net_end;
            rtl8153_net_kick();
            return 0;
        }
        net_current = min_size(net_end, (net_at + RX_HEADER + size + 7) & ~(usize)7);
        if (size <= 1514 + FCS_BYTES && !(status & 0x8000)) {
            *frame = (u8 *)entry + RX_HEADER;
            return size - FCS_BYTES;
        }
        net_counts[BOOT_NET_RX_REJECTED]++;
        net_at = net_current;
    }
    rtl8153_net_kick();
    return 0;
}

void rtl8153_net_rx_release(void) {
    net_counts[BOOT_NET_RX_ACCEPTED]++;
    net_at = net_current;
    rtl8153_net_kick();
}

i64 rtl8153_net_queue(const u8 *head, usize size, const u8 *tail, usize tail_size) {
    if (!link_up) return BOOT_NET_LINK_CHANGED;
    if (size < 14 || size > BOOT_NET_FRAME_MAX || tail_size > BOOT_NET_FRAME_MAX - size) return BOOT_INVALID;
    usize bytes = max_size(size + tail_size, FRAME_BYTES), pos = (tx_end + 3) & ~(usize)3;
    if (tx_frames == BOOT_NET_BATCH_MAX || pos + TX_HEADER + bytes >= sizeof tx_batch) {
        net_counts[BOOT_NET_TX_FULL]++;
        return BOOT_NO_SPACE;
    }
    u8 *packet = tx_batch + pos;
    for (usize i = tx_end; i < pos + TX_HEADER + bytes; i++) tx_batch[i] = 0;
    packet[0] = (u8)bytes;
    packet[1] = (u8)(bytes >> 8);
    packet[3] = 0xc0;
    memcpy(packet + TX_HEADER, head, size);
    if (tail_size) memcpy(packet + TX_HEADER + size, tail, tail_size);
    tx_last = pos;
    tx_end = pos + TX_HEADER + bytes;
    tx_frames++;
    return (i64)(size + tail_size);
}

bool rtl8153_net_flush(void) {
    if (!tx_frames) return true;
    usize bytes = tx_end, frames = tx_frames;
    tx_end = tx_frames = 0;
    if (!link_up) return false;
    // Pad the final frame if the aggregate would otherwise need a USB zero-length packet.
    if (!(bytes % 512)) {
        u8 *last = tx_batch + tx_last;
        usize length = bytes - tx_last - TX_HEADER + 1;
        last[0] = (u8)length;
        last[1] = (u8)(length >> 8);
        tx_batch[bytes++] = 0;
    }
    if (xhci_rtl815x_send(net_slot, tx_batch, (u32)bytes, 1000000000) != (int)bytes) {
        net_counts[BOOT_NET_TX_RESETS]++;
        net_fail("kernel: RTL8153 bulk TX stopped");
        return false;
    }
    net_counts[BOOT_NET_TX_COMPLETED] += frames;
    net_counts[BOOT_NET_USB_TX_TRANSFERS]++;
    return true;
}

i64 rtl8153_net_write(const u8 *frame, usize size) {
    i64 result = rtl8153_net_queue(frame, size, 0, 0);
    return result > 0 && !rtl8153_net_flush() ? BOOT_NOT_FOUND : result;
}

const NetDeviceOps rtl8153_net_device = {
    .open = rtl8153_net_open, .link = rtl8153_net_link, .generation = rtl8153_net_generation,
    .service = rtl8153_net_service, .ready = rtl8153_net_rx_ready, .rx_ready = rtl8153_net_rx_ready,
    .tx_ready = rtl8153_net_tx_ready, .deadline = rtl8153_net_deadline, .rx_peek = rtl8153_net_rx_peek,
    .rx_release = rtl8153_net_rx_release, .write = rtl8153_net_write, .kick = rtl8153_net_kick,
    .stat = rtl8153_net_stat,
};
#endif

enum { PAIR_BURST = 4, PAIR_BATCHES = 64, MAX_FRAME = 1514, PAIR_HEADER = 32 };
static const u16 pair_sizes[] = {
    60, 61, 64, 127, 255, 503, 504, 505, 511, 512, 513, 1015, 1016, 1024, 1025, MAX_FRAME
};
static u8 pair_tx[PAIR_BURST * (TX_HEADER + MAX_FRAME + 3)];
static const u8 pair_tag[] = "\x88\xb5" "GFUSB2";
_Static_assert(sizeof pair_tx <= RTL815X_BULK_BYTES, "pair test burst fits USB DMA buffer");

typedef struct RtlPairResult {
    u32 frames, bytes, ignored;
} RtlPairResult;

static u32 pair_size(u32 sequence) {
    return pair_sizes[sequence % (sizeof pair_sizes / sizeof pair_sizes[0])];
}

static u8 pair_payload(u64 nonce, u32 sequence, u32 byte) {
    u32 mix = (sequence + 1u) * 0x9e3779b9u + byte * 0x85ebca6bu;
    return (u8)(mix ^ (mix >> 13) ^ (nonce >> (8 * (byte & 7))));
}

static void pair_frame(u8 *out, const u8 *src, const u8 *dst, u64 nonce, u32 sequence, u32 bytes) {
    memcpy(out, dst, 6);
    memcpy(out + 6, src, 6);
    memcpy(out + 12, pair_tag, sizeof pair_tag - 1);
    for (u32 i = 0; i < 8; i++) out[20 + i] = (u8)(nonce >> (8 * i));
    for (u32 i = 0; i < 4; i++) out[28 + i] = (u8)(sequence >> (8 * i));
    for (u32 i = PAIR_HEADER; i < bytes; i++) out[i] = pair_payload(nonce, sequence, i);
}

static bool same_bytes(const u8 *a, const u8 *b, u32 size) {
    for (u32 i = 0; i < size; i++) if (a[i] != b[i]) return false;
    return true;
}

static bool pair_send(u32 slot, const u8 *src, const u8 *dst, u64 nonce, u32 sequence, u64 deadline) {
    u32 end = 0;
    for (u32 i = 0; i < PAIR_BURST; i++) {
        u32 offset = (end + 3) & ~3u, size = pair_size(sequence + i);
        for (u32 j = end; j < offset; j++) pair_tx[j] = 0;
        u8 *tx = pair_tx + offset;
        tx[0] = (u8)size;
        tx[1] = (u8)(size >> 8);
        tx[2] = 0;
        tx[3] = 0xc0;
        for (u32 j = 4; j < TX_HEADER; j++) tx[j] = 0;
        pair_frame(tx + TX_HEADER, src, dst, nonce, sequence + i, size);
        end = offset + TX_HEADER + size;
    }
    // Keep each burst short-terminated at either USB bulk max packet size.
    if (!(end % 512)) return false;
    u64 now = clock_ns();
    return now < deadline && xhci_rtl815x_send(slot, pair_tx, end, deadline - now) == (int)end;
}

static const char *pair_receive(u32 slot, const u8 *src, const u8 *dst, u64 nonce,
                                RtlPairResult *result, u64 deadline) {
    u32 end = result->frames + PAIR_BURST;
    while (result->frames < end) {
        const u8 *rx;
        u64 now = clock_ns();
        if (now >= deadline) return "timed out waiting for Ethernet frames";
        int bytes = xhci_rtl815x_receive(slot, &rx, deadline - now);
        if (bytes < 0) return "USB RX failed or timed out";
        if (bytes > RTL815X_BULK_BYTES) return "invalid USB RX size";
        u32 len = (u32)bytes;
        for (u32 offset = 0; offset < len;) {
            if (len - offset < RX_HEADER) return "truncated Realtek RX header";
            u32 status = le32(rx + offset), wire_len = status & 0x7fff;
            if (wire_len < 14 + FCS_BYTES || wire_len > len - offset - RX_HEADER)
                return "invalid Realtek RX length";
            const u8 *frame = rx + offset + RX_HEADER;
            u32 size = wire_len - FCS_BYTES;
            offset = (offset + RX_HEADER + wire_len + 7) & ~7u;
            if (size < PAIR_HEADER || !same_bytes(frame + 12, pair_tag, sizeof pair_tag - 1) ||
                le32(frame + 20) != (u32)nonce || le32(frame + 24) != (u32)(nonce >> 32)) {
                result->ignored++;
                continue;
            }
            if (status & 0x8000) return "Ethernet CRC error";
            u32 sequence = le32(frame + 28);
            if (sequence < result->frames) return "duplicate or stale sequence";
            if (sequence > result->frames || sequence == end) return "unexpected Ethernet sequence";
            if (size != pair_size(sequence)) return "incorrect Ethernet frame size";
            if (!same_bytes(frame, dst, 6) || !same_bytes(frame + 6, src, 6))
                return "incorrect Ethernet addresses";
            for (u32 i = PAIR_HEADER; i < size; i++)
                if (frame[i] != pair_payload(nonce, sequence, i)) return "Ethernet payload mismatch";
            result->frames++;
            result->bytes += size;
        }
    }
    return 0;
}

static void pair_report(u32 direction, RtlPairResult result, const char *failure) {
    serial_text(direction ? "kernel: RTL8153 -> RTL8152: " : "kernel: RTL8152 -> RTL8153: ");
    console_decimal(result.frames);
    serial_text(" frames, ");
    console_decimal(result.bytes);
    serial_text(" bytes, ");
    console_decimal(result.ignored);
    serial_text(" unrelated");
    if (failure) {
        serial_text("; ");
        serial_text(failure);
    }
    console_byte('\n');
}

const char *rtl815x_pair_test(u32 slot_8152, u32 slot_8153) {
    u32 slot[2] = {slot_8152, slot_8153};
    u8 mac[2][8];
    u16 xid[2];
    const char *failure = prepare_adapter(slot[0], RTL8152_PRODUCT, mac[0], &xid[0]);
    if (failure) return failure;
    failure = prepare_adapter(slot[1], RTL8153_PRODUCT, mac[1], &xid[1]);
    if (failure) return failure;
    if (same_bytes(mac[0], mac[1], 6)) return "both Realtek adapters have the same MAC address";
    if (!carrier(slot[0])) return "RTL8152 PHY did not establish carrier";
    if (!carrier(slot[1])) return "RTL8153 PHY did not establish carrier";
    failure = start_mac(slot[0], xid[0]);
    if (failure) return stop_mac(slot[0], failure);
    failure = start_mac(slot[1], xid[1]);
    if (failure) return stop_mac(slot[1], stop_mac(slot[0], failure));

    RtlPairResult result[2] = {0};
    u64 start = clock_ns(), end = start + 45000000000ull;
    u32 failed_dir = 2;
    for (u32 phase = 0; phase < 3 && !failure; phase++) {
        u32 first = phase == 1, last = phase == 0 ? 1 : 2;
        for (u32 batch = 0; batch < PAIR_BATCHES && !failure; batch++) {
            u64 deadline = min_size(end, clock_ns() + 2000000000ull);
            for (u32 dir = first; dir < last && !failure; dir++)
                if (!pair_send(slot[dir], mac[dir], mac[dir ^ 1], start ^ dir,
                               result[dir].frames, deadline)) {
                    failure = "USB TX failed or timed out";
                    failed_dir = dir;
                }
            for (u32 dir = first; dir < last && !failure; dir++) {
                failure = pair_receive(slot[dir ^ 1], mac[dir], mac[dir ^ 1], start ^ dir,
                                       &result[dir], deadline);
                if (failure) failed_dir = dir;
            }
        }
    }
    for (u32 dir = 0; dir < 2; dir++)
        pair_report(dir, result[dir], failed_dir == dir ? failure : 0);
    serial_text("kernel: USB Realtek traffic test elapsed ms: ");
    console_decimal((u32)((clock_ns() - start) / 1000000));
    console_byte('\n');
    return stop_mac(slot[1], stop_mac(slot[0], failure));
}
