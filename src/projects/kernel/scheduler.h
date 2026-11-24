#ifndef GREENFIELD_KERNEL_SCHEDULER_H
#define GREENFIELD_KERNEL_SCHEDULER_H

#include "cpu.h"

bool scheduler_allows_call(const Cpu *cpu, u64 op);
SysFrame *scheduler_call(Cpu *cpu, SysFrame *frame, usize arg, usize len);
SysFrame *scheduler_sample(Cpu *cpu, SysFrame *frame, usize arg, usize len);
bool scheduler_is_job(const Cpu *cpu);
void scheduler_refresh_quantum(const Cpu *cpu);
SysFrame *scheduler_wait_ap(Cpu *cpu, SysFrame *frame, Cpu *worker, struct Space *child);
SysFrame *scheduler_finish_job(Cpu *cpu, u32 status);
void scheduler_discard_job(void);

#endif
