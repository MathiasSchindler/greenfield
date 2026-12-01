#ifndef GREENFIELD_KERNEL_PROCESS_H
#define GREENFIELD_KERNEL_PROCESS_H

#include "cpu.h"
#include "kernel_boot.h"
#include "vm.h"

typedef struct FxState {
#ifdef GREENFIELD_USER_SIMD
    _Alignas(16) u8 bytes[512];
#endif
    bool valid;
} FxState;

typedef struct Space {
    VmSpace vm;
    const char *name;
    u64 pid, parent, run_ns, run_started;
    u64 ready_ns, max_ready_ns, blocked_ns, wait_started, ap_ticks;
    usize entry;
    u32 output, link_generation;
    bool may_shutdown, may_net, may_configure_net, on_ap, may_background, net_opened;
    bool may_query, query_worker, may_block, may_input, may_sched_bench, may_test_rtl8168;
    u32 thread_count, thread_error;
    bool thread_stopping, vm_mapping_lock;
#ifdef GREENFIELD_SSH
    bool may_run_remote, capture_output;
#endif
    BootSchedSample sched_sample;
#ifdef GREENFIELD_USER_SIMD
    FxState fp;
#endif
} Space;

enum {
    BOOT_DEPTH =
#ifdef GREENFIELD_SSH
    4
#else
    3
#endif
};
typedef struct BootChain {
    Space spaces[BOOT_DEPTH];
    SysFrame resume[BOOT_DEPTH - 1];
    u32 depth;
} BootChain;

void enter_space(Cpu *cpu, Space *space);
void enter_thread_space(Cpu *cpu, Space *space, FxState *fp);
void leave_space(Cpu *cpu);
u64 process_pause(Space *space);
void process_resume(Space *space);
void process_wait_end(Space *space, bool ready, u64 now);
void process_report(BootProcess *row, const Space *space, u64 now, u32 cpu, u32 state);
_Noreturn void start_program(Cpu *cpu, Space *space);
void space_destroy(Space *space);
i64 prepare_child(u32 depth, u64 parent, Space *child, const BootArgs *args);
i64 prepare_init(Space *space);
i64 prepare_query_worker(Space *space, const Space *owner);
SysFrame *process_call(Cpu *cpu, SysFrame *frame, usize arg, usize len);
SysFrame *process_exit_status(Cpu *cpu, u32 status);
#ifdef GREENFIELD_SSH
void process_capture_write(const u8 *bytes, usize len);
#endif

#endif
