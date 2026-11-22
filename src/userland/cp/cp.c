#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 3) {
        BOOT_WARN("usage: cp SRC DST\n");
        boot_exit(1);
    }
    BootFile file;
    command_file_name(&file, args->word[1]);
    i64 len = boot_call(BOOT_FILE_READ, (usize)&file, sizeof file);
    if (len >= 0) {
        command_file_name(&file, args->word[2]);
        len = boot_call(BOOT_FILE_STORE, (usize)&file, (usize)len);
    }
    if (len < 0) command_file_error(len);
    boot_exit(len < 0 ? 1 : 0);
}
