#ifndef GREENFIELD_PROCESS_COMMANDS_H
#define GREENFIELD_PROCESS_COMMANDS_H

#include "commands.h"

#define PROC_COLUMNS "PID PPID JOB CPU STATE RUN_MS PRIVATE_KIB RESERVED_KIB SHARED_KIB PREEMPT EXIT READY_MS MAX_READY_MS BLOCK_MS AP_TICKS COMMAND"

static inline bool proc_number(const char *text, u64 *out) {
    if (!*text) return false;
    u64 n = 0;
    for (; *text; text++) {
        u64 digit = (u64)(u8)*text - '0';
        if (digit > 9 || n > (~(u64)0 - digit) / 10) return false;
        n = n * 10 + digit;
    }
    *out = n;
    return true;
}

static inline void proc_snapshot(BootProcessList *list) {
    if (boot_call(BOOT_PROCESSES, (usize)list, sizeof *list) || list->count > BOOT_PROC_MAX) {
        BOOT_WARN("process diagnostics: cannot read scheduler snapshot\n");
        boot_exit(1);
    }
}

static inline const char *proc_state(u32 state) {
    switch (state) {
    case BOOT_PROC_RUNNING: return "running";
    case BOOT_PROC_READY: return "ready";
    case BOOT_PROC_CONSOLE: return "console";
    case BOOT_PROC_NET: return "network";
    case BOOT_PROC_CHILD: return "child";
    case BOOT_PROC_JOB: return "job";
    case BOOT_PROC_QUERY: return "query";
    case BOOT_PROC_SLEEP: return "sleep";
    case BOOT_PROC_WORKER_IDLE: return "worker-idle";
    case BOOT_PROC_DONE: return "done";
    default: return "unknown";
    }
}

static inline void proc_field(u64 value) {
    command_decimal(value);
    COMMAND_TEXT(" ");
}

static inline void proc_jobs(const BootProcessList *list) {
    COMMAND_TEXT("Jobs: ");
    command_decimal(list->jobs_used);
    COMMAND_TEXT("/");
    command_decimal(BOOT_BACKGROUND_MAX);
    COMMAND_TEXT(" peak ");
    command_decimal(list->jobs_peak);
    COMMAND_TEXT(" full ");
    command_decimal(list->job_full);
    COMMAND_TEXT("\n");
}

static inline void proc_row(const BootProcess *p) {
    proc_field(p->pid);
    proc_field(p->parent);
    if (p->job) proc_field(p->job);
    else COMMAND_TEXT("- ");
    if (p->cpu == BOOT_PROC_NO_CPU) COMMAND_TEXT("- ");
    else proc_field(p->cpu);
    const char *state = proc_state(p->state);
    command_write(state, command_length(state));
    COMMAND_TEXT(" ");
    if (p->cpu == 0) proc_field(p->run_ns / 1000000);
    else COMMAND_TEXT("- ");
    proc_field(p->private_kib);
    proc_field(p->reserved_kib);
    proc_field(p->shared_kib);
    proc_field(p->preemptions);
    if (p->state == BOOT_PROC_DONE) proc_field(p->status);
    else COMMAND_TEXT("- ");
    proc_field(p->ready_ns / 1000000);
    proc_field(p->max_ready_ns / 1000000);
    proc_field(p->blocked_ns / 1000000);
    if (p->cpu && (p->ap_ticks || p->state == BOOT_PROC_DONE || p->state == BOOT_PROC_WORKER_IDLE))
        proc_field(p->ap_ticks);
    else COMMAND_TEXT("- ");
    command_write(p->name, command_length(p->name));
}

#endif
