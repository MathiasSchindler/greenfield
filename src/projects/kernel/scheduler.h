#ifndef GREENFIELD_KERNEL_SCHEDULER_H
#define GREENFIELD_KERNEL_SCHEDULER_H

#include "cpu.h"

bool scheduler_allows_call(const Cpu *cpu, u64 op);
SysFrame *scheduler_call(Cpu *cpu, SysFrame *frame, usize arg, usize len);
SysFrame *scheduler_sample(Cpu *cpu, SysFrame *frame, usize arg, usize len);
bool scheduler_is_job(const Cpu *cpu);
bool scheduler_has_local_jobs(void);
void scheduler_refresh_quantum(const Cpu *cpu);
void scheduler_pause_quantum(void);
SysFrame *scheduler_finish_job(Cpu *cpu, u32 status);
SysFrame *scheduler_wait_word(Cpu *cpu, SysFrame *frame, usize address);
void scheduler_thread_failed(struct Space *space);
SysFrame *scheduler_resume_after_thread(Cpu *cpu);
void scheduler_discard_job(void);

#endif
