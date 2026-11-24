#include "query.h"
#include "kernel.h"
#include "process.h"

enum { WORKERS = 3, WATCHDOG_TICKS = 250000000 };
static Space *pool_owner;
static u32 next_worker;
static struct QuerySlot {
    Space space;
    Cpu *running;
    BootQueryResult result;
    bool complete;
} slots[WORKERS];

void query_watchdog(bool enable) {
    *lapic_reg(0x320) = QUANTUM_VECTOR;
    *lapic_reg(0x3e0) = 0x0b;
    *lapic_reg(0x380) = enable ? WATCHDOG_TICKS : 0;
}

static void copy(void *dst, const void *src, usize size) {
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(size) :: "memory");
}

_Noreturn void query_worker_done(Cpu *cpu, usize value, usize size) {
    if (size) copy(cpu->dispatch.result_bytes, (const void *)value, size);
    else cpu->dispatch.result = value;
    cpu->dispatch.result_size = (u32)size;
    exit_secondary(cpu, 0);
}

static void collect(struct QuerySlot *slot) {
    Cpu *cpu = slot->running;
    if (!cpu || load_acquire(&cpu->dispatch.state) != DISPATCH_DONE) return;
    u64 value = cpu->dispatch.result;
    u32 status = join_secondary(cpu);
    slot->result.value = status ? 0 : value;
    slot->result.status = status;
    slot->result.cpu = cpu->id;
    slot->result.size = status ? 0 : cpu->dispatch.result_size;
    for (u32 i = 0; i < BOOT_QUERY_OUTPUT_MAX; i++) slot->result.output[i] = 0;
    copy(slot->result.output, cpu->dispatch.result_bytes, slot->result.size);
    slot->running = 0;
    slot->complete = true;
    if (status) space_destroy(&slot->space);
}

bool query_ready(const Space *owner, usize ticket) {
    if (owner != pool_owner || !ticket || ticket > WORKERS) return true;
    struct QuerySlot *slot = &slots[ticket - 1];
    return !slot->running || load_acquire(&slot->running->dispatch.state) == DISPATCH_DONE;
}

void query_report(BootProcessList *list) {
    for (usize i = 0; i < WORKERS; i++) {
        const struct QuerySlot *slot = &slots[i];
        if (!slot->space.vm.root) continue;
        const Cpu *cpu = slot->running;
        u32 dispatch = cpu ? load_acquire(&cpu->dispatch.state) : DISPATCH_IDLE;
        u32 state = dispatch == DISPATCH_RUNNING ? BOOT_PROC_RUNNING :
                    dispatch == DISPATCH_QUEUED ? BOOT_PROC_READY : BOOT_PROC_WORKER_IDLE;
        if (list->count == BOOT_PROC_MAX) panic("process snapshot exceeds capacity");
        BootProcess *row = &list->rows[list->count++];
        process_report(row, &slot->space, list->now_ns,
                       state == BOOT_PROC_WORKER_IDLE ? BOOT_PROC_NO_CPU : cpu->id, state);
        if (dispatch == DISPATCH_DONE) row->ap_ticks += cpu->dispatch.run_ticks;
    }
}

void query_close(Space *owner) {
    if (owner != pool_owner) return;
    for (usize i = 0; i < WORKERS; i++) {
        struct QuerySlot *slot = &slots[i];
        if (slot->running) (void)join_secondary(slot->running);
        slot->running = 0;
        slot->complete = false;
        if (slot->space.vm.root) space_destroy(&slot->space);
    }
    pool_owner = 0;
    vm_unseal(&owner->vm);
}

i64 query_call(Space *owner, u64 op, usize arg, usize len) {
    if (!owner->may_query) return BOOT_INVALID;
    if (op == BOOT_QUERY_OPEN) {
        if (pool_owner) return BOOT_NO_SPACE;
        u32 available = 0;
        for (u32 i = 0; i < WORKERS; i++)
            if (query_cpu(i)) available++;
        if (!available) return BOOT_NOT_FOUND;
        if (!vm_seal(&owner->vm, arg, len)) return BOOT_INVALID;
        pool_owner = owner;
        next_worker = 0;
        return available;
    }
    if (owner != pool_owner) return BOOT_NOT_FOUND;
    if (op == BOOT_QUERY_CLOSE) {
        if (arg || len) return BOOT_INVALID;
        query_close(owner);
        return 0;
    }
    if (!arg || !user_range(&owner->vm, arg, op == BOOT_QUERY_SUBMIT ? sizeof(BootQuery) :
                            sizeof(BootQueryResult), op != BOOT_QUERY_SUBMIT)) return BOOT_INVALID;
    if (op == BOOT_QUERY_SUBMIT) {
        if (len != sizeof(BootQuery) || arg % _Alignof(BootQuery)) return BOOT_INVALID;
        const BootQuery *request = (const BootQuery *)arg;
        usize end = owner->vm.sealed.size;
        if (request->reserved || request->offset > end || request->length > end - request->offset)
            return BOOT_INVALID;
        for (u32 n = 0; n < WORKERS; n++) {
            u32 i = (next_worker + n) % WORKERS;
            struct QuerySlot *slot = &slots[i];
            if (slot->running || slot->complete) continue;
            Cpu *cpu = query_cpu(i);
            if (!cpu) continue;
            if (!slot->space.vm.root) {
                i64 status = prepare_query_worker(&slot->space, owner);
                if (status) return status;
            }
            copy(slot->space.vm.args, request, sizeof *request);
            slot->running = cpu;
            next_worker = (i + 1) % WORKERS;
            dispatch_to(cpu, &slot->space);
            return i + 1;
        }
        return BOOT_NO_SPACE;
    }
    if (op != BOOT_QUERY_COLLECT || !len || len > WORKERS || arg % _Alignof(BootQueryResult))
        return BOOT_INVALID;
    struct QuerySlot *slot = &slots[len - 1];
    collect(slot);
    if (slot->running) return BOOT_JOB_RUNNING;
    if (!slot->complete) return BOOT_NOT_FOUND;
    copy((void *)arg, &slot->result, sizeof slot->result);
    slot->complete = false;
    return 0;
}
