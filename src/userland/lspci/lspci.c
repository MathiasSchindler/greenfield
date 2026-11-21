#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: lspci\n");
        boot_exit(1);
    }
    for (usize i = 0;; i++) {
        BootPciInfo dev;
        i64 status = boot_call(BOOT_PCI_INFO, (usize)&dev, i);
        if (!status) boot_exit(0);
        if (status != 1) {
            if (status == BOOT_NO_SPACE) BOOT_WARN("lspci: inventory truncated\n");
            else BOOT_WARN("lspci: cannot read PCI inventory\n");
            boot_exit(1);
        }
        command_hex(dev.bus, 2);
        COMMAND_TEXT(":");
        command_hex(dev.slot, 2);
        COMMAND_TEXT(".");
        command_hex(dev.function, 1);
        COMMAND_TEXT(" ");
        command_hex(dev.vendor, 4);
        COMMAND_TEXT(":");
        command_hex(dev.device, 4);
        COMMAND_TEXT(" class=");
        command_hex(dev.class_code, 6);
        COMMAND_TEXT(" rev=");
        command_hex(dev.revision, 2);
        COMMAND_TEXT("\n");
    }
}
