#include "kernel_boot.h"

_Noreturn __attribute__((section(".text.start"))) void _start(void) {
    static const BootArgs shell = {.count = 1, .word = {"shell"}};
    volatile usize marker = 0x1234;
    BOOT_PRINT("init: starting shell\n");
    if (boot_call(BOOT_RUN, (usize)&shell, sizeof shell) != 0 || marker != 0x1234) {
        BOOT_PRINT("init: shell failed\n");
        boot_exit(1);
    }
    BOOT_PRINT("init: shell exited\n");
    boot_exit(0);
}
