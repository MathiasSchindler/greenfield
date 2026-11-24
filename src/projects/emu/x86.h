#ifndef GREENFIELD_EMU_X86_H
#define GREENFIELD_EMU_X86_H
#include "base.h"

enum { X86_AX, X86_CX, X86_DX, X86_BX, X86_SP, X86_BP, X86_SI, X86_DI };
enum { X86_ES, X86_CS, X86_SS, X86_DS, X86_FS, X86_GS };
typedef enum X86Stop {
    X86_RUNNING, X86_REACHED, X86_HALTED, X86_EXITED, X86_EVENT, X86_LIMIT, X86_UNSUPPORTED, X86_FAULT
} X86Stop;

typedef enum X86Io { X86_IO_MISSING, X86_IO_OK, X86_IO_EXIT, X86_IO_REACHED } X86Io;
typedef bool X86In(void *bus, u16 port, u32 width, u32 *value);
typedef X86Io X86Out(void *bus, u16 port, u32 width, u32 value);
typedef bool X86Mmio(void *bus, u32 offset, u32 width, bool write, u64 *value);
typedef void X86Eoi(void *bus, u8 id, u8 vector);
typedef bool X86Ipi(void *bus, u8 id, u32 destination, u32 command);
typedef int X86Random(u8 *out, usize size);
#define X86_IOAPIC_BASE 0xfec00000ull

typedef struct X86Apic {
    u64 base_msr;
    u64 timer_at, tsc_deadline, delivered, deadline_raised;
    u32 priority, spurious, timer_lvt, timer_divide, timer_initial;
    u32 irr[8], isr[8], tmr[8], icr_high, lvt[5], logical, destination;
    bool ready, advertised;
} X86Apic;

typedef struct X86PageMemo {
    u64 linear, physical, watch_start, watch_end;
    bool writable;
} X86PageMemo;
enum { X86_DATA_PAGES = 4 };

typedef struct X86AddressForm {
    i32 displacement;
    u8 base, index, shift, reg, group, flags;
    u8 at, length;
} X86AddressForm;

typedef struct X86Decoded {
    u64 bytes;
    X86AddressForm form;
    u8 head, opcode, rex, segment, rep, flags;
} X86Decoded;
enum { X86_DECODED_ENTRIES = 256 };

typedef struct X86Fpu {
    u64 st[8][2], xmm[16][2];
    u32 mxcsr;
    u16 control, status;
    u8 tags;
} X86Fpu;

typedef struct X86 {
    u8 *ram;
    usize ram_size;
    u64 gpr[16], rip, flags, cr0, cr3, cr4, efer, gdt;
    u16 gdt_limit, seg[6];
    bool mode64, bootstrap16, wait_sipi;
    u8 cpl, apic_id, cpu_count, threads_per_core;
    signed char irq_shadow; // Negative for MOV SS, which also inhibits debug traps.
    bool irq_pending, in_repeat;
    u64 repeat_flags;
    u64 idt, tss, fs_base, gs_base, kernel_gs_base, star, lstar, cstar, fmask;
    u64 sysenter_cs, sysenter_sp, sysenter_ip;
    u64 cr2, tsc_aux;
    u64 dr[8];
    u8 debug_hits;
    bool debug_data;
    u32 fault_error;
    u8 fault_vector;
    bool fault_pending;
    u32 tr_limit;
    u16 idt_limit, tr;
    X86Apic apic;
    X86Fpu fpu;
    X86In *in;
    X86Out *out;
    void *bus;
    X86Mmio *mmio, *ioapic_mmio;
    X86Eoi *apic_eoi;
    X86Ipi *ipi;
    X86Random *random;
    struct X86 *peers;
    u64 mmio_base;
    u32 mmio_size;
    u64 retired, ticks;
    u64 event_at, bus_deadline, fault_address; // event_at is the earlier of the bus and local APIC deadlines.
    u64 watch_low, watch_high;
    X86PageMemo code_page, data_pages[X86_DATA_PAGES];
    X86Decoded decoded[X86_DECODED_ENTRIES];
    u16 opcode;
    X86Stop stop;
    const char *why;
#ifdef RT_DIAGNOSTICS
    u64 fetch_walks, read_walks, write_walks, fetch_hits, data_hits;
    u64 warm_slices, warm_ring0_events, string_steps, bulk_steps;
    u64 decode_lookups, decode_hits, address_hits;
#endif
} X86;

void x86_init(X86 *x, u8 *ram, usize size, u32 entry);
// Once execution starts, use x86_dma_write for host-side guest RAM updates.
X86Stop x86_run(X86 *x, u64 budget, const u64 *until);
#ifdef __APPLE__
// Only the owning worker may touch x, and no guest RAM may be written during the epoch.
bool x86_register_candidate(const X86 *x);
u32 x86_run_registers(X86 *x, u32 quota);
#endif
bool x86_irq_ready(const X86 *x);
bool x86_deliver_irq(X86 *x, u8 vector);
void x86_set_bus_deadline(X86 *x, u64 when);
void x86_apic_raise(X86 *x, u8 vector, bool level);
void x86_apic_tick(X86 *x);
bool x86_apic_deliver(X86 *x);
bool x86_apic_timer_unmasked(const X86 *x);
bool x86_dma_write(X86 *x, u64 address, const void *source, usize size);
const char *multiboot_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize image_size);
const char *multiboot2_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize image_size);
bool linux_bzimage(const u8 *image, usize bytes);
const char *linux_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize bytes,
                      const u8 *initrd, usize initrd_bytes, const char *command);
void linux_apic_tables(X86 *x, u8 cpus);

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "emulator hosts are little endian");

static inline u64 little_get(const u8 *p, u32 n) {
    switch (n) {
    case 1: return *p;
    case 2: { u16 v; __builtin_memcpy_inline(&v, p, 2); return v; }
    case 4: { u32 v; __builtin_memcpy_inline(&v, p, 4); return v; }
    case 8: { u64 v; __builtin_memcpy_inline(&v, p, 8); return v; }
    default: break;
    }
    u64 value = 0;
    for (u32 i = 0; i < n; i++) value |= (u64)p[i] << (8 * i);
    return value;
}

static inline void little_put(u8 *p, u32 n, u64 value) {
    switch (n) {
    case 1: *p = (u8)value; return;
    case 2: { u16 v = (u16)value; __builtin_memcpy_inline(p, &v, 2); return; }
    case 4: { u32 v = (u32)value; __builtin_memcpy_inline(p, &v, 4); return; }
    case 8: __builtin_memcpy_inline(p, &value, 8); return;
    default: break;
    }
    for (u32 i = 0; i < n; i++) p[i] = (u8)(value >> (8 * i));
}
#endif
