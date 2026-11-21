#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count < 2) {
        BOOT_WARN("usage: touch FILE ...\n");
        boot_exit(1);
    }
    command_files(args, BOOT_FILE_TOUCH);
}
