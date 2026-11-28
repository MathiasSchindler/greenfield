#include "drivers/rtl815x.h"
#include "drivers/xhci.h"
#include "kernel.h"
#include <stdio.h>
#include <string.h>

enum { SLOT = 2, OTHER_SLOT = 5, MAC_CR = 0xe813, RX_HEADER = 24, REPLY_BYTES = RX_HEADER + 64 };
static u8 registers[2][2][65536];
static u8 reply[2 * REPLY_BYTES];
static const u8 mac[2][6] = {{2, 1, 2, 3, 4, 5}, {2, 5, 4, 3, 2, 1}};
u64 clock_scale = BOOT_CLOCK_UNIT;
#ifndef __x86_64__
u64 clock_ns(void) {
    static u64 now;
    return now += 1000000;
}
#endif
static u32 writes;
static bool bulk_out, bad_request, corrupt;

typedef enum CableFault { CABLE_OK, CORRUPT_PAYLOAD, DUPLICATE, BAD_ORDER, DROP } CableFault;
static CableFault cable_fault;
static bool cable_mode;
static u32 sent[2], packet_sizes[2], paired_batches;
static u32 numbers[7], number_count;
static struct {
    u8 data[8192];
    u32 first, total, consumed;
} cable[2];

void serial_text(const char *text) { (void)text; }
void console_hex(u64 value, u32 width) { (void)value; (void)width; }
void console_decimal(u32 value) {
    if (number_count < sizeof numbers / sizeof numbers[0]) numbers[number_count++] = value;
}
void console_byte(u8 byte) { (void)byte; }

static int nic(u32 slot) {
    return slot == SLOT ? 0 : cable_mode && slot == OTHER_SLOT ? 1 : -1;
}

bool xhci_rtl815x_control(u32 slot, u8 type, u8 request, u16 value, u16 index, void *data, u32 length) {
    bool read = type == 0xc0;
    bool phy = (index & 0x100u) && value >= 0xb000 && value < 0xc000;
    int adapter = nic(slot);
    if (adapter < 0 || request != 5 || (!read && type != 0x40) || (value & 3) ||
        (length != 4 && (!read || value != 0xc000 || length != 8)) ||
        (index & 0xfe00u) || (read && (phy ? (index & 255) != 0x33 && (index & 255) != 0xcc :
                                            (index & 255) != 0))) {
        bad_request = true;
        return false;
    }
    u8 *reg = registers[adapter][index >> 8 & 1] + value;
    if (read && phy) {
        u8 *out = data;
        for (u32 i = 0; i < length; i++) out[i] = index & (1u << i) ? reg[i] : 0;
    } else if (read) memcpy(data, reg, length);
    else {
        u32 lanes = index & 15u;
        if (!lanes || (index >> 4 & 15u) != lanes) {
            bad_request = true;
            return false;
        }
        for (u32 i = 0; i < length; i++)
            if (lanes & (1u << i)) reg[i] = ((const u8 *)data)[i];
        if (value == (MAC_CR & ~3) && (lanes & 8)) reg[3] &= (u8)~0x10;
        writes++;
    }
    return true;
}

static bool cable_send(u32 source, const u8 *tx, u32 length) {
    u32 dest = source ^ 1, end = 0, count = 0;
    if (cable[dest].consumed != cable[dest].total ||
        (registers[dest][1][MAC_CR] & 12) != 12 || length % 512 == 0)
        return false;
    cable[dest].consumed = cable[dest].total = 0;
    for (u32 at = 0; at < length; at = (at + 3) & ~3u) {
        if (length - at < 8) return false;
        const u8 *record = tx + at, *frame = record + 8;
        u32 size = record[0] | (u32)record[1] << 8;
        static const u16 sizes[] = {60, 61, 64, 127, 255, 503, 504, 505, 511, 512, 513,
                                    1015, 1016, 1024, 1025, 1514};
        u32 size_index = sent[source] % 16;
        if (size != sizes[size_index] || size > length - at - 8 ||
            memcmp(record + 2, "\0\xc0\0\0\0\0", 6) ||
            memcmp(frame, mac[dest], 6) || memcmp(frame + 6, mac[source], 6) ||
            memcmp(frame + 12, "\x88\xb5" "GFUSB2", 8) ||
            (frame[28] | (u32)frame[29] << 8 | (u32)frame[30] << 16 | (u32)frame[31] << 24) != sent[source] ||
            end + RX_HEADER + size + 4 > sizeof cable[dest].data)
            return false;

        u8 *rx = cable[dest].data + end;
        memset(rx, 0, RX_HEADER);
        rx[0] = (u8)(size + 4);
        rx[1] = (u8)((size + 4) >> 8);
        memcpy(rx + RX_HEADER, frame, size);
        memset(rx + RX_HEADER + size, 0, 4);
        u32 frame_end = end + RX_HEADER + size + 4;
        end = (frame_end + 7) & ~7u;
        memset(cable[dest].data + frame_end, 0, end - frame_end);
        if (source == 0 && !sent[source] && cable_fault == CABLE_OK) {
            memcpy(cable[dest].data + end, rx, end);
            rx[RX_HEADER + 20] ^= 0x80; // An old session using the same EtherType.
            end *= 2;
        }
        if (!count) cable[dest].first = end;
        if (source == 1 && sent[source] == 5) {
            u8 *wire = rx + RX_HEADER;
            if (cable_fault == CORRUPT_PAYLOAD) wire[size - 1] ^= 0x80;
            if (cable_fault == DUPLICATE) wire[28]--;
            if (cable_fault == BAD_ORDER) wire[28]++;
        }
        packet_sizes[source] |= 1u << size_index;
        sent[source]++;
        count++;
        at += size + 8;
    }
    if (source == 1 && cable[1].consumed != cable[1].total) paired_batches++;
    cable[dest].total = source == 1 && sent[source] == 8 && cable_fault == DROP ? 0 : end;
    return count == 4;
}

int xhci_rtl815x_send(u32 slot, const void *data, u32 length, u64 timeout) {
    const u8 *tx = data;
    int adapter = nic(slot);
    if (cable_mode) {
        if (adapter >= 0 && timeout && (registers[adapter][1][MAC_CR] & 12) == 12 &&
            cable_send((u32)adapter, tx, length))
            return (int)length;
        bad_request = true;
        return -1;
    }
    if (slot != SLOT || length != 68 || !timeout || bulk_out || (registers[0][1][MAC_CR] & 12) != 12 ||
        memcmp(tx, "\x3c\0\0\xc0\0\0\0\0" "\xff\xff\xff\xff\xff\xff", 14) ||
        memcmp(tx + 14, mac[0], sizeof mac[0]) || memcmp(tx + 20, "\x88\xb5" "GFRTL1\x01", 9)) {
        bad_request = true;
        return -1;
    }
    bulk_out = true;
    for (usize i = 0; i < sizeof reply; i += REPLY_BYTES) {
        reply[i] = 64;
        u8 *frame = reply + i + RX_HEADER;
        memcpy(frame, mac[0], sizeof mac[0]);
        frame[6] = 2;
        frame[7] = 9;
        memcpy(frame + 12, tx + 20, 48);
        frame[20] = 2;
    }
    // The first complete frame is for an earlier nonce.
    reply[RX_HEADER + 21] ^= 1;
    if (corrupt) reply[REPLY_BYTES] = 65;
    return (int)length;
}

int xhci_rtl815x_receive(u32 slot, const u8 **data, u64 timeout) {
    if (cable_mode) {
        int adapter = nic(slot);
        if (adapter < 0 || !timeout) {
            bad_request = true;
            return -1;
        }
        u32 start = cable[adapter].consumed;
        if (start == cable[adapter].total) return -1;
        // Return one frame, then an aggregate with the other three.
        u32 end = start ? cable[adapter].total : cable[adapter].first;
        *data = cable[adapter].data + start;
        cable[adapter].consumed = end;
        return (int)(end - start);
    }
    if (slot != SLOT || !timeout || !bulk_out) {
        bad_request = true;
        return -1;
    }
    *data = reply;
    return (int)sizeof reply;
}

static void reset(u16 xid) {
    memset(registers, 0, sizeof registers);
    memset(reply, 0, sizeof reply);
    writes = 0;
    bulk_out = bad_request = corrupt = cable_mode = false;
    for (u32 adapter = 0; adapter < 2; adapter++) {
        u8 *pla = registers[adapter][1];
        u16 version = adapter ? 0x6010 : xid;
        memcpy(pla + 0xc000, mac[adapter], sizeof mac[adapter]);
        pla[0xe612] = (u8)version;
        pla[0xe613] = (u8)(version >> 8);
        pla[0xe004] = pla[0xe84f] = pla[0xe908] = 2;
    }
}

static bool check(u16 product, u16 xid, u8 fifo, bool malformed) {
    reset(xid);
    corrupt = malformed;
    const char *failure = rtl815x_packet_test(SLOT, product);
    return (malformed ? failure && !strcmp(failure, "invalid Realtek RX length") : !failure) &&
           !bad_request && bulk_out && registers[0][1][0xe61a] == fifo &&
           !(registers[0][1][MAC_CR] & 12);
}

static bool check_cable(CableFault fault, const char *expected) {
    reset(0x4c10);
    memset(cable, 0, sizeof cable);
    sent[0] = sent[1] = packet_sizes[0] = packet_sizes[1] = paired_batches = 0;
    number_count = 0;
    cable_mode = true;
    cable_fault = fault;
    const char *failure = rtl815x_pair_test(SLOT, OTHER_SLOT);
    if (bad_request || (registers[0][1][MAC_CR] & 12) || (registers[1][1][MAC_CR] & 12))
        return false;
    if (expected) return failure && !strcmp(failure, expected) && sent[0] == 256 && sent[1] == 8;
    return !failure && sent[0] == 512 && sent[1] == 512 && paired_batches == 64 &&
           packet_sizes[0] == 0xffff && packet_sizes[1] == 0xffff && number_count == 7 &&
           numbers[0] == 512 && numbers[1] == 294688 && numbers[2] == 1 &&
           numbers[3] == 512 && numbers[4] == 294688 && numbers[5] == 0;
}

int main(void) {
    if (!check(RTL8152_PRODUCT, 0x4c10, 0x40, false)) return 1;
    if (!check(RTL8153_PRODUCT, 0x5c20, 0, false)) return 2;
    if (!check(RTL8153_PRODUCT, 0x6010, 0, false) || registers[0][0][0xd437] != 3) return 3;
    if (!check(RTL8152_PRODUCT, 0x4c10, 0x40, true)) return 4;
    reset(0x5c20);
    if (!rtl815x_packet_test(SLOT, RTL8152_PRODUCT) || writes || bulk_out || bad_request) return 5;
    if (!check_cable(CABLE_OK, 0)) return 6;
    if (!check_cable(CORRUPT_PAYLOAD, "Ethernet payload mismatch")) return 7;
    if (!check_cable(DUPLICATE, "duplicate or stale sequence")) return 8;
    if (!check_cable(BAD_ORDER, "unexpected Ethernet sequence")) return 9;
    if (!check_cable(DROP, "USB RX failed or timed out")) return 10;
    puts("PASS: Realtek single-NIC exchange and 1024 bidirectional frames; payload, sequence, and loss checks");
    return 0;
}
