#include "process.h"
#include "boot_image.h"
#include "kernel.h"
#include "net.h"
#include "ramfs.h"
#include "scheduler.h"
#include "query.h"
#include "thread.h"
#ifdef GREENFIELD_BLOCK
#include "drivers/block.h"
#endif

extern _Noreturn void enter_user(usize ip, usize sp, usize args);
static u64 next_pid;

static void identify(Space *space, const BootImage *image, u64 parent) {
    if (next_pid == ~(u64)0) panic("process ID space exhausted");
    space->pid = ++next_pid;
    space->parent = parent;
    space->name = image->name;
}

void process_resume(Space *space) { space->run_started = clock_ns(); }

u64 process_pause(Space *space) {
    if (!space || !space->run_started) return 0;
    u64 now = clock_ns();
    if (now >= space->run_started) space->run_ns += now - space->run_started;
    space->run_started = 0;
    return now;
}

static u64 wait_elapsed(const Space *space, u64 now) {
    return space->wait_started && now >= space->wait_started ? now - space->wait_started : 0;
}

void process_wait_end(Space *space, bool ready, u64 now) {
    u64 elapsed = wait_elapsed(space, now);
    if (ready) {
        space->ready_ns += elapsed;
        space->max_ready_ns = max_size(space->max_ready_ns, elapsed);
    } else space->blocked_ns += elapsed;
    space->wait_started = 0;
}

void process_report(BootProcess *row, const Space *space, u64 now, u32 cpu, u32 state) {
    *row = (BootProcess){.pid = space->pid, .parent = space->parent, .cpu = cpu, .state = state,
        .private_kib = load_relaxed(&space->vm.user_pages) * (PAGE / KiB), .shared_kib = space->vm.shared_size / KiB,
        .ready_ns = space->ready_ns, .max_ready_ns = space->max_ready_ns, .blocked_ns = space->blocked_ns,
        .ap_ticks = space->ap_ticks};
    if (!cpu) {
        row->run_ns = space->run_ns;
        if (space->run_started && now >= space->run_started)
            row->run_ns += now - space->run_started;
        u64 waiting = wait_elapsed(space, now);
        if (state == BOOT_PROC_READY) {
            row->ready_ns += waiting;
            row->max_ready_ns = max_size(row->max_ready_ns, waiting);
        } else if (state != BOOT_PROC_RUNNING && state != BOOT_PROC_DONE) row->blocked_ns += waiting;
    }
    row->reserved_kib = __atomic_load_n(&space->vm.reserved_size, __ATOMIC_RELAXED) / KiB;
    for (usize i = 0; i + 1 < sizeof row->name && space->name[i]; i++) row->name[i] = space->name[i];
}

static void save_fp(Cpu *cpu) {
#ifdef GREENFIELD_USER_SIMD
    if (cpu->fp) {
        __asm__ volatile("fxsave64 %0" : "=m"(cpu->fp->bytes));
        cpu->fp->valid = true;
        cpu->fp = 0;
    }
#else
    (void)cpu;
#endif
}

void enter_thread_space(Cpu *cpu, Space *space, FxState *fp) {
    if (!cpu->id && !cpu->thread) process_pause(cpu->current);
    save_fp(cpu);
#ifdef GREENFIELD_USER_SIMD
    _Alignas(16) static const u8 initial_fp[512] = {0x7f, 3, [24] = 0x80, [25] = 0x1f};
    if (fp->valid) __asm__ volatile("fxrstor64 %0" :: "m"(fp->bytes));
    else __asm__ volatile("fxrstor64 %0" :: "m"(initial_fp));
    cpu->fp = fp;
#else
    (void)fp;
#endif
    cpu->current = space;
    vm_switch_space(cpu, &space->vm);
}

void enter_space(Cpu *cpu, Space *space) {
#ifdef GREENFIELD_USER_SIMD
    enter_thread_space(cpu, space, &space->fp);
#else
    enter_thread_space(cpu, space, 0);
#endif
    if (!cpu->id) process_resume(space);
    else cpu->ap_run_started = boot_tsc();
}

void leave_space(Cpu *cpu) {
    if (!cpu->id && !cpu->thread) process_pause(cpu->current);
    save_fp(cpu);
    vm_switch_space(cpu, 0);
    cpu->current = 0;
}

_Noreturn void start_program(Cpu *cpu, Space *s) {
    enter_space(cpu, s);
    if (!cpu->id) scheduler_refresh_quantum(cpu);
    kernel_unlock(cpu);
    enter_user(s->entry, USER_STACK_TOP - sizeof(u64), s->vm.args ? USER_ARGS : 0);
}

void space_destroy(Space *s) {
    thread_stop_space(s);
#ifdef GREENFIELD_BLOCK
    if (s->may_block) block_detach(&s->vm);
#endif
    if (s->may_query) query_close(s);
    if (s->net_opened) net_space_destroy(s);
    vm_destroy(&s->vm);
    u8 *dst = (u8 *)s;
    usize n = sizeof *s;
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(0u) : "memory");
}

#ifdef GREENFIELD_SSH
static usize capture_target;
static char capture_data[BOOT_CAPTURE_MAX];
static usize capture_size;
static bool capture_truncated;

void process_capture_write(const u8 *bytes, usize len) {
    usize n = min_size(len, sizeof capture_data - capture_size);
    for (usize i = 0; i < n; i++) capture_data[capture_size++] = (char)bytes[i];
    capture_truncated |= n != len;
}
#endif

static usize word_len(const char word[BOOT_WORD]) {
    usize n = 0;
    while (n < BOOT_WORD && word[n]) n++;
    return n;
}

static bool name_is(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static i64 prepare_program(u32 depth, u64 parent, Space *child, const BootArgs *args, u64 required) {
    if (!args->count || args->count > BOOT_ARG_MAX || !args->word[0][0] ||
        word_len(args->output) == BOOT_WORD || (args->append && !args->output[0])) return BOOT_INVALID;
    for (u32 i = 0; i < args->count; i++)
        if (word_len(args->word[i]) == BOOT_WORD) return BOOT_INVALID;

    const BootImage *image = boot_images;
    while (image != boot_images_end && !name_is(args->word[0], image->name)) image++;
    if (image == boot_images_end || (image->flags & (IMAGE_INITIAL | IMAGE_QUERY_WORKER))) return BOOT_NOT_FOUND;
    if ((image->flags & required) != required) return BOOT_UNSUPPORTED;
    if (depth == 0) {
        if (!(image->flags & IMAGE_INIT_CHILD) || args->count != 1 || args->output[0])
            return BOOT_INVALID;
    } else if (image->flags & IMAGE_INIT_CHILD) return BOOT_NOT_FOUND;
    if ((image->flags & IMAGE_NO_ARGS) && args->count != 1)
        return BOOT_INVALID;
    if ((image->flags & (IMAGE_INPUT | IMAGE_SHUTDOWN)) && args->output[0])
        return BOOT_INVALID;
    i64 status = vm_load(&child->vm, image->start, image->end, &child->entry);
    if (status) {
        if (status == BOOT_INVALID) serial_text("kernel: invalid program ELF\n");
        return status;
    }
    BootArgs *copy = vm_alloc_args(&child->vm);
    if (!copy) {
        space_destroy(child);
        return BOOT_NO_MEMORY;
    }
    if (args->output[0]) {
        i64 file = ram_open(args->output, !args->append);
        if (file < 0) {
            space_destroy(child);
            return file;
        }
        child->output = (u32)file;
    }
    copy->count = args->count;
    for (u32 i = 0; i < args->count; i++) {
        usize n = word_len(args->word[i]);
        for (usize j = 0; j < n; j++) copy->word[i][j] = args->word[i][j];
    }
    child->may_shutdown = (image->flags & IMAGE_SHUTDOWN) != 0;
    child->may_configure_net = (image->flags & IMAGE_NET_CONFIG) != 0;
    child->may_net = (image->flags & IMAGE_NET) != 0;
    child->on_ap = (image->flags & IMAGE_AP) != 0;
    child->may_background = (image->flags & IMAGE_BACKGROUND) != 0;
    child->may_query = (image->flags & IMAGE_QUERY_OWNER) != 0;
    child->may_block = (image->flags & IMAGE_BLOCK) != 0;
#ifndef GREENFIELD_VM_BKL
    if (!child->may_net && !child->may_query && !child->may_block) child->vm.mapping_lock = &child->vm_mapping_lock;
#endif
    child->may_input = (image->flags & IMAGE_INPUT) != 0;
    child->may_test_rtl8168 = (image->flags & IMAGE_RTL8168_TEST) != 0;
    child->may_sched_bench = (image->flags & IMAGE_SCHED_BENCH) != 0;
#ifdef GREENFIELD_SSH
    child->may_run_remote = (image->flags & IMAGE_SSH_SERVER) != 0;
#endif
    if (child->on_ap && (child->may_net || child->may_shutdown || child->may_configure_net ||
        child->may_block || child->may_input))
        panic("secondary CPU program requires a boot CPU device");
    identify(child, image, parent);
    return 0;
}

i64 prepare_child(u32 depth, u64 parent, Space *child, const BootArgs *args) {
    return prepare_program(depth, parent, child, args, 0);
}

i64 prepare_query_worker(Space *space, const Space *owner) {
    for (const BootImage *image = boot_images; image != boot_images_end; image++) {
        if (!(image->flags & IMAGE_QUERY_WORKER)) continue;
        i64 status = vm_load(&space->vm, image->start, image->end, &space->entry);
        if (status) return status;
        if (!vm_alloc_args(&space->vm) || !vm_share_snapshot(&space->vm, &owner->vm)) {
            space_destroy(space);
            return BOOT_NO_MEMORY;
        }
        space->query_worker = true;
        identify(space, image, owner->pid);
        return 0;
    }
    return BOOT_NOT_FOUND;
}

i64 prepare_init(Space *space) {
    const BootImage *init = 0;
    for (const BootImage *image = boot_images; image != boot_images_end; image++) {
        if (!(image->flags & IMAGE_INITIAL)) continue;
        if (init) panic("multiple initial boot programs");
        init = image;
    }
    if (!init) panic("missing initial boot program");
    i64 status = vm_load(&space->vm, init->start, init->end, &space->entry);
    if (!status) identify(space, init, 0);
    return status;
}

SysFrame *process_call(Cpu *cpu, SysFrame *frame, usize arg, usize len) {
    Space *current = cpu->current;
    BootChain *chain = cpu->chain;
    u32 depth = chain ? chain->depth : BOOT_DEPTH - 1;
    switch (frame->rax) {
    case BOOT_RUN:
#ifdef GREENFIELD_SSH
    case BOOT_RUN_CAPTURE:
#endif
    {
        BootArgs args;
        u64 required = 0;
#ifdef GREENFIELD_SSH
        usize capture = 0;
        if (frame->rax == BOOT_RUN_CAPTURE) {
            if (!chain || depth != 2 || !current->may_run_remote || capture_target ||
                len != sizeof(BootCapture) || arg % _Alignof(BootCapture) ||
                !user_range(&current->vm, arg, len, true) ||
                !copy_from_user(&current->vm, &args, arg + __builtin_offsetof(BootCapture, args),
                                sizeof args)) break;
            capture = arg;
            if (args.output[0] || args.append) break;
            required = IMAGE_REMOTE;
        } else
#endif
        {
            if (!chain || depth >= 2 || len != sizeof args || arg % _Alignof(BootArgs) ||
                !copy_from_user(&current->vm, &args, arg, len)) break;
        }
        Space *child = &chain->spaces[depth + 1];
        i64 status = prepare_program(depth, current->pid, child, &args, required);
        if (status < 0) {
            frame->rax = (u64)status;
            return frame;
        }
        Cpu *target = depth == 1 && child->on_ap && !scheduler_has_local_jobs() ? idle_secondary() : 0;
        if (target) {
            /* Shared-state AP commands borrow the BSP's exclusive kernel access. */
            scheduler_pause_quantum();
            current->wait_started = process_pause(current);
            dispatch_to(target, child);
            frame->rax = join_secondary(target);
            space_destroy(child);
            process_wait_end(current, false, clock_ns());
            process_resume(current);
            scheduler_refresh_quantum(cpu);
            return frame;
        }
#ifdef GREENFIELD_SSH
        if (capture) {
            capture_target = capture;
            capture_size = 0;
            capture_truncated = false;
            child->capture_output = true;
        }
#endif
        chain->resume[depth++] = *frame;
        chain->depth = depth;
        if (depth == 1) boot_mark(BOOT_SHELL_LOADED);
        current->wait_started = process_pause(current);
        start_program(cpu, child);
    }
    case BOOT_EXIT:
        if (arg > 255) break;
        if (cpu->thread) return thread_exit(cpu, (u32)arg);
        return process_exit_status(cpu, (u32)arg);
    case BOOT_SHUTDOWN:
        if (!chain || !current->may_shutdown || arg || len) break;
        if (!guest_poweroff_supported()) { frame->rax = (u64)BOOT_UNSUPPORTED; return frame; }
        serial_text("shutdown: powering off guest\n");
        leave_space(cpu);
        scheduler_discard_job();
        while (depth) space_destroy(&chain->spaces[depth--]);
        space_destroy(&chain->spaces[0]);
#ifdef GREENFIELD_BLOCK
        block_shutdown();
#endif
        if (!vm_all_pages_reclaimed()) panic("physical page leak at shutdown");
        serial_text("kernel: shutdown complete; all allocated pages reclaimed\n");
        stop(0x10);
    case BOOT_REBOOT:
        if (!chain || !current->may_shutdown || arg || len) break;
        frame->rax = (u64)platform_reboot();
        return frame;
    default:
        break;
    }

    frame->rax = (u64)BOOT_INVALID;
    return frame;
}

SysFrame *process_exit_status(Cpu *cpu, u32 status) {
    BootChain *chain = cpu->chain;
    if (!chain) exit_secondary(cpu, status);
    if (scheduler_is_job(cpu)) return scheduler_finish_job(cpu, status);
    Space *space = cpu->current;
#ifdef GREENFIELD_SSH
    bool captured = space->capture_output;
#endif
    leave_space(cpu);
    space_destroy(space);
    if (chain->depth) {
        u32 depth = --chain->depth;
        process_wait_end(&chain->spaces[depth], false, clock_ns());
        enter_space(cpu, &chain->spaces[depth]);
        u32 error = load_relaxed(&cpu->current->thread_error);
        if (error) return process_exit_status(cpu, error);
        chain->resume[depth].rax = status;
#ifdef GREENFIELD_SSH
        if (captured) {
            const VmSpace *vm = &cpu->current->vm;
            if (!copy_to_user(vm, capture_target + __builtin_offsetof(BootCapture, data),
                              capture_data, capture_size) ||
                !copy_to_user(vm, capture_target + __builtin_offsetof(BootCapture, size),
                              &capture_size, sizeof capture_size) ||
                !copy_to_user(vm, capture_target + __builtin_offsetof(BootCapture, truncated),
                              &capture_truncated, sizeof capture_truncated))
                chain->resume[depth].rax = (u64)BOOT_INVALID;
            capture_target = 0;
        }
#endif
        scheduler_refresh_quantum(cpu);
        return &chain->resume[depth];
    }
    scheduler_discard_job();
#ifdef GREENFIELD_BLOCK
    block_shutdown();
#endif
    if (!vm_all_pages_reclaimed()) panic("physical page leak");
    if (status) panic("init exited with failure");
    serial_text("kernel: init exited 0; all allocated pages reclaimed\n");
    stop(0x10);
}
