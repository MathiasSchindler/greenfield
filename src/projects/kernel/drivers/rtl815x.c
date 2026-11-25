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

bool rtl815x_phy_change(u32 slot, u16 reg, u32 clear, u32 set) {
    return rtl815x_write(slot, RTL815X_PLA, PHY_BANK, 2, reg & 0xf000u) &&
           rtl815x_change(slot, RTL815X_PLA, (reg & 0xfffu) | 0xb000u, 2, clear, set);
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
    if (!unicast(reply + 6) || reply[20] != 2) return false;
    for (u32 i = 0; i < 6; i++)
        if (reply[i] != request[i + 6]) return false;
    for (u32 i = 12; i < FRAME_BYTES; i++)
        if (i != 20 && reply[i] != request[i]) return false;
    return true;
}

static const char *exchange(u32 slot, const u8 *mac) {
    u8 tx[TX_HEADER + FRAME_BYTES] = {FRAME_BYTES, 0, 0, 0xc0};
    u8 *frame = tx + TX_HEADER;
    for (u32 i = 0; i < 6; i++) frame[i] = 0xff;
    memcpy(frame + 6, mac, 6);
    memcpy(frame + 12, "\x88\xb5" "GFRTL1\x01", 9);
    u64 nonce = clock_ns();
    for (u32 i = 0; i < 8; i++) frame[21 + i] = (u8)(nonce >> (i * 8));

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
            if (!(status & 0x8000) && wire_len == FRAME_BYTES + FCS_BYTES &&
                matches(rx + offset + RX_HEADER, frame))
                return 0;
            offset = (offset + RX_HEADER + wire_len + 7) & ~(usize)7;
        }
    }
    return "no matching Realtek cable reply";
}

const char *rtl815x_packet_test(u32 slot, u16 product) {
    if (product != RTL8152_PRODUCT && product != RTL8153_PRODUCT) return "unsupported Realtek USB product";
    u32 version;
    if (!rtl815x_read(slot, RTL815X_PLA, TCR1, 2, &version)) return "could not read Realtek XID";
    u16 xid = (u16)(version & 0x7cf0);
    serial_text("kernel: USB Realtek 0bda:");
    console_hex(product, 4);
    serial_text(" XID=0x");
    console_hex(xid, 4);
    console_byte('\n');

    const char *failure;
    u8 id[8];
    if (!xhci_rtl815x_control(slot, 0xc0, VENDOR_REG, 0xc000, RTL815X_PLA, id, sizeof id) ||
        !unicast(id))
        return "invalid Realtek MAC address";
    failure = product == RTL8152_PRODUCT ? rtl8152_start(slot, xid) : rtl8153_start(slot, xid);
    if (failure) return failure;
    u32 phy;
    if (!rtl815x_read(slot, RTL815X_PLA, PHY_STATUS, 1, &phy) ||
        (!(phy & 2) && (!rtl815x_phy_change(slot, 0xa400, 0x0c00, 0x1200) ||
                       !rtl815x_wait(slot, RTL815X_PLA, PHY_STATUS, 1, 2, 2, 5000000000ull))))
        return "Realtek PHY did not establish carrier";
    failure = start_mac(slot, xid);
    if (!failure) failure = exchange(slot, id);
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
