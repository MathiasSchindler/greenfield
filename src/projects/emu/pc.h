#ifndef GREENFIELD_EMU_PC_H
#define GREENFIELD_EMU_PC_H
#include "x86.h"

enum { IRQ_PIT = 0, IRQ_KEYBOARD = 1, IRQ_SERIAL = 4, IRQ_DISK = 5, IRQ_NET = 11 };
enum { ACPI_PM_EVT = 0x600, ACPI_PM_CTL = 0x604, ACPI_S5 = 5 };
#define PC_DISK_BASE 0xd0000000ull
enum { SERIAL_MARK_MAX = 128, PIT_HZ = 1193182, LINUX_PIT_SCALE = 128 };
enum { IOAPIC_PINS = 24, PC_MAX_CPUS = 16, PC_CPU_SLICE = 256 };
typedef struct Uart {
    const u8 *input;
    usize left;
    u8 divisor[2], regs[8];
    bool irq_line, transmit_irq;
} Uart;
typedef struct Pic { u8 phase, vector, cascade, mask, pending, active; bool read_active, auto_eoi; } Pic;
typedef struct Pit { u32 period; u8 mode, phase, low; } Pit;
typedef struct Pit2 {
    u64 start, elapsed;
    u32 reload;
    u16 sample;
    u8 phase, low, port61;
    bool high, latched;
} Pit2;
typedef struct Rtc {
    u64 last_status, seed_seconds;
    u8 index, bytes[128];
} Rtc;
typedef struct Vga {
    u8 crtc_index, crtc[25], attr_index, attr[21];
    bool attr_data, dac_read;
    u16 read_index, write_index;
    u8 palette[256 * 3], palette_mask, misc;
} Vga;
typedef struct VirtioDisk {
    const u8 *image;
    usize size;
    u32 feature_sel, driver_sel, page_size, queue_sel, num, align, pfn, interrupt, status;
    u16 avail_idx, used_idx;
    bool driver_ro;
    u64 requests, bytes_read;
} VirtioDisk;
enum { PC_FRAME_MIN = 14, PC_FRAME_MAX = 1514, PC_NET_PORTS = 32 };
typedef bool PcNetSend(void *arg, const u8 *frame, u32 size);
typedef u32 PcNetReceive(void *arg, u8 *frame);
typedef struct NetQueue { u32 pfn; u16 available, used; } NetQueue;
typedef struct VirtioNet {
    PcNetSend *send;
    PcNetReceive *receive;
    void *arg;
    NetQueue queue[2];
    u16 command, port, selected;
    u8 status, isr, irq;
    bool sizing;
    u32 features;
    u64 sent, received;
} VirtioNet;
typedef struct Pc {
    X86 *cpu, *running, *last;
    u64 ticks;
    u8 cpu_count, next_cpu, threads_per_core;
#ifdef __APPLE__
    Ctx *worker_context;
    u64 worker_rounds, worker_steps, worker_retry_at;
#endif
    Uart uart;
    Pic pic[2];
    Pit pit;
    Pit2 pit2;
    Rtc rtc;
    Vga vga;
    VirtioDisk disk;
    VirtioNet net;
    u64 redirection[IOAPIC_PINS];
    u32 io_lines, io_remote, io_index, io_id;
    u8 io_vector[IOAPIC_PINS], io_target[IOAPIC_PINS], elcr[2];
    const char *serial_mark;
    usize mark_size, output_size;
    char output_tail[SERIAL_MARK_MAX];
    u16 fw_select, acpi_control, acpi_enable;
    u8 scan_code, pci_mode;
    bool scan_ready, keyboard_present, acpi_power, acpi_s5, reset_requested;
    u32 fw_offset, exit_code, pci_address, pit_scale;
    u64 delivered[16], serial_apic_irqs;
} Pc;

void pc_init(Pc *pc, X86 *cpu);
void pc_init_cpus(Pc *pc, X86 *cpu, u8 count, u8 threads_per_core);
X86Stop pc_run_cpus(Pc *pc, u64 budget, const u64 *until);
u64 pc_now(const Pc *pc);
void pc_advance(Pc *pc, u64 ticks);
u64 pc_apic_wake(const Pc *pc);
bool pc_cpu_wake_pending(const Pc *pc);
#ifdef __APPLE__
void pc_start_workers(Pc *pc, Ctx *ctx);
#endif
bool pc_irq_unmasked(const Pc *pc, u32 irq);
void pc_raise(Pc *pc, u32 irq);
void pc_irq_line(Pc *pc, u32 irq, bool asserted);
void pc_tick(Pc *pc);
bool pc_deliver(Pc *pc);
bool pc_attach_disk(Pc *pc, const u8 *image, usize size);
void pc_attach_net(Pc *pc, PcNetSend *send, PcNetReceive *receive, void *arg);
void pc_attach_udp(Pc *pc, u16 local, u16 peer, i64 *socket);
bool pc_net_service(Pc *pc);
bool pc_net_register(Pc *pc, u32 offset, u32 width, bool write, u32 *value);
bool pc_pci_config(Pc *pc, u32 byte, u32 width, bool write, u32 *value);
void pc_serial_input(Pc *pc, const u8 *data, usize size);
#endif
