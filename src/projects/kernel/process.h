#ifndef GREENFIELD_KERNEL_PROCESS_H
#define GREENFIELD_KERNEL_PROCESS_H

#include "cpu.h"
#include "kernel_boot.h"
#include "vm.h"

typedef struct Space {
    VmSpace vm;
    usize entry;
    u32 output, link_generation;
    bool may_shutdown, may_net, may_configure_net, on_ap, may_background, net_opened;
    bool may_query, query_worker, may_block, may_input, may_sched_bench;
    BootSchedSample sched_sample;
} Space;

enum { BOOT_DEPTH = 3 };
typedef struct BootChain {
    Space spaces[BOOT_DEPTH];
    SysFrame resume[BOOT_DEPTH - 1];
    u32 depth;
} BootChain;

void enter_space(Cpu *cpu, Space *space);
_Noreturn void start_program(Cpu *cpu, Space *space);
void space_destroy(Space *space);
i64 prepare_child(u32 depth, Space *child, const BootArgs *args);
i64 prepare_init(Space *space);
i64 prepare_query_worker(Space *space, const Space *owner);
SysFrame *process_call(Cpu *cpu, SysFrame *frame, usize arg, usize len);
SysFrame *process_exit_status(Cpu *cpu, u32 status);

#endif
