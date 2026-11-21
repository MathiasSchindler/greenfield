#ifndef GREENFIELD_EMU_PC_H
#define GREENFIELD_EMU_PC_H
#include "x86.h"

enum { IRQ_PIT = 0, IRQ_KEYBOARD = 1, IRQ_SERIAL = 4 };
typedef struct Uart { const u8 *input; usize left; u8 divisor[2], regs[8]; } Uart;
typedef struct Pic { u8 phase, vector, cascade, mask, pending, active; } Pic;
typedef struct Pit { u32 period; u8 mode, phase, low; } Pit;
typedef struct Pc {
    X86 *cpu;
    Uart uart;
    Pic pic[2];
    Pit pit;
    u16 fw_select, text_cursor;
    u8 crtc_index, scan_code;
    bool scan_ready;
    u32 fw_offset, exit_code;
    u64 delivered[8];
} Pc;

void pc_init(Pc *pc, X86 *cpu);
bool pc_irq_unmasked(const Pc *pc, u32 irq);
void pc_raise(Pc *pc, u32 irq);
void pc_tick(Pc *pc);
bool pc_deliver(Pc *pc);
#endif
