#include "../commands.h"

static void device_line(BootUsbInfo dev, bool mouse) {
    COMMAND_TEXT("xHCI ");
    command_hex(dev.bus, 2);
    COMMAND_TEXT(":");
    command_hex(dev.slot, 2);
    COMMAND_TEXT(".");
    command_hex(dev.function, 1);
    COMMAND_TEXT(" -> Root port ");
    command_decimal(dev.port);
    for (u32 route = dev.route; route; route >>= 4) {
        COMMAND_TEXT(" -> hub port ");
        command_decimal(route & 15);
    }
    if (mouse) COMMAND_TEXT(" -> boot mouse: ID ");
    else COMMAND_TEXT(" -> boot keyboard: ID ");
    command_hex(dev.vendor, 4);
    COMMAND_TEXT(":");
    command_hex(dev.product, 4);
    COMMAND_TEXT(" interface=");
    command_hex(dev.interface_class, 2);
    COMMAND_TEXT(":");
    command_hex(dev.subclass, 2);
    COMMAND_TEXT(":");
    command_hex(dev.protocol, 2);
    COMMAND_TEXT(" (");
    if (dev.speed == 2) COMMAND_TEXT("1.5");
    else if (dev.speed == 1) COMMAND_TEXT("12");
    else COMMAND_TEXT("480");
    COMMAND_TEXT(" Mb/s) (configured devices only)\n");
}

static void delta(i64 value) {
    if (value < 0) COMMAND_TEXT("-");
    command_decimal(value < 0 ? 0 - (u64)value : (u64)value);
}

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: lsusb\n");
        boot_exit(1);
    }
    BootUsbInput input;
    i64 status = boot_call(BOOT_USB_INFO, (usize)&input, sizeof input);
    if (status) {
        if (status == BOOT_NOT_FOUND) BOOT_WARN("lsusb: no USB devices enumerated by Greenfield\n");
        else BOOT_WARN("lsusb: cannot read USB inventory\n");
        boot_exit(1);
    }
    if (input.keyboard.port) device_line(input.keyboard, false);
    if (input.mouse.port) {
        device_line(input.mouse, true);
        COMMAND_TEXT("Mouse reports: ");
        command_decimal(input.mouse_reports);
        COMMAND_TEXT("; dx=");
        delta(input.mouse_x);
        COMMAND_TEXT("; dy=");
        delta(input.mouse_y);
        COMMAND_TEXT("; buttons=");
        command_decimal(input.mouse_buttons);
        COMMAND_TEXT("\n");
    }
    boot_exit(0);
}
