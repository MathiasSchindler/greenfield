#include "drivers/rtl8168.h"

static u32 pci[64] = {
    [0x04 / 4] = 0x00100007, [0x10 / 4] = 0x0000d001, [0x18 / 4] = 0xfcc04004,
    [0x20 / 4] = 0xfcc00004, [0x2c / 4] = 0x372817aa, [0x34 / 4] = 0x40,
    [0x40 / 4] = 0x5001, [0x50 / 4] = 0x6005, [0x60 / 4] = 0x7010, [0x70 / 4] = 0x11,
};
static bool invalid_read;

u32 pci_read32(const PciDevice *dev, usize offset) {
    (void)dev;
    if (offset >= sizeof pci || offset % 4) {
        invalid_read = true;
        return (u32)-1;
    }
    return pci[offset / 4];
}

static u32 model_registers[64];
static u8 *const model = (u8 *)model_registers;
static u64 ticks;
static u64 phy_wake, phy_restart;
static u8 negotiated_link;
#ifdef UEFI_RTL8168_NET
enum { TX_SLOTS = 32, RX_SLOTS = 64 };
static u32 driver_messages;

void serial_text(const char *text) {
    (void)text;
    driver_messages++;
}
void console_hex(u64 value, u32 width) {
    (void)value;
    (void)width;
}
#else
enum { TX_SLOTS = 4, RX_SLOTS = 4 };
static u32 kicks, bursts, short_frames, full_frames, tx_head, rx_head;
static bool bulk, corrupt_bulk, drop_first_short;
static bool tx_stall, rx_stall;
#endif
static bool ocp_timeout, ocp_unreadable;
static bool reset_stall, armed, sent, bad_dma;

typedef struct TestDescriptor {
    u32 status, options;
    u64 address;
} TestDescriptor;

static void *ring(usize offset) {
    return (void *)(usize)((u64)model_registers[offset / 4 + 1] << 32 | model_registers[offset / 4]);
}

void pci_write16(const PciDevice *dev, usize offset, u16 value) {
    (void)dev;
    if (offset != 4) { invalid_read = true; return; }
    if (value & 4) {
        TestDescriptor *tx = ring(0x20), *rx = ring(0xe4);
        if (!tx || !rx || (usize)tx % 256 || (usize)rx % 256 ||
            (value & 0x402) != 0x402 || !armed ||
            model[0x37] || model[0x3c] || model[0x3d] ||
            tx[0].status || tx[TX_SLOTS - 1].status != 0x40000000u || rx[0].status != 0x80000800u ||
            rx[RX_SLOTS - 1].status != 0xc0000800u || rx[RX_SLOTS].status || rx[RX_SLOTS].address) bad_dma = true;
    }
    pci[1] = (pci[1] & 0xffff0000u) | value;
}

static u64 model_now(void) {
    ticks += (pci[1] & 4) ? 100000 : 10000000;
    u32 *ocp = &model_registers[0xb8 / 4];
    if (*ocp == 0x52000000u && !ocp_timeout) {
        if (ocp_unreadable) *ocp = (u32)-1;
        else *ocp = 0xd2001c00u;
    } else if (*ocp == 0xd2001400u) {
        phy_wake = ticks;
        *ocp = 0x52001400u;
    } else if (*ocp == 0xd2001200u) {
        if (!phy_wake || ticks - phy_wake < 20000000 || (pci[1] & 4)) bad_dma = true;
        phy_restart = ticks;
        *ocp = 0x52001200u;
    }
    if (phy_restart && ticks - phy_restart >= 2500000000ull) model[0x6c] = negotiated_link;
    if (model[0x37] == 0x10) {
        if (!reset_stall || !sent) {
            if (pci[1] & 4) bad_dma = true;
            model[0x37] = 0;
            model[0x38] = 0;
#ifdef UEFI_RTL8168_NET
            model_registers[0] = model_registers[1] = 0;
            model_registers[0x40 / 4] = 0x54100000;
#endif
            armed = true;
        }
    }
#ifdef UEFI_RTL8168_TEST
    else if (model[0x38] == 0x40 && !tx_stall) {
        TestDescriptor *tx = ring(0x20), *rx = ring(0xe4);
        if (!tx || !rx || !(pci[1] & 4) || model[0x37] != 0x0c) {
            bad_dma = true;
            return ticks;
        }
        u32 bytes = tx[tx_head].status & 0x3fffu, slots = 0;
        bool small = bytes == 60;
        while (slots < 4 && (tx[(tx_head + slots) % 4].status & 0x80000000u)) slots++;
        if (!slots || (small && slots != 1) || (!small && (!bulk || bytes != BOOT_RTL8168_LOAD_FRAME_BYTES)))
            bad_dma = true;
        for (u32 i = 0; i < slots; i++) {
            u32 slot = (tx_head + i) % 4;
            const u8 *request = (const u8 *)(usize)tx[slot].address;
            u32 desc = 0xb0000000u | bytes | (slot == 3 ? 0x40000000u : 0);
            if (tx[slot].status != desc || (i && tx[slot].address == tx[(slot + 3) % 4].address) ||
                request[0] != 0xff || request[5] != 0xff || request[6] != 2 ||
                request[12] != 0x88 || request[13] != 0xb5 || request[14] != 'G' ||
                request[19] != '1' || request[20] != 1 || (small && request[59])) bad_dma = true;
            tx[slot].status &= 0x7fffffffu;
        }
        u32 replies = rx_stall || (small && drop_first_short && !short_frames) ? 0 : (bulk ? slots : 2);
        for (u32 i = 0; i < replies; i++) {
            u32 tx_slot = (tx_head + (bulk ? slots - 1 - i : 0)) % 4;
            const u8 *request = (const u8 *)(usize)tx[tx_slot].address;
            if (rx[rx_head].status != (rx_head == 3 ? 0xc0000800u : 0x80000800u)) bad_dma = true;
            u8 *reply = (u8 *)(usize)rx[rx_head].address;
            for (usize n = 0; n < bytes; n++) reply[n] = request[n];
            for (usize n = 0; n < 6; n++) reply[n] = request[6 + n];
            reply[6] = 4;
            reply[20] = 2;
            if (!i && !bulk) reply[21] ^= 1;
            if (!i && slots > 1 && corrupt_bulk) reply[bytes - 1] ^= 1;
            rx[rx_head].status = 0x30000000u | (bytes + 4);
            rx_head = (rx_head + 1) % 4;
        }
        tx_head = (tx_head + slots) % 4;
        if (small) short_frames += slots;
        else full_frames += slots;
        model[0x38] = 0;
        kicks++;
        if (slots > 1) bursts++;
        sent = true;
    }
#endif
    return ticks;
}

#ifdef UEFI_RTL8168_TEST
static i64 exchange_with(const PciDevice *dev, u8 phy, BootRtl8168Load *load) {
    BootRtl8168Info info;
    for (usize i = 0; i < 64; i++) model_registers[i] = 0;
    model_registers[0x40 / 4] = 0x54100000;
    model[0] = 2;
    phy_wake = phy_restart = 0;
    negotiated_link = phy;
    kicks = bursts = short_frames = full_frames = tx_head = rx_head = 0;
    bulk = load != 0;
    armed = sent = false;
    rtl8168_read_pci(dev, &info);
    return rtl8168_packet_test(dev, model, &info, model_now, load);
}

static i64 exchange(const PciDevice *dev, u8 phy) { return exchange_with(dev, phy, 0); }
#else
static int wired(const PciDevice *dev) {
    BootRtl8168Info info;
    rtl8168_read_pci(dev, &info);
    model_registers[0x40 / 4] = 0x54100000;
    model_registers[0] = 0x56341202;
    model_registers[1] = 0x00009a78;
    pci[0x68 / 4] = 1u << 21;
    if (rtl8168_start(dev, model, &info, model_now) != BOOT_RTL8168_TEST_PCI || (pci[1] & 4)) return 32;
    pci[0x68 / 4] = 0;
    rtl8168_read_pci(dev, &info);
    if (rtl8168_start(dev, model, &info, model_now) || !rtl8168_active() || rtl8168_link() ||
        !phy_restart || (model_registers[0x44 / 4] & 0xf) != 0xa ||
        model_registers[0] != 0x56341202 || model_registers[1] != 0x00009a78) return 33;
    u8 mac[6] = {0};
    if (!rtl8168_open(mac) || mac[0] != 2) return 34;
    u32 generation = rtl8168_generation();
    model[0x6c] = negotiated_link = 0x13;
    if (!rtl8168_link() || rtl8168_generation() == generation) return 35;
    generation = rtl8168_generation();
    model[0x3e] = 0x20;
    u32 changed = rtl8168_generation();
    model[0x3e] = model[0x3f] = 0;
    if (changed == generation || !rtl8168_link() || changed != rtl8168_generation()) return 36;

    TestDescriptor *tx = ring(0x20), *rx = ring(0xe4);
    u8 head[14] = {0xff}, tail[] = {7, 8, 9};
    for (usize i = 0; i < TX_SLOTS; i++)
        if (rtl8168_queue(head, sizeof head, tail, sizeof tail) != 17) return 37;
    head[0] = tail[0] = 0;
    const u8 *packet = (const u8 *)(usize)tx[0].address;
    if (packet[0] != 0xff || packet[14] != 7 || packet[16] != 9 || packet[17] || packet[59] ||
        tx[0].status != 0xb000003cu || tx[TX_SLOTS - 1].status != 0xf000003cu) return 38;
    if (rtl8168_queue(head, sizeof head, 0, 0) != BOOT_NO_SPACE || rtl8168_tx_ready()) return 39;
    rtl8168_kick();
    if (model[0x38] != 0x40) return 40;
    model[0x38] = 0;
    tx[0].status &= 0x7fffffffu;
    if (!rtl8168_device.ready() || !rtl8168_device.tx_ready() || !rtl8168_device.service(ticks) ||
        rtl8168_device.stat(BOOT_NET_TX_COMPLETED) != 1 || model[0x38] != 0x40) return 41;
    model[0x38] = 0;
    if (rtl8168_device.write(head, sizeof head) != 14 || model[0x38] != 0x40 ||
        packet[0] || packet[14]) return 41;

    rx[0].status = 0x30000000u | (1u << 21) | 64u;
    rx[1].status = 0x30000000u | 64u;
    u8 *frame;
    if (!rtl8168_rx_ready() || rtl8168_rx_peek(&frame) != 60 || frame != (u8 *)(usize)rx[1].address ||
        rx[0].status != 0x80000800u) return 42;
    rtl8168_rx_release();
    if (rtl8168_rx_ready() || rx[1].status != 0x80000800u) return 43;
    for (u32 i = 2; i < 2 * RX_SLOTS; i++) {
        u32 slot = i % RX_SLOTS;
        u32 end = slot == RX_SLOTS - 1 ? 0x40000000u : 0;
        rx[slot].status = end | 0x30000040u;
        if (!rtl8168_rx_ready() || rtl8168_rx_peek(&frame) != 60 ||
            frame != (u8 *)(usize)rx[slot].address) return 45;
        rtl8168_rx_release();
        if (rx[slot].status != (end | 0x80000800u)) return 46;
    }
    if (rtl8168_stat(BOOT_NET_RX_ACCEPTED) != 2 * RX_SLOTS - 1 ||
        rtl8168_stat(BOOT_NET_RX_REJECTED) != 1 || rtl8168_rx_ready()) return 47;
#ifdef UEFI_RTL8168_RX_LOAN
    u8 loans[8];
    for (u32 i = 0; i < 8; i++) {
        rx[i].status = 0x30000040u;
        if (rtl8168_rx_peek(&frame) != 60) return 55;
        frame[0] = (u8)(i + 1);
        loans[i] = rtl8168_rx_take();
        if (!loans[i] || rtl8168_rx_data(loans[i]) != frame ||
            rx[i].address == (usize)frame || rx[i].status != 0x80000800u) return 56;
    }
    rx[8].status = 0x30000040u;
    if (rtl8168_rx_peek(&frame) != 60 || rtl8168_rx_take() || rx[8].status != 0x30000040u) return 57;
    rtl8168_rx_release();
#endif
    model[0x38] = 0;
    u64 retry = rtl8168_deadline();
    if (!rtl8168_service(retry - 1) || model[0x38] ||
        !rtl8168_service(retry) || model[0x38] != 0x40 || rtl8168_deadline() <= retry) return 50;
    model[0x38] = 0;
    if (!rtl8168_service(rtl8168_deadline() - 1) || model[0x38]) return 51;
    if (rtl8168_service(rtl8168_deadline()) || rtl8168_active() || (pci[1] & 4) ||
        rtl8168_stat(BOOT_NET_TX_RESETS) != 1 || bad_dma || invalid_read) return 44;
    rtl8168_retry_stopped_tx();
    if (!rtl8168_open(mac) || mac[0] != 2 || mac[5] != 0x9a ||
        rtl8168_deadline() || model_registers[0] != 0x56341202u) return 48;
#ifdef UEFI_RTL8168_RX_LOAN
    for (u32 i = 0; i < 8; i++) {
        const u8 *held = rtl8168_rx_data(loans[i]);
        if (held[0] != i + 1) return 58;
        for (u32 j = 0; j < RX_SLOTS; j++) if (rx[j].address == (usize)held) return 59;
        rtl8168_rx_return(loans[i]);
    }
    rx[0].status = 0x30000040u;
    if (rtl8168_rx_peek(&frame) != 60) return 60;
    u8 reused = rtl8168_rx_take();
    if (!reused) return 61;
    rtl8168_rx_return(reused);
#endif
    if (rtl8168_queue(head, sizeof head, 0, 0) != 14) return 52;
    model[0x38] = 0;
    if (!rtl8168_service(rtl8168_deadline()) || model[0x38] != 0x40) return 53;
    tx[0].status &= 0x7fffffffu;
    if (!rtl8168_service(rtl8168_deadline()) || rtl8168_deadline() ||
        rtl8168_stat(BOOT_NET_TX_COMPLETED) != 2) return 54;
#ifdef UEFI_RTL8168_TX_SG
    u8 body[60] = {17};
    NetDmaSpan parts[] = {{(usize)body, 31}, {(usize)(body + 31), 29}};
    for (u32 i = 1; i < TX_SLOTS - 1; i++)
        if (rtl8168_queue(head, sizeof head, 0, 0) != 14) return 62;
    if (rtl8168_queue_loan(head, sizeof head, 0, sizeof body, parts, 2, body) != BOOT_UNSUPPORTED ||
        rtl8168_queue_loan(head, sizeof head, body, sizeof body, parts, 2, body) != 74 ||
        rtl8168_loan_busy((usize)body, sizeof body) ||
        ((const u8 *)(usize)tx[TX_SLOTS - 1].address)[sizeof head] != 17) return 63;
    for (u32 i = 1; i < TX_SLOTS; i++) tx[i].status &= 0x7fffffffu;
    if (!rtl8168_service(ticks) || rtl8168_stat(BOOT_NET_TX_COMPLETED) != TX_SLOTS + 1) return 64;
    for (u32 i = 0; i < TX_SLOTS - 1; i++) {
        if (rtl8168_queue(head, sizeof head, 0, 0) != 14) return 65;
        tx[i].status &= 0x7fffffffu;
    }
    if (!rtl8168_service(ticks)) return 66;
    u64 completed = rtl8168_stat(BOOT_NET_TX_COMPLETED);
    if (rtl8168_queue_loan(head, sizeof head, 0, sizeof body, parts, 2, body) != 74 ||
        tx[TX_SLOTS - 1].status != 0xe000000eu || tx[0].status != 0x8000001fu ||
        tx[1].status != 0x9000001du || tx[0].address != parts[0].addr || tx[1].address != parts[1].addr ||
        rtl8168_stat(BOOT_NET_DMA_BYTES) != sizeof body) return 67;
    tx[TX_SLOTS - 1].status &= 0x7fffffffu;
    tx[0].status &= 0x7fffffffu;
    if (!rtl8168_service(ticks) || rtl8168_stat(BOOT_NET_TX_COMPLETED) != completed ||
        !rtl8168_loan_busy((usize)body, 1)) return 68;
    rtl8168_wait_loan();
    if (rtl8168_tx_wake_pending()) return 69;
    tx[1].status &= 0x7fffffffu;
    if (!rtl8168_service(ticks) || rtl8168_stat(BOOT_NET_TX_COMPLETED) != completed + 1 ||
        rtl8168_loan_busy((usize)body, sizeof body) || !rtl8168_tx_wake_pending() ||
        !rtl8168_tx_ready() || rtl8168_tx_wake_pending()) return 70;
#endif
    u32 messages = driver_messages;
    rx[RX_SLOTS].status = 0x3201c020u;
    if (rtl8168_rx_peek(&frame) != BOOT_NOT_FOUND || rtl8168_rx_ready() || rtl8168_active() ||
        (pci[1] & 4) || rtl8168_stat(BOOT_NET_RX_RING_FAULTS) != 1 || driver_messages != messages + 1 ||
        rtl8168_stat(BOOT_NET_TX_RESETS) != 1 || !rtl8168_stop() || bad_dma || invalid_read) return 49;
    rtl8168_retry_stopped_tx();
    if (rtl8168_active()) return 49;
    return 0;
}
#endif

int main(void) {
    PciDevice dev = {.class_code = 0x020000, .vendor = 0x10ec, .device = 0x8139, .bus = 8, .revision = 0x15};
    if (rtl8168_matches(&dev)) return 1;
    dev.device = 0x8168;
    if (!rtl8168_matches(&dev)) return 2;
    BootRtl8168Info info;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_PCI_ONLY || info.bar2 != 0xfcc04000 ||
        info.bus != 8 || info.pci_command != 7 || info.power != 0 ||
        info.subsystem_vendor != 0x17aa || info.subsystem_device != 0x3728 ||
        info.msi != 0x50 || info.pcie != 0x60 || info.msix != 0x70) return 3;

    u32 registers[64] = {[0x40 / 4] = 0x54100000};
    u8 *mmio = (u8 *)registers;
    mmio[0] = 2;
    mmio[5] = 0xaa;
    mmio[0x37] = 0x0c;
    mmio[0x6c] = 0x13;
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_REGISTERS || info.xid != 0x541 ||
        info.mac[0] != 2 || info.mac[5] != 0xaa || info.chip_command != 0x0c || info.phy_status != 0x13 ||
        info.link != (BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP |
                      BOOT_RTL8168_SPEED_1000 | BOOT_RTL8168_LINK_FULL)) return 4;
    static const struct { u8 phy, link; } links[] = {
        {0x6b, BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP | BOOT_RTL8168_SPEED_100 | BOOT_RTL8168_LINK_FULL},
        {0x06, BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP | BOOT_RTL8168_SPEED_10},
        {0x12, BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP | BOOT_RTL8168_SPEED_1000 | BOOT_RTL8168_LINK_FULL},
        {0x09, BOOT_RTL8168_LINK_VALID},
        {0x1b, BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP},
        {0x03, BOOT_RTL8168_LINK_VALID | BOOT_RTL8168_LINK_UP},
        {0xff, 0},
    };
    for (usize i = 0; i < sizeof links / sizeof links[0]; i++) {
        mmio[0x6c] = links[i].phy;
        rtl8168_read_registers(mmio, &info);
        if (info.state != BOOT_RTL8168_REGISTERS || info.phy_status != links[i].phy ||
            info.link != links[i].link) return 12 + (int)i;
    }
    registers[0x40 / 4] = 0x53900000;
    rtl8168_read_pci(&dev, &info);
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_OTHER_XID || info.mac[0] || info.phy_status) return 5;
    registers[0x40 / 4] = (u32)-1;
    rtl8168_read_registers(mmio, &info);
    if (info.state != BOOT_RTL8168_UNREADABLE) return 6;

    pci[0x04 / 4] &= ~2u;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_MEM_OFF) return 7;
    pci[0x04 / 4] |= 2;
    pci[0x44 / 4] = 3;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_POWER || info.power != 3) return 8;
    pci[0x44 / 4] = 0;
    pci[0x70 / 4] |= 0x4000;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_POWER || info.power != BOOT_RTL8168_POWER_UNKNOWN) return 9;
    pci[0x70 / 4] = 0x11;
    pci[0x18 / 4] = 4;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_BAD_BAR) return 10;

    pci[0x18 / 4] = 0xfcc04004;
    dev.revision = 0x14;
    rtl8168_read_pci(&dev, &info);
    if (info.state != BOOT_RTL8168_LAYOUT || invalid_read) return 11;

    dev.revision = 0x15;
#ifdef UEFI_RTL8168_NET
    return wired(&dev);
#else
    pci[0x50 / 4] |= 1u << 16;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_PCI || armed || sent) return 25;
    pci[0x50 / 4] &= ~(1u << 16);
    pci[0x68 / 4] = 1u << 21;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_PCI || armed || sent || (pci[1] & 4)) return 26;
    pci[0x68 / 4] = 0;
    if (exchange(&dev, 0x12) || !phy_restart || !sent || (pci[1] & 4) || model[0x37] ||
        ((TestDescriptor *)ring(0xe4))[0].status != 0x80000800u) return 19;
    if (exchange(&dev, 0) != BOOT_RTL8168_TEST_LINK || !phy_restart || sent || (pci[1] & 4)) return 20;
    ocp_timeout = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_PHY || phy_restart || sent || (pci[1] & 4)) return 27;
    ocp_timeout = false;
    ocp_unreadable = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_PHY || phy_restart || sent || (pci[1] & 4)) return 28;
    ocp_unreadable = false;
    tx_stall = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_TX || (pci[1] & 4)) return 21;
    tx_stall = false;
    rx_stall = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_RX || !sent || (pci[1] & 4)) return 22;
    rx_stall = false;
    BootRtl8168Load load = {0};
    drop_first_short = true;
    if (exchange_with(&dev, 0x12, &load) || load.transmitted != BOOT_RTL8168_LOAD_FRAMES ||
        load.received != BOOT_RTL8168_LOAD_FRAMES || load.rx_descriptors != load.received ||
        !load.elapsed_ns || !load.ready || short_frames != 2 || full_frames != load.transmitted ||
        bursts != BOOT_RTL8168_LOAD_FRAMES / 4 || (pci[1] & 4)) return 29;
    drop_first_short = false;
    corrupt_bulk = true;
    load = (BootRtl8168Load){0};
    if (exchange_with(&dev, 0x12, &load) != BOOT_RTL8168_TEST_RX ||
        load.transmitted != 5 || load.received != 4 || load.rx_descriptors != 5 ||
        !load.elapsed_ns || bursts != 1 || kicks != 3 || (pci[1] & 4)) return 30;
    rx_stall = true;
    load = (BootRtl8168Load){0};
    if (exchange_with(&dev, 0x12, &load) != BOOT_RTL8168_TEST_PEER ||
        load.transmitted || load.received || load.ready || short_frames != 4 || full_frames || (pci[1] & 4)) return 31;
    rx_stall = false;
    reset_stall = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_STOP || (pci[1] & 4)) return 23;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_STOP || armed || sent || bad_dma || invalid_read) return 24;
    return 0;
#endif
}
