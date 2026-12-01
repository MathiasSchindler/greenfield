#include "thread.h"
#include "kernel.h"
#include "net.h"
#include "process.h"
#include "scheduler.h"

enum { THREADS = 64, FUTEX_BUCKETS = 64, THREAD_QUANTUM_NS = 5000000 };
typedef enum ThreadState { READY_THREAD, RUNNING_THREAD, WAIT_WORD, WAIT_NET, DEAD_THREAD } ThreadState;
typedef struct KernelThread {
    Space *space;
    struct KernelThread *next;
    SysFrame saved;
    FxState fp;
    FutexWait wait;
    u64 deadline, rx_ready_at;
    u32 cpu;
    ThreadState state;
    bool pinned, local_net, rx_preferred;
} KernelThread;

typedef struct RunQueue {
    _Alignas(CACHE_LINE) bool locked;
    KernelThread *head, *tail;
    u64 net_waiters;
    u32 local_net_waiters;
    bool rx_credit_spent;
} RunQueue;

typedef struct FutexBucket {
    _Alignas(CACHE_LINE) u32 pending;
    bool locked;
    FutexWait *waiters;
} FutexBucket;

static KernelThread threads[THREADS];
_Static_assert(THREADS <= 64, "network waiter bitmap");
static RunQueue queues[BOOT_MAX_CPUS];
static FutexBucket futexes[FUTEX_BUCKETS];
static u64 boot_net_waiters;
static u32 next_cpu = 1;
extern _Noreturn void ap_resume(Cpu *cpu);

/* Lock order: BKL (when needed), one futex bucket, one runqueue. */
static void lock(bool *locked) {
    while (__atomic_test_and_set(locked, __ATOMIC_ACQUIRE))
        while (load_relaxed(locked)) kernel_relax();
}

static void unlock(bool *locked) { __atomic_clear(locked, __ATOMIC_RELEASE); }

static FutexBucket *futex_bucket(const Space *space, usize addr) {
    usize hash = (addr >> 2) ^ (addr >> 8) ^ (addr >> 12) ^ ((usize)space >> 6);
    return &futexes[hash % FUTEX_BUCKETS];
}

static void arm_locked(FutexBucket *bucket, FutexWait *wait, Space *space, usize address,
                       void (*wake)(void *), void *context) {
    if (wait->previous) panic("futex waiter already queued");
    FutexWait **head = &bucket->waiters;
    *wait = (FutexWait){.next = *head, .previous = head, .space = space, .address = address,
                        .wake = wake, .context = context};
    if (wait->next) wait->next->previous = &wait->next;
    *head = wait;
}

void futex_arm(FutexWait *wait, Space *space, usize address, void (*wake)(void *), void *context) {
    FutexBucket *bucket = futex_bucket(space, address);
    arm_locked(bucket, wait, space, address, wake, context);
    unlock(&bucket->locked);
}

static void disarm_locked(FutexBucket *bucket, FutexWait *wait) {
    if (!wait->previous) return;
    *wait->previous = wait->next;
    if (wait->next) wait->next->previous = wait->previous;
    wait->previous = 0;
    u32 pending = load_relaxed(&bucket->pending);
    if (!pending) panic("missing futex waiter announcement");
    store_release(&bucket->pending, pending - 1);
}

void futex_disarm(FutexWait *wait) {
    if (!wait->space) return;
    FutexBucket *bucket = futex_bucket(wait->space, wait->address);
    lock(&bucket->locked);
    disarm_locked(bucket, wait);
    unlock(&bucket->locked);
}

static void push_locked(RunQueue *q, KernelThread *t) {
    store_release(&t->state, READY_THREAD);
    t->next = 0;
    if (q->tail) q->tail->next = t;
    else q->head = t;
    q->tail = t;
}

static bool enqueue(KernelThread *t, bool notify, bool rx) {
    RunQueue *q = &queues[t->cpu];
    lock(&q->locked);
    if (load(&t->space->thread_stopping)) {
        store_release(&t->state, DEAD_THREAD);
        unlock(&q->locked);
        return false;
    }
    t->rx_ready_at = rx ? boot_tsc() : 0;
    t->rx_preferred = false;
#ifndef GREENFIELD_NET_WAKE_FIFO
    if (rx && t->cpu && q->head && !q->rx_credit_spent) {
        /* At most one RX wake can pass the oldest runnable thread. */
        q->rx_credit_spent = t->rx_preferred = true;
        store_release(&t->state, READY_THREAD);
        t->next = q->head;
        q->head = t;
    } else
#endif
        push_locked(q, t);
    unlock(&q->locked);
    if (notify) thread_kick(t->cpu);
    return true;
}

/* Network waiter membership and saved wait results are protected by the BKL. */
static u64 net_waiter_bit(const KernelThread *t) { return 1ull << (t - threads); }

static void remove_net_waiter(KernelThread *t) {
    RunQueue *q = &queues[t->cpu];
    u64 bit = net_waiter_bit(t);
    if (!(q->net_waiters & bit)) panic("missing network waiter");
    q->net_waiters &= ~bit;
    if (t->local_net) {
        u32 count = load_relaxed(&q->local_net_waiters);
        if (!count) panic("missing AP network waiter");
        store_release(&q->local_net_waiters, count - 1);
    } else boot_net_waiters &= ~bit;
}

bool thread_has_local_net_waiters(u32 cpu) {
    return load_acquire(&queues[cpu].local_net_waiters) != 0;
}

bool thread_ready(u32 cpu) {
    RunQueue *q = &queues[cpu];
    lock(&q->locked);
    bool ready = q->head != 0;
    unlock(&q->locked);
    return ready;
}

bool thread_pinned(const Cpu *cpu) { return cpu->thread && cpu->thread->pinned; }

static KernelThread *pop_locked(Cpu *cpu, RunQueue *q) {
    while (q->head) {
        KernelThread *t = q->head;
        q->head = t->next;
        if (!q->head) q->tail = 0;
        t->next = 0;
        if (load(&t->space->thread_stopping)) {
            if (t->rx_preferred) q->rx_credit_spent = false;
            store_release(&t->state, DEAD_THREAD);
            continue;
        }
        if (!t->rx_preferred) q->rx_credit_spent = false;
        if (t->rx_ready_at) {
            u64 now = boot_tsc();
            if (now >= t->rx_ready_at) {
                u64 ticks = now - t->rx_ready_at;
                __atomic_add_fetch(&cpu->rx_wake_samples, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&cpu->rx_wake_ticks, ticks, __ATOMIC_RELAXED);
                if (ticks > load_relaxed(&cpu->rx_wake_max))
                    __atomic_store_n(&cpu->rx_wake_max, ticks, __ATOMIC_RELAXED);
            }
            if (t->rx_preferred) __atomic_add_fetch(&cpu->rx_wake_preferred, 1, __ATOMIC_RELAXED);
            t->rx_ready_at = 0;
        }
        t->rx_preferred = false;
        store_release(&t->state, RUNNING_THREAD);
        return t;
    }
    return 0;
}

SysFrame *thread_pick(Cpu *cpu) {
    RunQueue *q = &queues[cpu->id];
    lock(&q->locked);
    KernelThread *t = pop_locked(cpu, q);
    unlock(&q->locked);
    if (!t) return 0;
    enter_thread_space(cpu, t->space, &t->fp);
    cpu->thread = t;
    lapic_timer(THREAD_QUANTUM_NS);
    return &t->saved;
}

static SysFrame *after_thread(Cpu *cpu) {
    leave_space(cpu);
    cpu->thread = 0;
    lapic_timer(0);
    if (!cpu->id) return scheduler_resume_after_thread(cpu);
    if (load_acquire(&cpu->dispatch.state) != DISPATCH_QUEUED) {
        SysFrame *next = thread_pick(cpu);
        if (next) return next;
    }
    kernel_unlock(cpu);
    ap_resume(cpu);
}

SysFrame *thread_exit(Cpu *cpu, u32 status) {
    KernelThread *t = cpu->thread;
    store_release(&t->state, DEAD_THREAD);
    if (!load(&t->space->thread_stopping) && !load_relaxed(&t->space->thread_error)) {
        store_release(&t->space->thread_error, status ? status : BOOT_FAULT_BASE + 6);
        scheduler_thread_failed(t->space);
    }
    if (cpu->id) thread_kick(0);
    return after_thread(cpu);
}

SysFrame *thread_preempt(Cpu *cpu, SysFrame *frame) {
    KernelThread *t = cpu->thread;
    if (load(&t->space->thread_stopping)) return thread_exit(cpu, 0);
    t->saved = *frame;
    if (!enqueue(t, false, false)) return thread_exit(cpu, 0);
    return after_thread(cpu);
}

SysFrame *thread_preempt_ap(Cpu *cpu, SysFrame *frame) {
    KernelThread *old = cpu->thread;
    if (!cpu->id || !old) return 0;

    RunQueue *q = &queues[cpu->id];
    lock(&q->locked);
    if (load(&old->space->thread_stopping)) {
        /* The teardown CPU may reclaim the slot and VM as soon as it sees DEAD. */
        leave_space(cpu);
        cpu->thread = 0;
        lapic_timer(0);
        __atomic_store_n(&cpu->ap_local_stops, load_relaxed(&cpu->ap_local_stops) + 1, __ATOMIC_RELAXED);
        store_release(&old->state, DEAD_THREAD);
        unlock(&q->locked);
        lapic_eoi();
        thread_kick(0);
        ap_resume(cpu);
    }
    if (thread_has_local_net_waiters(cpu->id) ||
        load_acquire(&cpu->dispatch.state) == DISPATCH_QUEUED) {
        unlock(&q->locked);
        return 0;
    }
    KernelThread *next = pop_locked(cpu, q);
    if (next) {
        old->saved = *frame;
        /* Switch roots before teardown can see the outgoing thread as ready. */
        enter_thread_space(cpu, next->space, &next->fp);
        cpu->thread = next;
        push_locked(q, old);
        frame = &next->saved;
    }
    unlock(&q->locked);
    lapic_eoi();
    lapic_timer(THREAD_QUANTUM_NS);
    u64 *count = next ? &cpu->ap_local_switches : &cpu->ap_local_renewals;
    __atomic_store_n(count, load_relaxed(count) + 1, __ATOMIC_RELAXED);
    return frame;
}

void thread_stop_space(Space *space) {
    if (!space->thread_count) return;
    store(&space->thread_stopping, true);
    for (u32 cpu = 0; cpu < irq_cpu_count(); cpu++) {
        RunQueue *q = &queues[cpu];
        lock(&q->locked);
        KernelThread **link = &q->head;
        q->tail = 0;
        while (*link) {
            KernelThread *t = *link;
            if (t->space == space) {
                *link = t->next;
                t->next = 0;
                if (t->rx_preferred) q->rx_credit_spent = false;
                store_release(&t->state, DEAD_THREAD);
            } else {
                q->tail = t;
                link = &t->next;
            }
        }
        unlock(&q->locked);
    }
    for (usize i = 0; i < THREADS; i++) {
        KernelThread *t = &threads[i];
        if (t->space != space) continue;
        if (load_acquire(&t->state) == RUNNING_THREAD) {
            thread_kick(t->cpu);
            /* The AP publishes its stop and sends CPU 0 an IPI.
               IF is clear until interrupt_wait's STI; HLT pair, so an early IPI stays pending. */
            while (load_acquire(&t->state) == RUNNING_THREAD) interrupt_wait();
        }
        if (load_acquire(&t->state) == WAIT_NET) remove_net_waiter(t);
        futex_disarm(&t->wait);
        t->wait.space = 0;
        t->space = 0;
    }
    space->thread_count = 0;
}

static i64 start(Cpu *cpu, usize ptr, usize len) {
    Space *s = cpu->current;
    BootThread request;
    if ((!cpu->chain && !cpu->thread) || load(&s->thread_stopping) || len != sizeof request ||
        ptr % _Alignof(BootThread) || !copy_from_user(&s->vm, &request, ptr, len) || request.reserved ||
        !vm_user_entry(&s->vm, request.entry)) return BOOT_INVALID;
    u32 cpus = irq_cpu_count();
    if (request.cpu != BOOT_THREAD_ANY && request.cpu >= cpus) return BOOT_INVALID;
    if (s->thread_count == USER_THREAD_SLOTS) return BOOT_NO_SPACE;
    KernelThread *t = 0;
    for (usize i = 0; i < THREADS; i++) if (!threads[i].space) { t = &threads[i]; break; }
    if (!t) return BOOT_NO_SPACE;
    usize top = vm_thread_stack(&s->vm, s->thread_count);
    if (!top) return BOOT_NO_MEMORY;
    s->thread_count++;
    u32 target = request.cpu;
    if (target == BOOT_THREAD_ANY) {
        target = cpus == 1 ? 0 : next_cpu;
        if (cpus > 1) next_cpu = 1 + next_cpu % (cpus - 1);
    }
    t->space = s;
    t->cpu = target;
    t->pinned = request.cpu != BOOT_THREAD_ANY;
    t->fp.valid = false;
    t->saved = (SysFrame){.rdi = request.arg, .ip = request.entry, .cs = 0x23,
                         .flags = 0x202, .sp = top - sizeof(u64), .ss = 0x1b};
    enqueue(t, true, false);
    return 0;
}

static bool wake(Space *space, usize addr, bool all, bool native_only, bool *woke) {
    FutexBucket *bucket = futex_bucket(space, addr);
    lock(&bucket->locked);
    if (native_only) for (FutexWait *wait = bucket->waiters; wait; wait = wait->next) {
        if (wait->space != space || wait->address != addr) continue;
        if (wait->wake) {
            unlock(&bucket->locked);
            return false;
        }
        if (!all) break;
    }
    FutexWait *legacy = 0, **legacy_end = &legacy;
    u32 targets = 0;
    for (FutexWait *wait = bucket->waiters, *next; wait; wait = next) {
        next = wait->next;
        if (wait->space != space || wait->address != addr) continue;
        disarm_locked(bucket, wait);
        if (wait->wake) {
            *legacy_end = wait;
            legacy_end = &wait->next;
        } else {
            KernelThread *thread = wait->context;
            if (enqueue(thread, false, false)) targets |= 1u << thread->cpu;
        }
        if (!all) break;
    }
    *legacy_end = 0;
    unlock(&bucket->locked);
    /* Foreground callbacks can reenter disarm while updating the legacy scheduler. */
    for (FutexWait *wait = legacy, *next; wait; wait = next) {
        next = wait->next;
        wait->wake(wait->context);
    }
    *woke = targets != 0;
    for (; targets; targets &= targets - 1) thread_kick((u32)__builtin_ctz(targets));
    return true;
}

bool thread_futex_fast(Cpu *cpu, u64 op, usize arg, usize len) {
    Space *space = cpu->current;
    if (space->query_worker || (cpu->thread ? load(&space->thread_stopping) :
                               load_acquire(&space->thread_error) != 0)) return false;
    u64 *count;
    if (op == BOOT_WAIT32) {
        u32 value;
        if (len > (u32)-1 || (!cpu->thread && (!cpu->chain || cpu->id)) ||
            !user_read_fixed32(&space->vm, arg, &value) || value == len) return false;
        count = &cpu->futex_fast_waits;
    } else {
        if (len || !user_fixed_word(&space->vm, arg)) return false;
        FutexBucket *bucket = futex_bucket(space, arg);
        if (!load_relaxed(&bucket->pending)) {
            /* Pair store->load ordering with the waiter's announce-before-read. */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (!load_acquire(&bucket->pending)) {
                count = &cpu->futex_fast_wakes;
                goto counted;
            }
        }
        bool woke = false;
        if (!wake(space, arg, op == BOOT_WAKE_ALL, true, &woke)) return false;
        if (!woke) return true;
        count = &cpu->futex_native_wakes;
    }
counted:
    __atomic_store_n(count, load_relaxed(count) + 1, __ATOMIC_RELAXED);
    return true;
}

static u32 announce_wait(FutexBucket *bucket) {
    lock(&bucket->locked);
    u32 pending = load_relaxed(&bucket->pending);
    /* Publish the waiter before the final compare, including when a wake sees no waiters. */
    store(&bucket->pending, pending + 1);
    return pending;
}

static void cancel_wait(FutexBucket *bucket, u32 pending) {
    store_release(&bucket->pending, pending);
    unlock(&bucket->locked);
}

SysFrame *thread_futex_park_ap(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    KernelThread *t = cpu->thread;
    if (!cpu->id || !t || len > (u32)-1) return 0;
    Space *space = t->space;
    if (load(&space->thread_stopping) || !user_fixed_word(&space->vm, arg)) return 0;

    FutexBucket *bucket = futex_bucket(space, arg);
    u32 pending = announce_wait(bucket);
    u32 value;
    bool valid = user_read_fixed32(&space->vm, arg, &value);
    if (!valid || value != len) {
        cancel_wait(bucket, pending);
        frame->rax = valid ? 0 : (u64)BOOT_INVALID;
        return frame;
    }

    RunQueue *q = &queues[cpu->id];
    lock(&q->locked);
    if (load(&space->thread_stopping)) {
        unlock(&q->locked);
        cancel_wait(bucket, pending);
        return 0;
    }
    t->saved = *frame;
    t->saved.rax = 0;
    /* Detach before teardown can see WAIT_WORD or a wake can make this thread runnable. */
    leave_space(cpu);
    cpu->thread = 0;
    lapic_timer(0);
    arm_locked(bucket, &t->wait, space, arg, 0, t);
    store_release(&t->state, WAIT_WORD);
    unlock(&q->locked);
    unlock(&bucket->locked);
    __atomic_store_n(&cpu->futex_ap_parks, load_relaxed(&cpu->futex_ap_parks) + 1, __ATOMIC_RELAXED);
    ap_resume(cpu);
}

SysFrame *thread_call(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    switch (frame->rax) {
    case BOOT_THREAD_START:
        frame->rax = (u64)start(cpu, arg, len);
        return frame;
    case BOOT_WAIT32: {
        if (len > (u32)-1 || arg % sizeof(u32) ||
            (!cpu->thread && (!cpu->chain || cpu->id))) break;
        FutexBucket *bucket = futex_bucket(cpu->current, arg);
        u32 pending = announce_wait(bucket);
        u32 value;
        bool valid = user_read32(&cpu->current->vm, arg, &value);
        if (!valid || value != len) {
            cancel_wait(bucket, pending);
            frame->rax = valid ? 0 : (u64)BOOT_INVALID;
            return frame;
        }
        frame->rax = 0;
        if (!cpu->thread) return scheduler_wait_word(cpu, frame, arg);
        cpu->thread->saved = *frame;
        store_release(&cpu->thread->state, WAIT_WORD);
        futex_arm(&cpu->thread->wait, cpu->current, arg, 0, cpu->thread);
        return after_thread(cpu);
    }
    case BOOT_WAKE_ONE:
    case BOOT_WAKE_ALL: {
        if (len || arg % sizeof(u32) || !user_range(&cpu->current->vm, arg, sizeof(u32), false)) break;
        bool woke = false;
        (void)wake(cpu->current, arg, frame->rax == BOOT_WAKE_ALL, false, &woke);
        frame->rax = 0;
        return frame;
    }
    default:
        break;
    }
    frame->rax = (u64)BOOT_INVALID;
    return frame;
}

bool thread_allows_call(const Cpu *cpu, u64 op) {
    switch (op) {
    case BOOT_EXIT: case BOOT_CPU_ID: case BOOT_CPU_INFO: case BOOT_CLOCK_SCALE: case BOOT_RANDOM:
    case BOOT_WRITE: case BOOT_ERROR:
    case BOOT_VM_RESERVE: case BOOT_VM_COMMIT: case BOOT_VM_DECOMMIT: case BOOT_VM_RELEASE:
    case BOOT_THREAD_START: case BOOT_WAIT32: case BOOT_WAKE_ONE: case BOOT_WAKE_ALL:
        return true;
    case BOOT_BLOCK_SIZE: case BOOT_BLOCK_READ: case BOOT_BLOCK_SUBMIT: case BOOT_BLOCK_COLLECT:
        return cpu->current->may_block;
    case BOOT_NET_OPEN: case BOOT_NET_CONFIG: case BOOT_NET_BIND: case BOOT_NET_BIND_SHARED: case BOOT_NET_READ:
    case BOOT_NET_WRITE: case BOOT_NET_BATCH: case BOOT_NET_TX_PENDING: case BOOT_NET_STATS:
    case BOOT_NET_TRAFFIC: case BOOT_NET_IDLE: case BOOT_NET_QUEUE:
        return thread_pinned(cpu) && cpu->current->may_net && (!cpu->id || net_thread_io(op));
    default:
        return false;
    }
}

bool thread_network_waiting(void) { return boot_net_waiters != 0; }

static u64 network_service(u32 cpu, u64 now, bool tx, bool device_ok) {
    u64 next = 0;
    for (u64 waiters = cpu ? queues[cpu].net_waiters : boot_net_waiters; waiters; waiters &= waiters - 1) {
        KernelThread *t = &threads[__builtin_ctzll(waiters)];
        if (cpu && !t->local_net) continue;
        i64 status = 0;
        bool rx = false;
        if (!net_link_current(t->space)) status = BOOT_NET_LINK_CHANGED;
        else if (!device_ok) status = BOOT_NOT_FOUND;
        else if (!tx && !(rx = net_owner_ready(t->space, t->cpu)) && (!t->deadline || now < t->deadline)) {
            if (t->deadline && (!next || t->deadline < next)) next = t->deadline;
            continue;
        }
        t->saved.rax = (u64)status;
        remove_net_waiter(t);
        if (cpu) net_note_local_wake();
        enqueue(t, !cpu, rx);
    }
    return next;
}

u64 thread_network_service(u64 now, bool tx, bool device_ok) {
    return network_service(0, now, tx, device_ok);
}

bool thread_network_rx_ready(Space *space, u32 cpu) {
    bool woke = false;
    for (u64 waiters = queues[cpu].net_waiters; waiters; waiters &= waiters - 1) {
        KernelThread *t = &threads[__builtin_ctzll(waiters)];
        if (t->space != space) continue;
        t->saved.rax = 0;
        remove_net_waiter(t);
        woke |= enqueue(t, false, true);
    }
    return woke;
}

void thread_network_poll(Cpu *cpu) {
    if (!thread_has_local_net_waiters(cpu->id)) return;
    u64 now = clock_ns();
    bool rx_pending = net_poll_pinned_rx(cpu->id);
    bool tx = net_tx_ready();
    bool ok = net_service(now);
    u64 at = network_service(cpu->id, now, tx, ok);
    if (!ok || !thread_has_local_net_waiters(cpu->id)) return;
    /* A used descriptor can already be visible after rearming, with no new edge coming. */
    if (rx_pending) {
        net_note_ap_repoll();
        thread_kick(cpu->id);
        return;
    }
    if (thread_ready(cpu->id)) return;
    u64 device = net_deadline();
    if (device && (!at || device < at)) at = device;
    /* Link/config interrupts are still routed to the BSP. */
    lapic_timer(at ? (at > now ? min_size(at - now, 50000000) : 1) : 50000000);
}

SysFrame *thread_network_wait(Cpu *cpu, SysFrame *frame, u64 deadline) {
    KernelThread *t = cpu->thread;
    t->saved = *frame;
    t->saved.rax = 0;
    t->deadline = deadline;
    t->local_net = net_local_wait(t->space, cpu->id);
    RunQueue *q = &queues[cpu->id];
    u64 bit = net_waiter_bit(t);
    if (q->net_waiters & bit) panic("duplicate network waiter");
    q->net_waiters |= bit;
    if (t->local_net) {
        u32 *count = &q->local_net_waiters;
        store_release(count, load_relaxed(count) + 1);
    } else boot_net_waiters |= bit;
    store_release(&t->state, WAIT_NET);
    if (!t->local_net) thread_kick(0);
    return after_thread(cpu);
}
