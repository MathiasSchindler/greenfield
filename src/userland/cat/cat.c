#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count < 2) {
        BOOT_WARN("usage: cat FILE ...\n");
        boot_exit(1);
    }
    BootFile file;
    bool failed = false;
    for (u32 i = 1; i < args->count; i++) {
        for (usize j = 0; j < BOOT_WORD; j++) file.name[j] = args->word[i][j];
        i64 len = boot_call(BOOT_FILE_READ, (usize)&file, sizeof file);
        if (len < 0) {
            command_file_error(len);
            failed = true;
        } else command_write(file.data, (usize)len);
    }
    boot_exit(failed ? 1 : 0);
}
