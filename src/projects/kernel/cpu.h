#ifndef GREENFIELD_KERNEL_CPU_H
#define GREENFIELD_KERNEL_CPU_H

#include "base.h"
#include "kernel_boot.h"
#include "cpu_offsets.h"

struct Space;
struct BootChain;
struct VmSpace;
struct KernelThread;
struct FxState;
typedef void IrqHandler(void *context);
typedef struct IrqEntry {
    IrqHandler *handler;
    void *context;
} IrqEntry;

/* The integer registers followed by the IRETQ frame in entry.S. */
typedef struct SysFrame {
    u64 rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r15, r14, r13, r12, rbx, rbp;
    u64 ip, cs, flags, sp, ss;
} SysFrame;
_Static_assert(sizeof(SysFrame) == 160 && __builtin_offsetof(SysFrame, ip) == 120,
               "syscall frame layout");

/* The vector and error code followed by the hardware return frame in entry.S. */
typedef struct TrapFrame {
    u64 vector, error, ip, cs, flags;
} TrapFrame;
_Static_assert(__builtin_offsetof(TrapFrame, cs) == 24, "exception frame layout");

typedef struct __attribute__((packed)) Tss {
    u32 reserved0;
    u64 rsp[3], reserved1, ist[7], reserved2;
    u16 reserved3, iomap;
} Tss;

typedef struct Gate {
    u16 low, selector;
    u8 ist, attr;
    u16 mid;
    u32 high, reserved;
} Gate;

_Static_assert(sizeof(Tss) == 104 && sizeof(Gate) == 16, "x86-64 descriptor layout");

enum { DISPATCH_IDLE, DISPATCH_QUEUED, DISPATCH_RUNNING, DISPATCH_DONE };
typedef struct Dispatch {
    struct Space *space;
    u64 result, run_ticks;
    u32 state, status, result_size;
    u8 result_bytes[BOOT_QUERY_OUTPUT_MAX];
} Dispatch;

typedef struct Cpu {
    usize syscall_stack;
    struct Cpu *self;
    u32 work_ipis, id;
    bool smap, tsc_deadline;
    u32 timer_hz;
    u32 tlb_request, tlb_ack;
    struct Space *current;
    struct VmSpace *active_vm;
    struct KernelThread *thread;
#ifdef GREENFIELD_USER_SIMD
    struct FxState *fp;
#endif
    bool kernel_locked;
    struct BootChain *chain;
    usize trap_stack;
    u32 online, request, completed, apic_id;
    u64 input, result;
    u64 ap_run_started, ap_busy_ticks, ap_clock_errors;
    Dispatch dispatch;
    u64 gdt[7];
    Tss tss;
    Gate idt[256];
    IrqEntry *irqs;
    bool irq_lock;
    u8 irq_next;
    _Alignas(CACHE_LINE) u64 bkl_acquisitions, bkl_spins, futex_fast_waits, futex_fast_wakes;
    u64 futex_native_wakes, futex_ap_parks;
    u64 ap_local_renewals, ap_local_switches, ap_local_stops;
    u64 bkl_contended, bkl_wait_ticks;
    u64 rx_wake_samples, rx_wake_ticks, rx_wake_max, rx_wake_preferred;
    u64 block_sleeps, block_polls;
    u64 vm_local_changes;
} Cpu;
_Static_assert(__builtin_offsetof(Cpu, syscall_stack) == CPU_SYSCALL_STACK &&
               __builtin_offsetof(Cpu, self) == CPU_SELF &&
               __builtin_offsetof(Cpu, work_ipis) == CPU_WORK_IPIS &&
               __builtin_offsetof(Cpu, id) == CPU_ID &&
               __builtin_offsetof(Cpu, tlb_request) == CPU_TLB_REQUEST &&
               __builtin_offsetof(Cpu, tlb_ack) == CPU_TLB_ACK &&
               __builtin_offsetof(Cpu, smap) == CPU_SMAP, "CPU assembly offsets");

enum { WORK_VECTOR = 0xf0, DISPATCH_VECTOR = 0xf1, QUANTUM_VECTOR = 0xf2, LAPIC_SPURIOUS = 0xff };

typedef struct IrqRoute {
    Cpu *cpu;
    u32 apic_id;
    u8 vector;
} IrqRoute;
bool irq_allocate(u32 cpu_index, IrqHandler *handler, void *context, IrqRoute *route);
bool irq_allocate_msi(u32 preferred_cpu, IrqHandler *handler, void *context, IrqRoute *route);
void irq_release(IrqRoute *route);
u32 irq_cpu_count(void);
void irq_notify_boot_cpu(void);
Cpu *current_cpu(void);
void kernel_lock(Cpu *cpu);
void kernel_unlock(Cpu *cpu);
void kernel_relax(void);
void tlb_shootdown(u32 cpus);
void thread_kick(u32 cpu_index);
void lapic_eoi(void);
u32 lapic_id(void);
void lapic_timer(u64 ns);
bool console_irq_available(void);
bool net_irq_prepare(u32 irq);
bool net_irq_enable(u32 irq);
void net_irq_disable(void);

Cpu *idle_secondary(void);
void dispatch_to(Cpu *target, struct Space *child);
u32 join_secondary(Cpu *target);
_Noreturn void exit_secondary(Cpu *cpu, u32 status);

#endif
