#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    bool numbered = args->count > 1 && command_is(args->word[1], "-n");
    u32 first = numbered ? 2u : 1u;
    if (args->count > first && command_is(args->word[first], "--")) first++;
    if (args->count <= first) {
        BOOT_WARN("usage: cat [-n] FILE ...\n");
        boot_exit(1);
    }
    BootFile file;
    bool failed = false;
    u64 number = 0;
    bool start = true;
    for (u32 i = first; i < args->count; i++) {
        command_file_name(&file, args->word[i]);
        i64 len = boot_call(BOOT_FILE_READ, (usize)&file, sizeof file);
        if (len < 0) {
            command_file_error(len);
            failed = true;
        } else if (!numbered) command_write(file.data, (usize)len);
        else for (usize at = 0; at < (usize)len;) {
            if (start) { command_decimal(++number); COMMAND_TEXT("  "); }
            usize end = at;
            while (end < (usize)len && file.data[end] != '\n') end++;
            start = end < (usize)len;
            if (start) end++;
            command_write(file.data + at, end - at);
            at = end;
        }
    }
    boot_exit(failed ? 1 : 0);
}
