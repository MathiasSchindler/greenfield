#include "pc.h"

enum { COM1 = 0x3f8, FW_SELECT = 0x510, FW_DATA = 0x511, DEBUG_EXIT = 0xf4 };

static bool uart_write(Uart *u, u32 i, u8 value) {
    if (i < 2 && (u->regs[3] & 0x80)) u->divisor[i] = value;
    else if (i == 0) write_all(1, &value, 1);
    else if (i <= 4 || i == 7) u->regs[i] = value;
    else return false;
    return true;
}

static u8 uart_read(Uart *u, u32 i) {
    if (i < 2 && (u->regs[3] & 0x80)) return u->divisor[i];
    if (i == 0) {
        if (!u->left) return 0;
        u->left--;
        return *u->input++;
    }
    if (i == 2) return (u->left && (u->regs[1] & 1)) ? 4 : 1;
    if (i == 5) return (u8)(0x60 | (u->left != 0));
    return u->regs[i];
}

bool pc_irq_unmasked(const Pc *pc, u32 irq) {
    const Pic *master = &pc->pic[0];
    return irq < 8 && !master->phase && !(master->mask & (1u << irq)) &&
        !(master->active & ((2u << irq) - 1));
}

static u8 pic_ready(const Pic *pic) {
    if (pic->phase) return 0;
    u32 limit = pic->active ? (1u << __builtin_ctz((u32)pic->active)) - 1 : 0xff;
    return pic->pending & (u8)~pic->mask & (u8)limit;
}

static void refresh_irq(Pc *pc) { pc->cpu->irq_pending = pic_ready(&pc->pic[0]) != 0; }

void pc_raise(Pc *pc, u32 irq) {
    if (irq >= 8) die("emu: invalid master PIC IRQ line");
    pc->pic[0].pending |= (u8)(1u << irq);
    refresh_irq(pc);
}

bool pc_deliver(Pc *pc) {
    Pic *pic = &pc->pic[0];
    u8 ready = pic_ready(pic);
    if (!ready || !x86_irq_ready(pc->cpu)) return false;
    u32 irq = (u32)__builtin_ctz((u32)ready);
    if (!x86_deliver_irq(pc->cpu, (u8)(pic->vector + irq))) return false;
    pic->pending &= (u8)~(1u << irq);
    pic->active |= (u8)(1u << irq);
    pc->delivered[irq]++;
    refresh_irq(pc);
    return true;
}

static bool pic_write(Pic *p, bool data, u8 value) {
    if (!data) {
        if (value == 0x20) { p->active &= (u8)(p->active - 1u); return true; }
        if (value != 0x11) return false;
        p->phase = 1;
        p->active = p->pending = 0;
        return true;
    }
    switch (p->phase) {
    case 1: p->vector = value & 0xf8; p->phase = 2; break;
    case 2: p->cascade = value; p->phase = 3; break;
    case 3:
        if (value != 1) return false;
        p->phase = 0;
        break;
    default: p->mask = value; break;
    }
    return true;
}

static u64 deadline(u64 now, u32 remaining) { return now < USIZE_MAX - remaining ? now + remaining : USIZE_MAX; }

static bool pit_write(Pc *pc, u16 port, u8 value) {
    Pit *pit = &pc->pit;
    if (port == 0x43) {
        if (value != 0x30 && value != 0x34 && value != 0x36) return false;
        pit->phase = 1;
        pit->mode = (value >> 1) & 7;
        pc->cpu->event_at = USIZE_MAX;
        return true;
    }
    if (pit->phase == 1) {
        pit->low = value;
        pit->phase = 2;
        return true;
    }
    if (pit->phase != 2) return false;
    u32 divisor = (u32)value << 8 | pit->low;
    pit->period = divisor ? divisor : 65536;
    pit->phase = 1;
    pc->cpu->event_at = deadline(pc->cpu->ticks, pit->period);
    return true;
}

void pc_tick(Pc *pc) {
    X86 *x = pc->cpu;
    if (x->event_at == USIZE_MAX || x->ticks < x->event_at) return;
    u64 elapsed = x->ticks - x->event_at;
    x->event_at = pc->pit.mode ?
        deadline(x->ticks, pc->pit.period - (u32)(elapsed % pc->pit.period)) : USIZE_MAX;
    pc_raise(pc, IRQ_PIT);
}

static X86Io pc_write(void *bus, u16 port, u32 width, u32 value) {
    Pc *pc = bus;
    if (port == DEBUG_EXIT && width == 4) {
        pc->exit_code = value;
        return X86_IO_EXIT;
    }
    if (port == FW_SELECT && width == 2 && (value == 0 || value == 5)) {
        pc->fw_select = (u16)value;
        pc->fw_offset = 0;
        return X86_IO_OK;
    }
    if (width != 1) return X86_IO_MISSING;
    if (port >= COM1 && port < COM1 + 8 && uart_write(&pc->uart, port - COM1, (u8)value)) return X86_IO_OK;
    if (port == 0x20 || port == 0x21 || port == 0xa0 || port == 0xa1) {
        if (!pic_write(&pc->pic[port >> 7], (port & 1) != 0, (u8)value)) return X86_IO_MISSING;
        refresh_irq(pc);
        return X86_IO_OK;
    }
    if (port == 0x40 || port == 0x43) return pit_write(pc, port, (u8)value) ? X86_IO_OK : X86_IO_MISSING;
    if (port == 0x80) return X86_IO_OK; // Legacy port I/O delay.
    if (port == 0x3d4) {
        pc->crtc_index = (u8)value;
        return X86_IO_OK;
    }
    if (port == 0x3d5 && (pc->crtc_index == 14 || pc->crtc_index == 15)) {
        pc->text_cursor = pc->crtc_index == 14 ? (u16)((pc->text_cursor & 255) | value << 8) :
            (u16)((pc->text_cursor & 0xff00) | value);
        return X86_IO_OK;
    }
    return X86_IO_MISSING;
}

static bool pc_read(void *bus, u16 port, u32 width, u32 *value) {
    Pc *pc = bus;
    if (width != 1) return false;
    if (port >= COM1 && port < COM1 + 8) *value = uart_read(&pc->uart, port - COM1);
    else if (port == 0x21) *value = pc->pic[0].mask;
    else if (port == 0xa1) *value = pc->pic[1].mask;
    else if (port == 0x64) *value = pc->scan_ready;
    else if (port == 0x60) {
        *value = pc->scan_ready ? pc->scan_code : 0;
        pc->scan_ready = false;
    } else if (port == 0x3d4) *value = pc->crtc_index;
    else if (port == 0x3d5 && (pc->crtc_index == 14 || pc->crtc_index == 15))
        *value = pc->crtc_index == 14 ? pc->text_cursor >> 8 : (u8)pc->text_cursor;
    else if (port == FW_DATA) {
        static const u8 signature[] = {'Q', 'E', 'M', 'U'};
        static const u8 cpus[] = {1, 0};
        u32 size = pc->fw_select == 0 ? sizeof signature : sizeof cpus;
        const u8 *bytes = pc->fw_select == 0 ? signature : cpus;
        *value = pc->fw_offset < size ? bytes[pc->fw_offset++] : 0;
    } else return false;
    return true;
}

void pc_init(Pc *pc, X86 *cpu) {
    *pc = (Pc){.cpu = cpu};
    cpu->in = pc_read;
    cpu->out = pc_write;
    cpu->bus = pc;
}
