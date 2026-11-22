#include "../commands.h"

static void erase(void) { COMMAND_TEXT("\b \b"); }

BOOT_MAIN void _start(const BootArgs *args) {
    if (args->count != 2) {
        BOOT_WARN("usage: edit FILE\n");
        boot_exit(1);
    }
    BootFile file;
    command_file_name(&file, args->word[1]);
    i64 size = boot_call(BOOT_FILE_READ, (usize)&file, sizeof file);
    if (size < 0 && size != BOOT_NOT_FOUND) { command_file_error(size); boot_exit(1); }
    usize used = size < 0 ? 0 : (usize)size;
    COMMAND_TEXT("edit: .save .quit .print .undo .clear; double a leading dot for literal text\n");
    for (;;) {
        char line[BOOT_FILE_MAX + 1];
        usize len = 0;
        bool overflow = false;
        COMMAND_TEXT("edit> ");
        for (;;) {
            int ch = command_read();
            if (ch == 3 || ch == 4) { COMMAND_TEXT("\nedit: discarded\n"); boot_exit(1); }
            if (ch == '\n') break;
            if (overflow) continue;
            if (ch == '\b' || ch == 127) {
                if (len) { len--; erase(); }
            } else if (ch >= ' ' && ch <= '~') {
                if (len == BOOT_FILE_MAX) { overflow = true; continue; }
                line[len++] = (char)ch;
                command_write(line + len - 1, 1);
            }
        }
        COMMAND_TEXT("\n");
        if (overflow) { BOOT_WARN("edit: line full\n"); continue; }
        line[len] = 0;
        if (command_is(line, ".save")) {
            i64 status = boot_call(BOOT_FILE_STORE, (usize)&file, used);
            if (status < 0) { command_file_error(status); continue; }
            COMMAND_TEXT("edit: saved\n");
            boot_exit(0);
        }
        if (command_is(line, ".quit")) { COMMAND_TEXT("edit: discarded\n"); boot_exit(0); }
        if (command_is(line, ".print")) {
            command_write(file.data, used);
            if (used && file.data[used - 1] != '\n') COMMAND_TEXT("\n");
            continue;
        }
        if (command_is(line, ".clear")) { used = 0; continue; }
        if (command_is(line, ".undo")) {
            if (used && file.data[used - 1] == '\n') used--;
            while (used && file.data[used - 1] != '\n') used--;
            continue;
        }
        usize at = len >= 2 && line[0] == '.' && line[1] == '.' ? 1 : 0;
        if (len - at + 1 > BOOT_FILE_MAX - used) { BOOT_WARN("edit: file full\n"); continue; }
        for (; at < len; at++) file.data[used++] = (u8)line[at];
        file.data[used++] = '\n';
    }
}
