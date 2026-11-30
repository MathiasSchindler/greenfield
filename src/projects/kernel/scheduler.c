#include "scheduler.h"
#include "kernel.h"
#include "net.h"
#include "process.h"
#include "query.h"
#include "thread.h"

enum { QUANTUM_NS = 5000000, TASKS = BOOT_BACKGROUND_MAX + 1 };
_Static_assert(BOOT_PROC_MAX >= BOOT_BACKGROUND_MAX + BOOT_DEPTH + BOOT_MAX_CPUS,
               "process snapshot capacity");
typedef enum TaskState {
    TASK_FREE, TASK_RUNNING, TASK_READY, TASK_CONSOLE, TASK_NET,
    TASK_WAIT_JOB, TASK_QUERY, TASK_SLEEP, TASK_WAIT_WORD, TASK_REMOTE, TASK_DONE
} TaskState;

typedef struct Task {
    Space *space;
    Cpu *worker;
    SysFrame saved;
    TaskState state;
    bool interrupted;
    u32 id, status, preemptions, wait_id;
    u64 deadline;
    FutexWait futex;
    BootSchedResult bench;
    BootProcess finished;
#ifdef GREENFIELD_AP_READY
    bool ap_pending;
#endif
} Task;

/* Slot zero follows the synchronous foreground chain; the APs only touch their dispatch records. */
static Task tasks[TASKS] = {[0] = {.state = TASK_RUNNING}};
static Space background[BOOT_BACKGROUND_MAX];
static u8 runnable[TASKS];
static u32 head, count, running, next_id;
static u32 jobs_used, jobs_peak;
static u64 job_full;
static BootSchedResult samples[BOOT_BACKGROUND_MAX];
volatile u64 lapic_idle_wakes;

static void quantum(bool enable) {
    lapic_timer(enable ? QUANTUM_NS : 0);
}

static void save_exit(Task *task, u32 status, u32 cpu) {
    process_report(&task->finished, task->space, 0, cpu, BOOT_PROC_DONE);
    task->finished.private_kib = task->finished.reserved_kib = task->finished.shared_kib = 0;
    task->finished.job = task->id;
    task->finished.status = status;
    task->finished.preemptions = task->preemptions;
}

static void enqueue(u32 slot, u64 now) {
    Task *task = &tasks[slot];
    if (task->state == TASK_WAIT_WORD) futex_disarm(&task->futex);
    if (count == TASKS || task->state == TASK_READY) panic("invalid runnable queue insertion");
    if (task->state != TASK_FREE && task->state != TASK_RUNNING)
        process_wait_end(task->space, false, now);
    task->space->wait_started = now;
    task->state = TASK_READY;
    runnable[(head + count++) % TASKS] = (u8)slot;
}

static bool foreground_interruptible(const Cpu *cpu) {
    const BootChain *chain = cpu->chain;
    return chain && chain->depth > 1 && !chain->spaces[chain->depth].may_input;
}

static bool needs_quantum(const Cpu *cpu) {
    if (count || thread_ready(cpu->id) || thread_network_waiting()) return true;
    if (!running && foreground_interruptible(cpu)) return true;
    for (u32 slot = 0; slot < TASKS; slot++) {
        TaskState state = tasks[slot].state;
        if (state == TASK_CONSOLE || state == TASK_NET ||
            state == TASK_WAIT_JOB || state == TASK_QUERY || state == TASK_SLEEP) return true;
    }
    return false;
}

void scheduler_refresh_quantum(const Cpu *cpu) { quantum(needs_quantum(cpu)); }
void scheduler_pause_quantum(void) { quantum(false); }

bool scheduler_has_local_jobs(void) {
    for (u32 slot = 1; slot < TASKS; slot++) {
        TaskState state = tasks[slot].state;
        if (state != TASK_FREE && state != TASK_DONE && state != TASK_REMOTE) return true;
    }
    return false;
}

static SysFrame *interrupt_foreground(Cpu *cpu) {
    console_output('^');
    console_output('C');
    console_output('\n');
    return process_exit_status(cpu, BOOT_INTERRUPTED);
}

static Task *job_after(u32 id) {
    Task *result = 0;
    for (u32 slot = 1; slot < TASKS; slot++) {
        Task *job = &tasks[slot];
        if (job->state != TASK_FREE && job->id > id && (!result || job->id < result->id)) result = job;
    }
    return result;
}

static Task *find_job(u32 id) {
    if (!id) return job_after(0);
    for (u32 slot = 1; slot < TASKS; slot++)
        if (tasks[slot].state != TASK_FREE && tasks[slot].id == id) return &tasks[slot];
    return 0;
}

static void clear_task(Task *task) {
    u8 *bytes = (u8 *)task;
    usize n = sizeof *task;
    __asm__ volatile("rep stosb" : "+D"(bytes), "+c"(n) : "a"(0u) : "memory");
}

static u32 reap(Task *job) {
    u32 status = job->status;
    clear_task(job);
    jobs_used--;
    return status;
}

static void net_finish_wait(void) {
    net_irq_disable();
    net_disarm();
}

static void run_remote(Task *job, Cpu *cpu) {
    if (job->state == TASK_READY) process_wait_end(job->space, true, clock_ns());
    if (job->bench.id) job->bench.assigned = boot_tsc();
    job->worker = cpu;
    job->state = TASK_REMOTE;
    dispatch_to(cpu, job->space);
}

static void save_sample(Task *task, u32 status, u32 cpu) {
    if (status || !task->bench.id || !task->space->sched_sample.end) return;
    task->bench.cpu = cpu;
    task->bench.sample = task->space->sched_sample;
    samples[task->id % BOOT_BACKGROUND_MAX] = task->bench;
}

#ifdef GREENFIELD_AP_READY
static void promote_ready(void) {
    for (u32 i = 0; i < count;) {
        Task *job = &tasks[runnable[(head + i) % TASKS]];
        if (!job->ap_pending) { i++; continue; }
        Cpu *target = idle_secondary();
        if (!target) return;
        for (u32 j = i + 1; j < count; j++)
            runnable[(head + j - 1) % TASKS] = runnable[(head + j) % TASKS];
        count--;
        job->ap_pending = false;
        job->bench.promoted = 1;
        run_remote(job, target);
    }
}
#endif

static void collect_workers(void) {
    for (u32 slot = 1; slot < TASKS; slot++) {
        Task *task = &tasks[slot];
        if (task->state != TASK_REMOTE ||
            load_acquire(&task->worker->dispatch.state) != DISPATCH_DONE) continue;
        u32 cpu = task->worker->id, status = join_secondary(task->worker);
        task->worker = 0;
        save_sample(task, status, cpu);
        save_exit(task, status, cpu);
        space_destroy(task->space);
        task->status = status;
        task->state = TASK_DONE;
    #ifdef GREENFIELD_AP_READY
        promote_ready();
    #endif
    }
}

typedef struct IdleWait {
    u64 deadline;
    bool console, network;
} IdleWait;

static void earlier(IdleWait *wait, u64 at) {
    if (at && (!wait->deadline || at < wait->deadline)) wait->deadline = at;
}

static IdleWait service_waiters(Cpu *cpu, bool idle) {
    collect_workers();
    IdleWait wait = {0};
    for (u32 slot = 0; slot < TASKS; slot++) {
        wait.console |= tasks[slot].state == TASK_CONSOLE;
        wait.network |= tasks[slot].state == TASK_NET;
    }
    Task *foreground = &tasks[0];
    bool can_interrupt = foreground_interruptible(cpu) &&
        (foreground->state == TASK_NET || foreground->state == TASK_SLEEP ||
         foreground->state == TASK_QUERY || foreground->state == TASK_WAIT_WORD);
    wait.network |= thread_network_waiting();
    wait.console |= can_interrupt;
    if (wait.console && idle) console_irq(true);
    u64 now = clock_ns();
    if (can_interrupt && console_take_interrupt()) {
        foreground->interrupted = true;
        enqueue(0, now);
    }
    bool tx = false, device_ok = true;
    if (wait.network) {
        usize budget = idle ? 1 : NET_RX_BUDGET;
#ifdef UEFI_RTL8168_RX_BATCH
        if (idle && net_msi()) budget = NET_RX_BUDGET;
#endif
        net_distribute(budget, idle);
        if (idle) net_arm();
        tx = net_tx_ready();
        device_ok = net_service(now);
        if (device_ok) earlier(&wait, net_deadline());
        earlier(&wait, thread_network_service(now, tx, device_ok));
        net_note_service(now);
    }
    for (u32 slot = 0; slot < TASKS; slot++) {
        Task *task = &tasks[slot];
        if (task->state == TASK_CONSOLE) {
            int byte = console_read_ready();
            if (byte < 0) continue;
            task->saved.rax = (u64)byte;
        } else if (task->state == TASK_NET) {
            if (!net_link_current(task->space)) task->saved.rax = (u64)BOOT_NET_LINK_CHANGED;
            else if (!device_ok) task->saved.rax = (u64)BOOT_NOT_FOUND;
            else if (!tx && !net_owner_ready(task->space, BOOT_THREAD_ANY) && (!task->deadline || now < task->deadline)) {
                earlier(&wait, task->deadline);
                continue;
            }
        } else if (task->state == TASK_WAIT_JOB) {
            Task *job = find_job(task->wait_id);
            if (!job || job->state != TASK_DONE) continue;
            task->saved.rax = reap(job);
        } else if (task->state == TASK_QUERY) {
            if (!query_ready(task->space, task->wait_id)) continue;
        } else if (task->state == TASK_SLEEP) {
            if (now < task->deadline) { earlier(&wait, task->deadline); continue; }
        } else continue;
        enqueue(slot, clock_ns());
    }
    return wait;
}

static void wait_for_interrupt(IdleWait wait) {
    bool net_irq_routed = wait.network && net_irq_enable(net_irq());
    bool network_polling = wait.network && !net_irq_routed && !net_msi();
    bool polling = network_polling || (wait.console && !console_irq_available());
    bool timer = wait.deadline || polling;
    if (timer) {
        u64 now = clock_ns();
        u64 ns = !wait.deadline ? 1000000 : wait.deadline > now ? wait.deadline - now : 1;
        lapic_timer(min_size(ns, polling ? 1000000 : 50000000));
    }
    if (wait.network) net_note_wait(timer);
    u64 before = lapic_idle_wakes;
    interrupt_wait();
    lapic_timer(0);
    if (wait.network && timer && lapic_idle_wakes != before) net_note_timer_wake(network_polling);
    net_irq_disable();
}

static SysFrame *dispatch(Cpu *cpu) {
    running = runnable[head];
    head = (head + 1) % TASKS;
    count--;
    Task *task = &tasks[running];
    process_wait_end(task->space, true, clock_ns());
    task->state = TASK_RUNNING;
#ifdef GREENFIELD_AP_READY
    task->ap_pending = false;
#endif
    if (task->bench.id && !task->bench.assigned) task->bench.assigned = boot_tsc();
    if (cpu->current != task->space) enter_space(cpu, task->space);
    else process_resume(task->space);
    u32 error = load_relaxed(&task->space->thread_error);
    if (error) return process_exit_status(cpu, error);
    if (task->interrupted) {
        task->interrupted = false;
        return interrupt_foreground(cpu);
    }
    scheduler_refresh_quantum(cpu);
    return &task->saved;
}

static SysFrame *schedule(Cpu *cpu) {
    if (count) return dispatch(cpu);
    SysFrame *next = thread_pick(cpu);
    if (next) return next;
    quantum(false);
    for (;;) {
        IdleWait wait = service_waiters(cpu, true);
        if (count || thread_ready(cpu->id)) {
            if (wait.console) console_irq(false);
            if (wait.network) net_finish_wait();
            return count ? dispatch(cpu) : thread_pick(cpu);
        }
        /* Recheck after arming to avoid sleeping through a concurrently posted descriptor. */
        if (wait.network && net_rx_ready()) continue;
#ifdef UEFI_RTL8168_MSI
        if (wait.network && net_msi_pending()) continue;
#endif
        wait_for_interrupt(wait);
    }
}

SysFrame *scheduler_resume_after_thread(Cpu *cpu) { return schedule(cpu); }

static SysFrame *block(Cpu *cpu, SysFrame *frame, TaskState state, u64 deadline) {
    Task *task = &tasks[running];
    task->space = cpu->current;
    task->saved = *frame;
    task->saved.rax = 0;
    task->state = state;
    task->deadline = deadline;
    task->space->wait_started = process_pause(task->space);
    return schedule(cpu);
}

static void wake_task(void *context) {
    Task *task = context;
    enqueue((u32)(task - tasks), clock_ns());
    thread_kick(0);
}

SysFrame *scheduler_wait_word(Cpu *cpu, SysFrame *frame, usize address) {
    Task *task = &tasks[running];
    futex_arm(&task->futex, cpu->current, address, wake_task, task);
    return block(cpu, frame, TASK_WAIT_WORD, 0);
}

void scheduler_thread_failed(Space *space) {
    for (u32 slot = 0; slot < TASKS; slot++) {
        Task *task = &tasks[slot];
        if (task->space != space) continue;
        switch (task->state) {
        case TASK_WAIT_WORD: case TASK_NET: case TASK_SLEEP: case TASK_CONSOLE:
        case TASK_WAIT_JOB: case TASK_QUERY:
            enqueue(slot, clock_ns());
            break;
        default: break;
        }
    }
}

static SysFrame *interrupt_locked(SysFrame *frame, Cpu *cpu, u32 vector) {
#ifdef GREENFIELD_AP_READY
    if (vector == DISPATCH_VECTOR) {
        lapic_eoi();
        if (!cpu->id) collect_workers();
        return frame;
    }
#endif
    if (vector == QUANTUM_VECTOR || vector == THREAD_VECTOR) {
        lapic_eoi();
        if (cpu->id) thread_network_poll(cpu);
        if (cpu->thread) return thread_preempt(cpu, frame);
        if (cpu->id) {
            if (vector == QUANTUM_VECTOR && cpu->current && cpu->current->query_worker)
                exit_secondary(cpu, BOOT_QUERY_TIMEOUT);
            return frame;
        }
        u32 error = load_relaxed(&cpu->current->thread_error);
        if (error) return process_exit_status(cpu, error);
        if (!running && foreground_interruptible(cpu) && console_take_interrupt())
            return interrupt_foreground(cpu);
        (void)service_waiters(cpu, false);
        bool ready_thread = thread_ready(cpu->id);
        if (!count && !ready_thread) {
            scheduler_refresh_quantum(cpu);
            return frame;
        }
        Task *task = &tasks[running];
        task->space = cpu->current;
        task->saved = *frame;
        if (task->preemptions != (u32)-1) task->preemptions++;
        enqueue(running, process_pause(task->space));
        return ready_thread ? thread_pick(cpu) : dispatch(cpu);
    }
    if (vector == SERIAL_VECTOR) console_irq(false);
    lapic_eoi();
    return frame;
}

SysFrame *scheduler_interrupt(SysFrame *frame, Cpu *cpu, u32 vector) {
    if (vector == QUANTUM_VECTOR || vector == THREAD_VECTOR) {
        SysFrame *next = thread_preempt_ap(cpu, frame);
        if (next) return next;
    }
    kernel_lock(cpu);
    SysFrame *next = interrupt_locked(frame, cpu, vector);
    kernel_unlock(cpu);
    return next;
}

void scheduler_discard_job(void) {
    for (u32 slot = 1; slot < TASKS; slot++) {
        Task *job = &tasks[slot];
        futex_disarm(&job->futex);
        if (job->worker) (void)join_secondary(job->worker);
        if (job->space && job->space->vm.root) space_destroy(job->space);
        clear_task(job);
    }
    head = count = 0;
    jobs_used = 0;
    quantum(false);
}

SysFrame *scheduler_finish_job(Cpu *cpu, u32 status) {
    Task *job = &tasks[running];
    leave_space(cpu);
    save_sample(job, status, 0);
    save_exit(job, status, 0);
    space_destroy(job->space);
    job->status = status;
    job->state = TASK_DONE;
    (void)service_waiters(cpu, false);
    return schedule(cpu);
}

bool scheduler_is_job(const Cpu *cpu) {
    for (u32 i = 0; i < BOOT_BACKGROUND_MAX; i++)
        if (cpu->current == &background[i]) return true;
    return false;
}

bool scheduler_allows_call(const Cpu *cpu, u64 op) {
    if (op == BOOT_EXIT || op == BOOT_CPU_ID || op == BOOT_CLOCK_SCALE || op == BOOT_RANDOM) return true;
    if (!scheduler_is_job(cpu)) {
        if (!cpu->id) return true;
        /* Only the exclusive foreground AP handoff grants shared-state syscalls. */
        if (!cpu->current->on_ap) return false;
        switch (op) {
        case BOOT_WRITE: case BOOT_ERROR:
        case BOOT_VM_RESERVE: case BOOT_VM_COMMIT: case BOOT_VM_DECOMMIT: case BOOT_VM_RELEASE:
        case BOOT_FILE_LIST: case BOOT_FILE_READ: case BOOT_FILE_STORE: case BOOT_FILE_TOUCH:
            return true;
        default:
            return false;
        }
    }
    if (cpu->id) return false;
    return cpu->current->may_net && op != BOOT_READ && op != BOOT_RUN &&
           op != BOOT_START && op != BOOT_JOB && op != BOOT_FILE_LIST &&
           op != BOOT_FILE_READ && op != BOOT_FILE_STORE && op != BOOT_FILE_TOUCH &&
           op != BOOT_FILE_REMOVE;
}

SysFrame *scheduler_sample(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    Space *space = cpu->current;
    frame->rax = (u64)BOOT_INVALID;
    if (!space->may_sched_bench) return frame;
    BootSchedSample sample;
    if (len == sizeof(BootSchedSample) && arg % _Alignof(BootSchedSample) == 0 &&
        scheduler_is_job(cpu) && copy_from_user(&space->vm, &sample, arg, len)) {
        if (!sample.start || sample.end < sample.start) return frame;
        space->sched_sample = sample;
        return process_exit_status(cpu, 0);
    }
    if (!cpu->id && !scheduler_is_job(cpu) && len == sizeof(BootSchedResult) &&
        arg % _Alignof(BootSchedResult) == 0 && user_range(&space->vm, arg, len, true)) {
        u32 id;
        if (!copy_from_user(&space->vm, &id, arg + __builtin_offsetof(BootSchedResult, id), sizeof id))
            return frame;
        const BootSchedResult *result = &samples[id % BOOT_BACKGROUND_MAX];
        if (!id || id != result->id) frame->rax = (u64)BOOT_NOT_FOUND;
        else if (copy_to_user(&space->vm, arg, result, sizeof *result)) frame->rax = 0;
    }
    return frame;
}

static u32 snapshot_state(TaskState state) {
    switch (state) {
    case TASK_RUNNING: return BOOT_PROC_RUNNING;
    case TASK_READY: return BOOT_PROC_READY;
    case TASK_CONSOLE: return BOOT_PROC_CONSOLE;
    case TASK_NET: return BOOT_PROC_NET;
    case TASK_WAIT_JOB: return BOOT_PROC_JOB;
    case TASK_QUERY: return BOOT_PROC_QUERY;
    case TASK_SLEEP: case TASK_WAIT_WORD: return BOOT_PROC_SLEEP;
    default: panic("invalid process snapshot state");
    }
}

static void snapshot(Cpu *cpu, BootProcessList *list) {
    list->now_ns = clock_ns();
    list->count = 0;
    list->jobs_used = jobs_used;
    list->jobs_peak = jobs_peak;
    list->job_full = job_full;
    for (u32 i = 0; i <= cpu->chain->depth; i++)
        process_report(&list->rows[list->count++], &cpu->chain->spaces[i], list->now_ns, 0,
                       i < cpu->chain->depth ? BOOT_PROC_CHILD : snapshot_state(tasks[0].state));
    for (const Task *job = job_after(0); job; job = job_after(job->id)) {
        BootProcess *row = &list->rows[list->count++];
        if (job->state == TASK_DONE) *row = job->finished;
        else {
            const Cpu *worker = job->state == TASK_REMOTE ? job->worker : 0;
            u32 state = worker ? load_acquire(&worker->dispatch.state) : DISPATCH_IDLE;
            process_report(row, job->space, list->now_ns, worker ? worker->id : 0, !worker ? snapshot_state(job->state) :
                           state == DISPATCH_DONE ? BOOT_PROC_DONE :
                           state == DISPATCH_QUEUED ? BOOT_PROC_READY : BOOT_PROC_RUNNING);
            row->job = job->id;
            row->preemptions = job->preemptions;
            if (state == DISPATCH_DONE) {
                row->private_kib = row->reserved_kib = row->shared_kib = 0;
                row->status = worker->dispatch.status;
                row->ap_ticks += worker->dispatch.run_ticks;
            }
        }
    }
    query_report(list);
}

SysFrame *scheduler_call(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    Space *current = cpu->current;
    BootChain *chain = cpu->chain;
    switch (frame->rax) {
    case BOOT_PROCESSES: {
        if (!chain || cpu->id || len != sizeof(BootProcessList) || arg % _Alignof(BootProcessList) ||
            !user_range(&current->vm, arg, len, true)) break;
        BootProcessList list;
        void *bytes = &list;
        usize size = sizeof list;
        __asm__ volatile("rep stosb" : "+D"(bytes), "+c"(size) : "a"(0u) : "memory");
        snapshot(cpu, &list);
        usize used = __builtin_offsetof(BootProcessList, rows) + list.count * sizeof(BootProcess);
        if (!copy_to_user(&current->vm, arg, &list, used)) break;
        frame->rax = 0;
        return frame;
    }
    case BOOT_SLEEP:
        if (!chain || cpu->id || len || !arg || arg > 5000) break;
        return block(cpu, frame, TASK_SLEEP, clock_ns() + arg * 1000000ull);
    case BOOT_QUERY_WAIT:
        if (!current->may_query || !arg || arg > 3 || len) break;
        if (query_ready(current, arg)) { frame->rax = 0; return frame; }
        tasks[running].wait_id = (u32)arg;
        return block(cpu, frame, TASK_QUERY, 0);
    case BOOT_READ: {
        if (!chain || (chain->depth != 1 && !current->may_input) || arg || len) break;
        if (chain->depth == 1) boot_ready();
        int byte = console_read_ready();
        if (byte < 0) return block(cpu, frame, TASK_CONSOLE, 0);
        frame->rax = (u64)byte;
        return frame;
    }
    case BOOT_START: {
        BootArgs args;
        if (!chain || chain->depth != 1 || len != sizeof args ||
            arg % _Alignof(BootArgs) || !copy_from_user(&current->vm, &args, arg, len)) break;
        collect_workers();
        u32 slot = 1;
        while (slot < TASKS && tasks[slot].state != TASK_FREE) slot++;
        if (slot == TASKS || next_id == (u32)-1) {
            if (slot == TASKS) job_full++;
            frame->rax = (u64)BOOT_NO_SPACE;
            return frame;
        }
        if (args.output[0]) break;
        Space *space = &background[slot - 1];
        i64 status = prepare_child(chain->depth, current->pid, space, &args);
        if (status < 0) {
            frame->rax = (u64)status;
            return frame;
        }
        if (!space->may_background) {
            space_destroy(space);
            break;
        }
        Task *job = &tasks[slot];
        job->space = space;
        job->id = ++next_id;
        jobs_used++;
        jobs_peak = (u32)max_size(jobs_peak, jobs_used);
        if (space->may_sched_bench) {
            job->bench.id = job->id;
            job->bench.queued = boot_tsc();
        }
        Cpu *target = space->may_net ? 0 : idle_secondary();
        if (target) {
            run_remote(job, target);
        } else {
#ifdef GREENFIELD_AP_READY
            job->ap_pending = !space->may_net;
#endif
            job->saved = (SysFrame){.rdi = USER_ARGS, .ip = space->entry, .cs = 0x23,
                                    .flags = 0x202, .sp = USER_STACK_TOP - sizeof(u64), .ss = 0x1b};
            enqueue(slot, clock_ns());
            quantum(true);
        }
        frame->rax = job->id;
        return frame;
    }
    case BOOT_JOB: {
        if (!chain || chain->depth != 1 || arg > BOOT_JOB_NEXT || len > (u32)-1) break;
        collect_workers();
        Task *job = arg == BOOT_JOB_NEXT ? job_after((u32)len) : find_job((u32)len);
        if (!job) frame->rax = (u64)BOOT_NOT_FOUND;
        else if (arg == BOOT_JOB_NEXT) frame->rax = job->id;
        else if (arg == BOOT_JOB_PREEMPTIONS) frame->rax = job->preemptions;
        else if (arg == BOOT_JOB_STATUS) frame->rax = job->state == TASK_DONE ? job->status : BOOT_JOB_RUNNING;
        else if (job->state == TASK_DONE) frame->rax = reap(job);
        else {
            tasks[running].wait_id = job->id;
            return block(cpu, frame, TASK_WAIT_JOB, 0);
        }
        return frame;
    }
    case BOOT_NET_IDLE: {
        if (!current->net_opened || (len && len != BOOT_NET_IDLE_DRAIN)) break;
        if (!net_link() || !net_link_current(current)) {
            frame->rax = (u64)BOOT_NET_LINK_CHANGED;
            return frame;
        }
        u64 now = clock_ns();
        if (len == BOOT_NET_IDLE_DRAIN) {
            net_distribute(NET_RX_BUDGET, false);
            net_note_service(now);
        }
        if (net_owner_ready(current, thread_pinned(cpu) ? cpu->id : BOOT_THREAD_ANY) || net_ready()) {
            frame->rax = net_service(now) ? 0 : (u64)BOOT_NOT_FOUND;
            net_finish_wait();
            return frame;
        }
        u64 deadline = arg == BOOT_NET_NO_DEADLINE ? 0 : now + (arg ? min_size(arg, 50000000) : 1000000);
        if (cpu->thread) return thread_network_wait(cpu, frame, deadline);
        return block(cpu, frame, TASK_NET, deadline);
    }
    default:
        break;
    }
    frame->rax = (u64)BOOT_INVALID;
    return frame;
}
