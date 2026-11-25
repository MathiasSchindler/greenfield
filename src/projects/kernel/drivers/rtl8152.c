#include "rtl815x.h"

const char *rtl8152_start(u32 slot, u16 xid) {
    enum {
        USB_POWER = 0xd800, USB_RESUME = 0xd432, USB_TX_AGG = 0xd40a,
        USB_RX_THRESHOLD = 0xd40c, USB_TX_DMA = 0xd434,
        PLA_EEE_PLUS = 0xe080, PLA_PHY_POWER = 0xe84c,
    };
    if (xid != 0x4c00 && xid != 0x4c10 && xid != 0x4800) return "unsupported RTL8152 XID";
    if (!rtl815x_change(slot, RTL815X_USB, USB_POWER, 2, 0x0100, 0) ||
        !rtl815x_change(slot, RTL815X_USB, USB_RESUME, 2, 1, 0) ||
        !rtl815x_phy_change(slot, 0x2010, 0x8000, 0x0310) ||
        !rtl815x_change(slot, RTL815X_PLA, PLA_PHY_POWER, 2, 0, 0x00c0) ||
        !rtl815x_change(slot, RTL815X_PLA, PLA_EEE_PLUS, 2, 2, 0))
        return "RTL8152 power setup failed";

    if (!rtl815x_change(slot, RTL815X_PLA, RTL815X_RCR, 4, 0xf, 0) ||
        !rtl815x_change(slot, RTL815X_PLA, RTL815X_RX_GATE, 2, 0, 8) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_CR, 1, 0) ||
        !rtl815x_leave_oob(slot) || !rtl815x_reset(slot))
        return "RTL8152 MAC reset failed";
    if (!rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO0, 4, 0x00080002) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO1, 4, 0x38) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_RX_FIFO2, 4, 0x48) ||
        !rtl815x_write(slot, RTL815X_PLA, RTL815X_TX_FIFO, 4, 0x00400008) ||
        !rtl815x_write(slot, RTL815X_USB, USB_TX_AGG, 1, 3) ||
        !rtl815x_write(slot, RTL815X_USB, USB_RX_THRESHOLD, 4, 0x7a120180) ||
        !rtl815x_write(slot, RTL815X_USB, USB_TX_DMA, 4, 0x101))
        return "RTL8152 FIFO setup failed";
    return 0;
}
