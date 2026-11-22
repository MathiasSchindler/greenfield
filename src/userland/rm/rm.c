#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    bool ask = args->count > 1 && command_is(args->word[1], "-i");
    u32 first = ask ? 2u : 1u;
    if (args->count > first && command_is(args->word[first], "--")) first++;
    if (args->count <= first) {
        BOOT_WARN("usage: rm [-i] FILE ...\n");
        boot_exit(1);
    }
    bool failed = false;
    for (u32 i = first; i < args->count; i++) {
        const char *name = args->word[i];
        if (ask) {
            COMMAND_TEXT("remove ");
            command_write(name, command_length(name));
            COMMAND_TEXT("? [y/N] ");
            int answer = command_read();
            if (answer == 3 || answer == 4) { COMMAND_TEXT("\n"); boot_exit(1); }
            if (answer != '\n') {
                int end = command_read();
                if (end != '\n') answer = 0;
                while (end != '\n' && end != 3 && end != 4) end = command_read();
                if (end != '\n') { COMMAND_TEXT("\n"); boot_exit(1); }
            }
            COMMAND_TEXT("\n");
            if (answer != 'y' && answer != 'Y') continue;
        }
        i64 status = boot_call(BOOT_FILE_REMOVE, (usize)name, BOOT_WORD);
        if (status < 0) { command_file_error(status); failed = true; }
    }
    boot_exit(failed ? 1 : 0);
}
