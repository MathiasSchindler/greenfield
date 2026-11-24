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
static bool ocp_timeout, ocp_unreadable;
static bool tx_stall, rx_stall, reset_stall, armed, sent, bad_dma;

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
            (value & 0x402) != 0x402 || !armed || !(model[0x6c] & 2) ||
            model[0x37] || model[0x3c] || model[0x3d] ||
            tx[0].status || tx[3].status != 0x40000000u || rx[0].status != 0x80000800u ||
            rx[3].status != 0xc0000800u) bad_dma = true;
    }
    pci[1] = (pci[1] & 0xffff0000u) | value;
}

static u64 model_now(void) {
    ticks += 10000000;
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
            armed = true;
        }
    } else if (model[0x38] == 0x40 && !tx_stall) {
        TestDescriptor *tx = ring(0x20), *rx = ring(0xe4);
        if (!tx || !rx || !(pci[1] & 4) || model[0x37] != 0x0c || tx[0].status != 0xb000003cu) {
            bad_dma = true;
            return ticks;
        }
        const u8 *request = (const u8 *)(usize)tx[0].address;
        if (request[0] != 0xff || request[5] != 0xff || request[6] != 2 ||
            request[12] != 0x88 || request[13] != 0xb5 || request[14] != 'G' ||
            request[19] != '1' || request[20] != 1 || request[59]) bad_dma = true;
        if (!rx_stall) for (usize i = 0; i < 2; i++) {
            u8 *reply = (u8 *)(usize)rx[i].address;
            for (usize n = 0; n < 60; n++) reply[n] = request[n];
            for (usize n = 0; n < 6; n++) reply[n] = request[6 + n];
            reply[6] = 4;
            reply[20] = 2;
            if (!i) reply[21] ^= 1;
            rx[i].status = 0x30000040u;
        }
        tx[0].status &= 0x7fffffffu;
        model[0x38] = 0;
        sent = true;
    }
    return ticks;
}

static i64 exchange(const PciDevice *dev, u8 phy) {
    BootRtl8168Info info;
    for (usize i = 0; i < 64; i++) model_registers[i] = 0;
    model_registers[0x40 / 4] = 0x54100000;
    model[0] = 2;
    phy_wake = phy_restart = 0;
    negotiated_link = phy;
    armed = sent = false;
    rtl8168_read_pci(dev, &info);
    return rtl8168_packet_test(dev, model, &info, model_now);
}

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
    reset_stall = true;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_STOP || (pci[1] & 4)) return 23;
    if (exchange(&dev, 0x12) != BOOT_RTL8168_TEST_STOP || armed || sent || bad_dma || invalid_read) return 24;
    return 0;
}
