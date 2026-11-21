#include "kernel_boot.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (!args || args->count > BOOT_ARG_MAX || args->count < 1) boot_exit(2);
    char *argv[BOOT_ARG_MAX + 3] = {"docs", "docs.log"};
    int argc = 2;
    if (args->count == 1 || args->word[1][0] == '-') argv[argc++] = "18443";
    for (u32 i = 1; i < args->count; i++) argv[argc++] = (char *)args->word[i];
    argv[argc] = 0;
    Ctx ctx = {0};
    boot_exit((u32)tool_main(&ctx, argc, argv));
}
