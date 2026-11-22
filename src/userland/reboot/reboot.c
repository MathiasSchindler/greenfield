#include "kernel_boot.h"

BOOT_MAIN void _start(void) {
    i64 status = boot_call(BOOT_REBOOT, 0, 0);
    if (status == BOOT_UNSUPPORTED) BOOT_WARN("reboot: no supported reset register\n");
    else BOOT_WARN("reboot: reset did not complete\n");
    boot_exit(1);
}
