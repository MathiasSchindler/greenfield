#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 1) {
        BOOT_WARN("usage: ls\n");
        boot_exit(1);
    }
    char name[BOOT_WORD];
    for (usize i = 0; i < BOOT_FILE_SLOTS; i++) {
        i64 len = boot_call(BOOT_FILE_LIST, (usize)name, i);
        if (len < 0) {
            BOOT_WARN("cannot list files\n");
            boot_exit(1);
        }
        if (len) {
            command_write(name, (usize)len);
            command_write("\n", 1);
        }
    }
    boot_exit(0);
}
