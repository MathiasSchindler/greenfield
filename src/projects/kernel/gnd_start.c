#include "kernel_boot.h"

BOOT_MAIN void _start(const BootArgs *args) {
    if (!args || args->count < 1 || args->count > 6) {
        BOOT_WARN("usage: gnd [PORT [--ram] [--ap|--loops=N] [--no-cache] [--bench-search]]\n");
        boot_exit(2);
    }
    char *argv[] = {"gnd", "snapshot.gnd", args->count > 1 ? (char *)args->word[1] : "18084",
        args->count > 2 ? (char *)args->word[2] : 0,
        args->count > 3 ? (char *)args->word[3] : 0,
        args->count > 4 ? (char *)args->word[4] : 0,
        args->count > 5 ? (char *)args->word[5] : 0, 0};
    Ctx ctx = {0};
    boot_exit((u32)tool_main(&ctx, args->count > 1 ? (int)args->count + 1 : 3, argv));
}
