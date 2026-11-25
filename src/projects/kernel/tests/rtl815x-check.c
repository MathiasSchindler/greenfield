#include "drivers/rtl815x.h"
#include "drivers/xhci.h"
#include "kernel.h"
#include <stdio.h>
#include <string.h>

enum { SLOT = 2, MAC_CR = 0xe813, RX_HEADER = 24, REPLY_BYTES = RX_HEADER + 64 };
static u8 registers[2][65536];
static u8 reply[2 * REPLY_BYTES];
static const u8 mac[] = {2, 1, 2, 3, 4, 5};
u64 clock_scale = BOOT_CLOCK_UNIT;
static u32 writes;
static bool bulk_out, bad_request, corrupt;

void serial_text(const char *text) { (void)text; }
void console_hex(u64 value, u32 width) { (void)value; (void)width; }
void console_byte(u8 byte) { (void)byte; }

bool xhci_rtl815x_control(u32 slot, u8 type, u8 request, u16 value, u16 index, void *data, u32 length) {
    bool read = type == 0xc0;
    if (slot != SLOT || request != 5 || (!read && type != 0x40) || (value & 3) ||
        (length != 4 && (!read || value != 0xc000 || length != 8)) ||
        (index & 0xfe00u) || (read && (index & 255))) {
        bad_request = true;
        return false;
    }
    u8 *reg = registers[index >> 8 & 1] + value;
    if (read) memcpy(data, reg, length);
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

int xhci_rtl815x_send(u32 slot, const void *data, u32 length, u64 timeout) {
    const u8 *tx = data;
    if (slot != SLOT || length != 68 || !timeout || bulk_out || (registers[1][MAC_CR] & 12) != 12 ||
        memcmp(tx, "\x3c\0\0\xc0\0\0\0\0" "\xff\xff\xff\xff\xff\xff", 14) ||
        memcmp(tx + 14, mac, sizeof mac) || memcmp(tx + 20, "\x88\xb5" "GFRTL1\x01", 9)) {
        bad_request = true;
        return -1;
    }
    bulk_out = true;
    for (usize i = 0; i < sizeof reply; i += REPLY_BYTES) {
        reply[i] = 64;
        u8 *frame = reply + i + RX_HEADER;
        memcpy(frame, mac, sizeof mac);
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
    bulk_out = bad_request = corrupt = false;
    memcpy(registers[1] + 0xc000, mac, sizeof mac);
    registers[1][0xe612] = (u8)xid;
    registers[1][0xe613] = (u8)(xid >> 8);
    registers[1][0xe004] = registers[1][0xe84f] = registers[1][0xe908] = 2;
}

static bool check(u16 product, u16 xid, u8 fifo, bool malformed) {
    reset(xid);
    corrupt = malformed;
    const char *failure = rtl815x_packet_test(SLOT, product);
    return (malformed ? failure && !strcmp(failure, "invalid Realtek RX length") : !failure) &&
           !bad_request && bulk_out && registers[1][0xe61a] == fifo &&
           !(registers[1][MAC_CR] & 12);
}

int main(void) {
    if (!check(RTL8152_PRODUCT, 0x4c10, 0x40, false)) return 1;
    if (!check(RTL8153_PRODUCT, 0x5c20, 0, false)) return 2;
    if (!check(RTL8153_PRODUCT, 0x6010, 0, false) || registers[0][0xd437] != 3) return 3;
    if (!check(RTL8152_PRODUCT, 0x4c10, 0x40, true)) return 4;
    reset(0x5c20);
    if (!rtl815x_packet_test(SLOT, RTL8152_PRODUCT) || writes || bulk_out || bad_request) return 5;
    puts("PASS: Realtek USB chip initialization, bounded packet exchange, and malformed RX");
    return 0;
}
