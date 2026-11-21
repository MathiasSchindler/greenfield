#include "../commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    for (u32 i = 1; i < args->count; i++) {
        const char *word = args->word[i];
        usize len = 0;
        while (word[len]) len++;
        if (i != 1) command_write(" ", 1);
        command_write(word, len);
    }
    command_write("\n", 1);
    boot_exit(0);
}
