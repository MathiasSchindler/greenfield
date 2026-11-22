#include "kernel_boot.h"

_Noreturn __attribute__((section(".text.start"))) void _start(void) {
    if (boot_call(BOOT_SHUTDOWN, 0, 0) == BOOT_UNSUPPORTED)
        BOOT_WARN("shutdown: physical power-off is not supported\n");
    else BOOT_WARN("shutdown: power-off request rejected\n");
    boot_exit(1);
}
