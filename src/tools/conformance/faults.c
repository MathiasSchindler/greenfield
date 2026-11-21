#include "platform.h"
#include "threading.h"

#define CHECK(test) do { if (!(test)) die("conformance fault: " #test); } while (0)

void *conformance_real_vm_reserve(usize size);
bool conformance_real_vm_commit(void *p, usize size);
void conformance_real_vm_release(void *p, usize size);
bool conformance_real_thread_start(void (*entry)(void *), void *arg);

static u32 fail_reserve, fail_commit, release_calls, start_calls;

void *vm_reserve(usize size) {
    if (fail_reserve && !--fail_reserve) return 0;
    return conformance_real_vm_reserve(size);
}

bool vm_commit(void *p, usize size) {
    if (fail_commit && !--fail_commit) return false;
    return conformance_real_vm_commit(p, size);
}

void vm_release(void *p, usize size) {
    release_calls++;
    conformance_real_vm_release(p, size);
}

bool thread_start(void (*entry)(void *), void *arg) {
    return ++start_calls == 1 && conformance_real_thread_start(entry, arg);
}

static void check_initial_vm(void) {
    fail_reserve = 1;
    CHECK(!arena_create(VM_GRANULE, 0) && !fail_reserve && !release_calls);
    fail_commit = 1;
    CHECK(!arena_create(VM_GRANULE, 0) && !fail_commit && release_calls == 1);
}

static __attribute__((noinline)) void fail_pool_append(Pool *p, u32 step) {
    usize slots = p->slots->used, gens = p->gens->used;
    u32 count = p->count, free_slot = p->free;
    Recover r;
    p->slots->recover = p->gens->recover = &r;
    fail_commit = step;
    if (!recover_save(&r)) {
        pool_alloc(p);
        die("conformance fault: pool append did not recover");
    }
    CHECK(!fail_commit && p->count == count && p->free == free_slot);
    CHECK(p->slots->used == slots && p->gens->used == gens);
    p->slots->recover = p->gens->recover = 0;
}

static void check_pool_vm(void) {
    Pool p;
    u32 boundary = (u32)((VM_GRANULE - ARENA_HEADER) / sizeof(u32));
    CHECK(pool_create(&p, sizeof(u32), _Alignof(u32), boundary + 2));
    Handle first = pool_alloc(&p);
    u32 *value = pool_get(&p, first);
    *value = 42;
    while (p.count < boundary) pool_alloc(&p);
    fail_pool_append(&p, 1);
    fail_pool_append(&p, 2);
    CHECK(pool_get(&p, first) == value && *value == 42);
    Handle next = pool_alloc(&p);
    CHECK(next.index == boundary && next.gen == 1 && pool_get(&p, next) != value);
    pool_destroy(&p);
}

typedef struct Visits { u32 owners[16], helper; u64 deadline; } Visits;

static bool visit(void *arg, usize begin, usize end, Ctx *ctx) {
    Visits *v = arg;
    if (ctx->worker) store(&v->helper, 1);
    else if (!begin) {
        while (!load(&v->helper) && time_ns() < v->deadline) cpu_relax();
    }
    for (usize i = begin; i < end; i++) {
        u32 empty = 0;
        CHECK(cas(&v->owners[i], &empty, ctx->worker + 1));
    }
    return true;
}

static void check_worker_start(Ctx *ctx) {
    CHECK(executor_requested_width() == 4);
    executor_start();
    CHECK(start_calls == 2 && executor_width() == 2);
    Visits v = {.deadline = time_ns() + 2000000000ull};
    CHECK(par_for(ctx, sizeof v.owners / sizeof *v.owners, 1, visit, &v) && v.helper);
    for (usize i = 0; i < sizeof v.owners / sizeof *v.owners; i++)
        CHECK(v.owners[i] == 1 || v.owners[i] == 2);
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)argc; (void)argv;
    check_initial_vm();
    check_pool_vm();
    check_worker_start(ctx);
    static const char ok[] = "PASS: injected VM reserve/commit failures and partial executor startup\n";
    write_all(1, ok, sizeof ok - 1);
    return 0;
}
