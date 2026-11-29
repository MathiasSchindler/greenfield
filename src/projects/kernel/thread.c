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
    u64 deadline;
    u32 cpu;
    ThreadState state;
    bool pinned, local_net;
} KernelThread;

typedef struct RunQueue {
    KernelThread *head, *tail;
} RunQueue;

static KernelThread threads[THREADS];
static RunQueue queues[BOOT_MAX_CPUS];
static FutexWait *futexes[FUTEX_BUCKETS];
static u32 next_cpu = 1;
extern _Noreturn void ap_resume(Cpu *cpu);

static FutexWait **futex_bucket(Space *space, usize addr) {
    usize hash = (addr >> 2) ^ (addr >> 12) ^ ((usize)space >> 6);
    return &futexes[hash % FUTEX_BUCKETS];
}

void futex_arm(FutexWait *wait, Space *space, usize address, void (*wake)(void *), void *context) {
    if (wait->previous) panic("futex waiter already queued");
    FutexWait **bucket = futex_bucket(space, address);
    *wait = (FutexWait){.next = *bucket, .previous = bucket, .space = space, .address = address,
                        .wake = wake, .context = context};
    if (wait->next) wait->next->previous = &wait->next;
    *bucket = wait;
}

void futex_disarm(FutexWait *wait) {
    if (!wait->previous) return;
    *wait->previous = wait->next;
    if (wait->next) wait->next->previous = wait->previous;
    wait->previous = 0;
}

static void enqueue(KernelThread *t, bool notify) {
    RunQueue *q = &queues[t->cpu];
    t->state = READY_THREAD;
    t->next = 0;
    if (q->tail) q->tail->next = t;
    else q->head = t;
    q->tail = t;
    if (notify) thread_kick(t->cpu);
}

bool thread_ready(u32 cpu) { return queues[cpu].head != 0; }

bool thread_pinned(const Cpu *cpu) { return cpu->thread && cpu->thread->pinned; }

SysFrame *thread_pick(Cpu *cpu) {
    RunQueue *q = &queues[cpu->id];
    KernelThread *t = q->head;
    if (!t) return 0;
    q->head = t->next;
    if (!q->head) q->tail = 0;
    t->next = 0;
    t->state = RUNNING_THREAD;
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
    t->state = DEAD_THREAD;
    if (!load(&t->space->thread_stopping) && !t->space->thread_error) {
        t->space->thread_error = status ? status : BOOT_FAULT_BASE + 6;
        scheduler_thread_failed(t->space);
    }
    if (cpu->id) thread_kick(0);
    return after_thread(cpu);
}

SysFrame *thread_preempt(Cpu *cpu, SysFrame *frame) {
    KernelThread *t = cpu->thread;
    if (load(&t->space->thread_stopping)) return thread_exit(cpu, 0);
    t->saved = *frame;
    enqueue(t, false);
    return after_thread(cpu);
}

void thread_stop_space(Space *space) {
    if (!space->thread_count) return;
    store(&space->thread_stopping, true);
    for (u32 cpu = 0; cpu < irq_cpu_count(); cpu++) {
        RunQueue *q = &queues[cpu];
        KernelThread **link = &q->head;
        q->tail = 0;
        while (*link) {
            KernelThread *t = *link;
            if (t->space == space) {
                *link = t->next;
                t->next = 0;
                t->state = DEAD_THREAD;
            } else {
                q->tail = t;
                link = &t->next;
            }
        }
    }
    for (usize i = 0; i < THREADS; i++) {
        KernelThread *t = &threads[i];
        if (t->space != space) continue;
        if (t->state == RUNNING_THREAD) {
            thread_kick(t->cpu);
            /* thread_exit changes state under this lock, then sends CPU 0 an IPI.
               IF is clear until interrupt_wait's STI; HLT pair, so an early IPI stays pending. */
            while (t->state == RUNNING_THREAD) interrupt_wait();
        }
        futex_disarm(&t->wait);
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
    enqueue(t, true);
    return 0;
}

static void wake(Space *space, usize addr, bool all) {
    FutexWait *next;
    for (FutexWait *wait = *futex_bucket(space, addr); wait; wait = next) {
        next = wait->next;
        if (wait->space == space && wait->address == addr) {
            futex_disarm(wait);
            wait->wake(wait->context);
            if (!all) return;
        }
    }
}

static void wake_thread(void *context) { enqueue(context, true); }

SysFrame *thread_call(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    switch (frame->rax) {
    case BOOT_THREAD_START:
        frame->rax = (u64)start(cpu, arg, len);
        return frame;
    case BOOT_WAIT32: {
        u32 value;
        if (len > (u32)-1 || !user_read32(&cpu->current->vm, arg, &value) ||
            (!cpu->thread && (!cpu->chain || cpu->id))) break;
        frame->rax = 0;
        if (value != len) return frame;
        if (!cpu->thread) return scheduler_wait_word(cpu, frame, arg);
        cpu->thread->saved = *frame;
        cpu->thread->state = WAIT_WORD;
        futex_arm(&cpu->thread->wait, cpu->current, arg, wake_thread, cpu->thread);
        return after_thread(cpu);
    }
    case BOOT_WAKE_ONE:
    case BOOT_WAKE_ALL:
        if (len || arg % sizeof(u32) || !user_range(&cpu->current->vm, arg, sizeof(u32), false)) break;
        wake(cpu->current, arg, frame->rax == BOOT_WAKE_ALL);
        frame->rax = 0;
        return frame;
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
    case BOOT_NET_OPEN: case BOOT_NET_CONFIG: case BOOT_NET_BIND: case BOOT_NET_READ:
    case BOOT_NET_WRITE: case BOOT_NET_BATCH: case BOOT_NET_TX_PENDING: case BOOT_NET_STATS:
    case BOOT_NET_TRAFFIC: case BOOT_NET_IDLE: case BOOT_NET_QUEUE:
        return thread_pinned(cpu) && cpu->current->may_net && (!cpu->id || net_thread_io(op));
    default:
        return false;
    }
}

bool thread_network_waiting(void) {
    for (usize i = 0; i < THREADS; i++)
        if (threads[i].space && threads[i].state == WAIT_NET && !threads[i].local_net) return true;
    return false;
}

static u64 network_service(u32 cpu, u64 now, bool tx, bool device_ok) {
    u64 next = 0;
    for (usize i = 0; i < THREADS; i++) {
        KernelThread *t = &threads[i];
        if (!t->space || t->state != WAIT_NET ||
            (cpu ? !t->local_net || t->cpu != cpu : t->local_net)) continue;
        i64 status = 0;
        if (!net_link_current(t->space)) status = BOOT_NET_LINK_CHANGED;
        else if (!device_ok) status = BOOT_NOT_FOUND;
        else if (!tx && !net_owner_ready(t->space, t->cpu) && (!t->deadline || now < t->deadline)) {
            if (t->deadline && (!next || t->deadline < next)) next = t->deadline;
            continue;
        }
        t->saved.rax = (u64)status;
        if (cpu) net_note_local_wake();
        enqueue(t, !cpu);
    }
    return next;
}

u64 thread_network_service(u64 now, bool tx, bool device_ok) {
    return network_service(0, now, tx, device_ok);
}

void thread_network_poll(Cpu *cpu) {
    if (!cpu->id) return;
    for (usize i = 0; i < THREADS; i++) {
        const KernelThread *t = &threads[i];
        if (!t->space || t->cpu != cpu->id || t->state != WAIT_NET || !t->local_net) continue;
        net_arm();
        u64 now = clock_ns();
        net_distribute(NET_RX_BUDGET, false);
        bool tx = net_tx_ready();
        bool ok = net_service(now);
        u64 at = network_service(cpu->id, now, tx, ok);
        if (thread_ready(cpu->id) || !ok) return;
        u64 device = net_deadline();
        if (device && (!at || device < at)) at = device;
        /* Link/config interrupts are still routed to the BSP. */
        lapic_timer(at ? (at > now ? min_size(at - now, 50000000) : 1) : 50000000);
        return;
    }
}

SysFrame *thread_network_wait(Cpu *cpu, SysFrame *frame, u64 deadline) {
    KernelThread *t = cpu->thread;
    t->saved = *frame;
    t->saved.rax = 0;
    t->deadline = deadline;
    t->local_net = net_local_wait(t->space, cpu->id);
    t->state = WAIT_NET;
    if (!t->local_net) thread_kick(0);
    return after_thread(cpu);
}
