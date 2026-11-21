#include "threading.h"
#include "diagnostics.h"
#include "darwin.h"

static u64 results[128];
static u32 workers[WORKERS_MAX];

static bool body(void *arg, usize begin, usize end, Ctx *c) {
    (void)arg;
    for (usize i = begin; i < end; i++) {
        Scratch temp = scratch_begin(c, 0);
        u64 *p = arena_alloc(temp.arena, sizeof *p, 8);
        *p = i * 7 + 3;
        results[i] = *p;
        for (u32 spin = 0; spin < 512; spin++) cpu_relax();
        scratch_end(temp);
        workers[c->worker]++;
    }
    return true;
}

int tool_main(Ctx *c, int argc, char **argv) {
    if (argc > 2 || (argc == 2 && !text_equal(argv[1], "--pending") &&
                     !text_equal(argv[1], "--failure")))
        die("usage: diagnostics_fixture [--pending|--failure]");
    Arena *a = arena_create(8 * VM_GRANULE, 0);
    if (!a) die("fixture: arena creation failed");
    (void)arena_alloc(a, 17, 1);
    arena_reset(a);
    arena_destroy(a);
    Pool pool;
    if (!pool_create(&pool, 32, 16, 16)) die("fixture: pool creation failed");
    Handle handle = pool_alloc(&pool);
    pool_free(&pool, handle);
    pool_destroy(&pool);
    Heap *heap = heap_create(32, 0);
    if (!heap) die("fixture: heap creation failed");
    void *small = heap_alloc(heap, 17), *large = heap_alloc(heap, 300000);
    heap_free(heap, small, 17); heap_free(heap, large, 300000);
    heap_destroy(heap);
    if (!par_for(c, 128, 1, body, 0)) die("fixture: unexpected early stop");
    u32 active = 0;
    for (u32 i = 0; i < WORKERS_MAX; i++) active += workers[i] != 0;
    if (executor_width() > 1 && active < 2) die("fixture: helpers did not participate");
    for (usize i = 0; i < 128; i++)
        if (results[i] != i * 7 + 3) die("fixture: invalid parallel output");
    if (darwin_call(D_CLOSE, (u64)-1, 0, 0, 0, 0, 0) != -9)
        die("fixture: expected EBADF");
    if (argc == 2 && text_equal(argv[1], "--pending"))
        (void)diagnostics_begin(DS_SINK, c->worker, 1, 0);
    return argc == 2 && text_equal(argv[1], "--failure") ? 7 : 0;
}
