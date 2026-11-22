#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    bool sizes = args->count == 2 && command_is(args->word[1], "-l");
    if (args->count != 1 && !sizes) {
        BOOT_WARN("usage: ls [-l]\n");
        boot_exit(1);
    }
    BootFile file;
    for (usize i = 0; i < BOOT_FILE_SLOTS; i++) {
        i64 len = boot_call(BOOT_FILE_LIST, (usize)file.name, i);
        if (len < 0) {
            BOOT_WARN("cannot list files\n");
            boot_exit(1);
        }
        if (len) {
            if (sizes) {
                i64 bytes = boot_call(BOOT_FILE_READ, (usize)&file, sizeof file);
                if (bytes < 0) { command_file_error(bytes); boot_exit(1); }
                command_decimal((u64)bytes);
                COMMAND_TEXT(" ");
            }
            command_write(file.name, (usize)len);
            command_write("\n", 1);
        }
    }
    boot_exit(0);
}
