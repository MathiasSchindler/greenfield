#include "rtl815x.h"
#include "kernel.h"

enum {
    MII_BMCR = 0xa400, MII_ADVERTISE = 0xa408, MII_CTRL1000 = 0xa412,
    BMCR_LOOPBACK = 0x4000, BMCR_AUTONEG = 0x1000, BMCR_POWERDOWN = 0x0800,
    BMCR_ISOLATE = 0x0400, BMCR_RESTART = 0x0200,
    ADVERTISE_10_100 = 0x01e1, ADVERTISE_1000_HALF = 0x0100, ADVERTISE_1000_FULL = 0x0200,
};

const char *rtl8153_start(u32 slot, u16 xid) {
    enum {
        PLA_BOOT = 0xe004, USB_U2P3 = 0xb460, USB_POWER = 0xd80a, USB_STATUS = 0xd81a,
        USB_BMU = 0xd4b0, USB_LPM = 0xcfd8, USB_TOLERANCE = 0xd490,
        USB_MSC_TIMER = 0xcbfc, USB_RX_EARLY_TIMEOUT = 0xd42c, USB_RX_EARLY_SIZE = 0xd42e,
        USB_RX_AGG_TIMER = 0xd432, PLA_TX_PACKET = 0xe615, PLA_DMY_REG0 = 0xc0b0, ECM_ALDPS = 2,
    };
    bool b = xid == 0x6000 || xid == 0x6010;
    if (!b && xid != 0x5c00 && xid != 0x5c10 && xid != 0x5c20 && xid != 0x5c30)
        return "unsupported RTL8153 XID";

    if (xid == 0x5c20 && !rtl815x_change(slot, RTL815X_PLA, PLA_DMY_REG0, 1, ECM_ALDPS, 0))
        return "RTL8153 could not disable ECM PHY power saving";
    if (!rtl815x_wait(slot, RTL815X_PLA, PLA_BOOT, 2, 2, 2, 2000000000) ||
        !rtl815x_change(slot, RTL815X_USB, USB_POWER, 2, 9, 0) ||
        !rtl815x_change(slot, RTL815X_USB, USB_STATUS, 2, 1, 0) ||
        !rtl815x_change(slot, RTL815X_USB, USB_U2P3, 2, 1, 0) ||
        !rtl815x_phy_change(slot, 0xa430, 4, 0))
        return "RTL8153 power setup failed";
    if (b ? (!rtl815x_change(slot, RTL815X_USB, USB_LPM, 2, 1, 0) ||
             !rtl815x_write(slot, RTL815X_USB, USB_MSC_TIMER, 2, 0x0fff)) :
            (!rtl815x_write(slot, RTL815X_USB, USB_TOLERANCE, 4, 0) ||
             !rtl815x_write(slot, RTL815X_USB, USB_TOLERANCE + 4, 2, 0)))
        return "RTL8153 low-power setup failed";

    if (!rtl815x_change(slot, RTL815X_PLA, RTL815X_RX_GATE, 2, 0, 8) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_RCR, 4, 0xf, 0) ||
        !rtl815x_reset(slot) ||
        !rtl815x_change(slot, RTL815X_USB, USB_BMU, 1, 3, 0) ||
        !rtl815x_change(slot, RTL815X_USB, USB_BMU, 1, 0, 3) ||
        !rtl815x_leave_oob(slot) || !rtl815x_reset(slot))
        return "RTL8153 MAC or USB FIFO reset failed";
    if (!rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO0, 4, 0x00080002) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO1, 2, 0xa0) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO2, 2, 0x110) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_TX_FIFO, 4, 0x01000008) ||
        !rtl815x_write(slot, RTL815X_PLA, PLA_TX_PACKET, 1, 96) ||
        !rtl815x_write(slot, RTL815X_USB, USB_RX_EARLY_TIMEOUT, 2, b ? 1264 / 8 : 250000 / 8) ||
        !rtl815x_write(slot, RTL815X_USB, USB_RX_EARLY_SIZE, 2,
                       (RTL815X_BULK_BYTES - 1518 - 24) / (b ? 8u : 4u)) ||
        (b && !rtl815x_write(slot, RTL815X_USB, USB_RX_AGG_TIMER, 2, 250000 / 8)))
        return "RTL8153 FIFO setup failed";
    if (!rtl815x_phy_change(slot, MII_ADVERTISE, 0x001f, ADVERTISE_10_100) ||
        !rtl815x_phy_change(slot, MII_CTRL1000, ADVERTISE_1000_HALF, ADVERTISE_1000_FULL) ||
        !rtl815x_phy_change(slot, MII_BMCR, BMCR_LOOPBACK | BMCR_POWERDOWN | BMCR_ISOLATE,
                            BMCR_AUTONEG | BMCR_RESTART))
        return "RTL8153 could not advertise gigabit and restart autonegotiation";
    u32 advertised;
    if (!rtl815x_phy_read(slot, MII_CTRL1000, &advertised) || advertised == 0xffffu)
        return "RTL8153 could not read back gigabit advertisement";
    if (!(advertised & ADVERTISE_1000_FULL))
        serial_text("kernel: RTL8153 gigabit advertisement did not stick at startup\n");
    return 0;
}
