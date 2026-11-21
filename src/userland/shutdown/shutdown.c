#include "kernel_boot.h"

_Noreturn __attribute__((section(".text.start"))) void _start(void) {
    BOOT_PRINT("shutdown: powering off guest\n");
    boot_call(BOOT_SHUTDOWN, 0, 0);
    BOOT_PRINT("shutdown: power-off request rejected\n");
    boot_exit(1);
}
