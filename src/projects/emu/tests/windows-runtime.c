#include "memory.h"
#include "platform.h"

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    (void)argc;
    (void)argv;
    extern u64 __security_cookie, __stack_chk_guard;
    if (!__stack_chk_guard || __security_cookie != __stack_chk_guard)
        die("Windows startup did not initialize the compiler canary");

    u8 random[32], next[32];
    if (platform_random_bytes(random, sizeof random) || platform_random_bytes(next, sizeof next))
        die("Windows test could not read OS randomness");
    bool different = false;
    for (usize i = 0; i < sizeof random; i++) different |= random[i] != next[i];
    if (!different) die("Windows entropy provider repeated its output");

    u8 *pages = vm_reserve(2 * VM_GRANULE);
    if (!pages || (usize)pages % VM_GRANULE || !vm_commit(pages, 2 * VM_GRANULE))
        die("Windows test could not reserve and commit memory");
    volatile u8 *first = pages, *second = pages + VM_GRANULE;
    *first = 41;
    *second = 42;
    vm_decommit(pages + VM_GRANULE, VM_GRANULE);
    if (!vm_commit(pages + VM_GRANULE, VM_GRANULE) || *first != 41 || *second != 0)
        die("Windows decommit did not discard just the selected range");
    vm_release(pages, 2 * VM_GRANULE);

    Arena *arena = arena_create(VM_GRANULE, ARENA_HEADER + 32);
    if (!arena) die("Windows test could not reserve an arena");
    Recover recover;
    if (recover_save(&recover) == 0) {
        arena->recover = &recover;
        (void)arena_alloc(arena, 64, 1);
        die("Windows arena did not recover from exhaustion");
    }
    arena->recover = 0;
    arena_destroy(arena);
    return 0;
}
