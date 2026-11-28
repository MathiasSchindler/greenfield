#include "kernel_boot.h"

BOOT_MAIN void _start(const BootArgs *args) {
    char *argv[BOOT_ARG_MAX + 1] = {0};
    for (u32 i = 0; i < args->count; i++) argv[i] = (char *)args->word[i];
    Ctx ctx = {0};
    boot_exit((u32)tool_main(&ctx, (int)args->count, argv));
}
