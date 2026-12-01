#ifndef GREENFIELD_KERNEL_THREAD_H
#define GREENFIELD_KERNEL_THREAD_H

#include "cpu.h"

typedef struct FutexWait {
    struct FutexWait *next, **previous;
    struct Space *space;
    usize address;
    void (*wake)(void *context);
    void *context;
} FutexWait;

/* Finish arming a waiter and release the bucket held by thread_call. */
void futex_arm(FutexWait *wait, struct Space *space, usize address,
               void (*wake)(void *context), void *context);
void futex_disarm(FutexWait *wait);
bool thread_ready(u32 cpu);
SysFrame *thread_pick(Cpu *cpu);
SysFrame *thread_preempt(Cpu *cpu, SysFrame *frame);
SysFrame *thread_preempt_ap(Cpu *cpu, SysFrame *frame);
SysFrame *thread_exit(Cpu *cpu, u32 status);
void thread_stop_space(struct Space *space);
SysFrame *thread_call(Cpu *cpu, SysFrame *frame, usize arg, usize len);
bool thread_futex_fast(Cpu *cpu, u64 op, usize arg, usize len);
SysFrame *thread_futex_park_ap(Cpu *cpu, SysFrame *frame, usize arg, usize len);
bool thread_allows_call(const Cpu *cpu, u64 op);
bool thread_pinned(const Cpu *cpu);
bool thread_network_waiting(void);
u64 thread_network_service(u64 now, bool tx, bool device_ok);
bool thread_network_rx_ready(struct Space *space, u32 cpu);
void thread_network_poll(Cpu *cpu);
bool thread_has_local_net_waiters(u32 cpu);
SysFrame *thread_network_wait(Cpu *cpu, SysFrame *frame, u64 deadline);

#endif
