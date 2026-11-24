#ifndef GREENFIELD_KERNEL_QUERY_H
#define GREENFIELD_KERNEL_QUERY_H

#include "cpu.h"

i64 query_call(struct Space *owner, u64 op, usize arg, usize len);
void query_close(struct Space *owner);
bool query_ready(const struct Space *owner, usize ticket);
void query_watchdog(bool enable);
_Noreturn void query_worker_done(Cpu *cpu, usize value, usize size);
Cpu *query_cpu(u32 slot);
void query_report(BootProcessList *list);

#endif
