#include "memory.h"

static __attribute__((noinline)) bool try_request(Ctx *c, usize count) {
    Recover recover;
    volatile ScratchMarks saved = scratch_marks(c);
    Arena *volatile req = arena_create(MiB, VM_GRANULE);
    volatile bool ok = false;
    if (!req) die("tutorial recovery: request reservation failed");
    req->recover = &recover;
    if (recover_save(&recover) == 0) {
        Scratch temp = scratch_begin(c, req);
        u64 *staging = new_array(temp.arena, u64, 16);
        staging[0] = count;
        u64 *values = new_array(req, u64, count);
        if (count) values[0] = staging[0];
        scratch_end(temp);
        ok = true;
    }
    scratch_restore(c, saved);
    req->recover = 0;
    arena_destroy(req);
    return ok;
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)argv;
    if (argc != 1) die("usage: tutorial_recovery");
    ScratchMarks before = scratch_marks(c);
    if (try_request(c, 2 * VM_GRANULE / sizeof(u64)))
        die("tutorial recovery: oversized request unexpectedly succeeded");
    if (!try_request(c, 16)) die("tutorial recovery: small request failed");
    ScratchMarks after = scratch_marks(c);
    for (u32 i = 0; i < 2; i++)
        if (before.mark[i] != after.mark[i])
            die("tutorial recovery: scratch was not restored");
    write_all(1, "recovery: limit caught; next request succeeded\n",
              sizeof "recovery: limit caught; next request succeeded\n" - 1);
    return 0;
}
