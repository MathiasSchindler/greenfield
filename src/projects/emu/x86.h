#ifndef GREENFIELD_EMU_X86_H
#define GREENFIELD_EMU_X86_H
#include "base.h"

enum { X86_AX, X86_CX, X86_DX, X86_BX, X86_SP, X86_BP, X86_SI, X86_DI };
enum { X86_ES, X86_CS, X86_SS, X86_DS, X86_FS, X86_GS };
typedef enum X86Stop {
    X86_RUNNING, X86_REACHED, X86_HALTED, X86_EXITED, X86_EVENT, X86_LIMIT, X86_UNSUPPORTED, X86_FAULT
} X86Stop;

typedef enum X86Io { X86_IO_MISSING, X86_IO_OK, X86_IO_EXIT } X86Io;
typedef bool X86In(void *bus, u16 port, u32 width, u32 *value);
typedef X86Io X86Out(void *bus, u16 port, u32 width, u32 value);

typedef struct X86Apic {
    u64 base_msr;
    u32 priority, spurious, timer_lvt, timer_divide;
} X86Apic;

typedef struct X86PageMemo {
    u64 linear, physical, watch_start, watch_end;
    bool writable;
} X86PageMemo;

typedef struct X86 {
    u8 *ram;
    usize ram_size;
    u64 gpr[16], rip, flags, cr0, cr3, cr4, efer, gdt;
    u16 gdt_limit, seg[6];
    bool mode64;
    u8 cpl, irq_shadow;
    bool irq_pending;
    u64 idt, tss, gs_base, kernel_gs_base, star, lstar, fmask;
    u32 tr_limit;
    u16 idt_limit, tr;
    X86Apic apic;
    X86In *in;
    X86Out *out;
    void *bus;
    u64 retired, ticks, event_at, fault_address;
    X86PageMemo code_page, data_page;
    u16 opcode;
    X86Stop stop;
    const char *why;
#ifdef RT_DIAGNOSTICS
    u64 fetch_walks, read_walks, write_walks, fetch_hits, data_hits;
#endif
} X86;

void x86_init(X86 *x, u8 *ram, usize size, u32 entry);
X86Stop x86_run(X86 *x, u64 budget, const u64 *until);
bool x86_irq_ready(const X86 *x);
bool x86_deliver_irq(X86 *x, u8 vector);
const char *multiboot_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize image_size);
const char *multiboot2_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize image_size);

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
