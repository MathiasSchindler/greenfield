#include "pc.h"
#ifdef __APPLE__
#include "threading.h"
#endif

enum { COM1 = 0x3f8, FW_SELECT = 0x510, FW_DATA = 0x511, DEBUG_EXIT = 0xf4 };
enum { PCI_ADDRESS = 0xcf8, PCI_DATA = 0xcfc };
enum {
    RTC_INDEX = 0x70, RTC_DATA = 0x71, RTC_SECONDS = 0, RTC_MINUTES = 2, RTC_HOURS = 4,
    RTC_WEEKDAY = 6, RTC_DAY = 7, RTC_MONTH = 8, RTC_YEAR = 9,
    RTC_A = 0x0a, RTC_B = 0x0b, RTC_C = 0x0c, RTC_D = 0x0d, RTC_CENTURY = 0x32,
};

static bool leap_year(u32 year) { return !(year % 4) && (year % 100 || !(year % 400)); }

static u8 rtc_calendar(const Pc *pc, u8 reg, u64 seconds) {
    u32 day = (u32)((seconds / 86400) % 146097); // Gregorian cycle starting at 2000-01-01.
    u32 value;
    bool pm = false;
    switch (reg) {
    case RTC_SECONDS: value = (u32)(seconds % 60); break;
    case RTC_MINUTES: value = (u32)(seconds / 60 % 60); break;
    case RTC_HOURS:
        value = (u32)(seconds / 3600 % 24);
        if (!(pc->rtc.bytes[RTC_B] & 2)) {
            pm = value >= 12;
            value = (value + 11) % 12 + 1;
        }
        break;
    case RTC_WEEKDAY: value = (day + 6) % 7 + 1; break;
    default: {
        u32 year = 2000, month = 0;
        while (day >= 365u + leap_year(year)) day -= 365u + leap_year(year++);
        static const u8 days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        while (month < 11) {
            u32 n = days[month] + (month == 1 && leap_year(year));
            if (day < n) break;
            day -= n;
            month++;
        }
        value = reg == RTC_DAY ? day + 1 : reg == RTC_MONTH ? month + 1 :
            reg == RTC_YEAR ? year % 100 : year / 100;
        break;
    }
    }
    if (!(pc->rtc.bytes[RTC_B] & 4)) value = (value / 10 << 4) | (value % 10);
    return (u8)(value | (pm ? 0x80u : 0));
}

static u8 rtc_read(Pc *pc) {
    Rtc *rtc = &pc->rtc;
    u8 reg = rtc->index & 0x7f;
    u64 ticks = pc_now(pc) / pc->pit_scale, seconds = pc->rtc.seed_seconds + ticks / PIT_HZ;
    switch (reg) {
    case RTC_SECONDS: case RTC_MINUTES: case RTC_HOURS: case RTC_WEEKDAY:
    case RTC_DAY: case RTC_MONTH: case RTC_YEAR: case RTC_CENTURY:
        return rtc_calendar(pc, reg, seconds);
    case RTC_A: return rtc->bytes[reg] | (ticks % PIT_HZ >= PIT_HZ - 291 ? 0x80 : 0);
    case RTC_C: {
        bool updated = rtc->last_status != seconds;
        rtc->last_status = seconds;
        return updated ? 0x10 : 0;
    }
    case RTC_D: return 0x80;
    default: return rtc->bytes[reg];
    }
}

static bool rtc_write(Rtc *rtc, u8 value) {
    u8 reg = rtc->index & 0x7f;
    if (reg == RTC_A) {
        if ((value & 0x70) != 0x20) return false;
        value &= 0x7f;
    } else if (reg == RTC_B) {
        if (value & 0xf1) return false; // No clock adjustment, RTC IRQs or daylight-saving rules.
    } else if (reg == RTC_C || reg == RTC_D) return true; // Read-only.
    else if (!(reg == 1 || reg == 3 || reg == 5 || (reg > RTC_D && reg != RTC_CENTURY))) return false;
    rtc->bytes[reg] = value;
    return true;
}

static bool vga_write(Vga *vga, u16 port, u8 value) {
    switch (port) {
    case 0x3c0: {
        u8 index = (vga->attr_data ? vga->attr_index : value) & 31;
        if (index >= sizeof vga->attr) return false;
        if (vga->attr_data) vga->attr[index] = value;
        else vga->attr_index = value & 63;
        vga->attr_data = !vga->attr_data;
        return true;
    }
    case 0x3c2: vga->misc = value; return true;
    case 0x3c6: vga->palette_mask = value; return true;
    case 0x3c7: vga->read_index = (u16)((u32)value * 3); vga->dac_read = true; return true;
    case 0x3c8: vga->write_index = (u16)((u32)value * 3); vga->dac_read = false; return true;
    case 0x3c9:
        vga->palette[vga->write_index++] = value & 63;
        if (vga->write_index == sizeof vga->palette) vga->write_index = 0;
        return true;
    case 0x3d4: vga->crtc_index = value & 31; return true;
    case 0x3d5:
        if (vga->crtc_index >= sizeof vga->crtc) return false;
        if (vga->crtc_index <= 7 && (vga->crtc[17] & 0x80)) {
            if (vga->crtc_index == 7) vga->crtc[7] = (vga->crtc[7] & 0xef) | (value & 0x10);
        } else vga->crtc[vga->crtc_index] = value;
        return true;
    default: return false;
    }
}

static bool vga_read(Pc *pc, u16 port, u32 *value) {
    Vga *vga = &pc->vga;
    switch (port) {
    case 0x3c0: *value = vga->attr_index; return true;
    case 0x3c1:
        if ((vga->attr_index & 31) >= sizeof vga->attr) return false;
        *value = vga->attr[vga->attr_index & 31]; return true;
    case 0x3c6: *value = vga->palette_mask; return true;
    case 0x3c7: *value = vga->dac_read ? 3u : 0u; return true;
    case 0x3c8: *value = vga->write_index / 3u; return true;
    case 0x3c9:
        *value = vga->palette[vga->read_index++];
        if (vga->read_index == sizeof vga->palette) vga->read_index = 0;
        return true;
    case 0x3cc: *value = vga->misc; return true;
    case 0x3d4: *value = vga->crtc_index; return true;
    case 0x3d5:
        if (vga->crtc_index >= sizeof vga->crtc) return false;
        *value = vga->crtc[vga->crtc_index]; return true;
    case 0x3da: {
        enum { PERIOD = PIT_HZ / 60, RETRACE = PIT_HZ / 1000 };
        vga->attr_data = false;
        *value = (pc_now(pc) / pc->pit_scale) % PERIOD >= PERIOD - RETRACE ? 9u : 0u;
        return true;
    }
    default: return false;
    }
}

static bool pci_data_port(u16 port, u32 width) {
    return port >= PCI_DATA && port < PCI_DATA + 4 &&
        (width == 1 || width == 2 || width == 4) && !(port & (width - 1));
}

static bool absent_uart(u16 port) {
    return (port >= 0x2f8 && port < 0x300) || (port >= 0x3e8 && port < 0x3f0) ||
        (port >= 0x2e8 && port < 0x2f0);
}

static X86Io serial_byte(Pc *pc, u8 value) {
    write_all(1, &value, 1);
    if (!pc->mark_size) return X86_IO_OK;
    if (pc->output_size == pc->mark_size) {
        memmove(pc->output_tail, pc->output_tail + 1, --pc->output_size);
    }
    pc->output_tail[pc->output_size++] = (char)value;
    return pc->output_size == pc->mark_size &&
        !memcmp(pc->output_tail, pc->serial_mark, pc->mark_size) ? X86_IO_REACHED : X86_IO_OK;
}

static u8 uart_iir(const Uart *u) {
    if (u->left && (u->regs[1] & 1)) return 4;
    if (u->transmit_irq && (u->regs[1] & 2)) return 2;
    return 1;
}

static void uart_irq(Pc *pc) {
    bool line = (pc->uart.regs[4] & 8) && uart_iir(&pc->uart) != 1;
    if (line != pc->uart.irq_line) pc_irq_line(pc, IRQ_SERIAL, line);
    pc->uart.irq_line = line;
}

void pc_serial_input(Pc *pc, const u8 *data, usize size) {
    if (pc->uart.left) die("emu: replacing unread serial input");
    pc->uart.input = data;
    pc->uart.left = size;
    uart_irq(pc);
}

static X86Io uart_write(Pc *pc, u32 i, u8 value) {
    Uart *u = &pc->uart;
    X86Io result = X86_IO_OK;
    if (i < 2 && (u->regs[3] & 0x80)) u->divisor[i] = value;
    else if (i == 0) {
        u->transmit_irq = true;
        result = serial_byte(pc, value);
    } else if (i <= 4 || i == 7) {
        if (i == 1 && !(u->regs[1] & 2) && (value & 2)) u->transmit_irq = true;
        u->regs[i] = value;
    }
    else return X86_IO_MISSING;
    if ((u->regs[1] & 3) || u->irq_line) uart_irq(pc);
    return result;
}

static u8 uart_read(Pc *pc, u32 i) {
    Uart *u = &pc->uart;
    if (i < 2 && (u->regs[3] & 0x80)) return u->divisor[i];
    if (i == 0) {
        if (!u->left) return 0;
        u->left--;
        u8 byte = *u->input++;
        uart_irq(pc);
        return byte;
    }
    if (i == 2) {
        u8 interrupt = uart_iir(u);
        if (interrupt == 2) { u->transmit_irq = false; uart_irq(pc); }
        return interrupt;
    }
    if (i == 5) return (u8)(0x60 | (u->left != 0));
    return u->regs[i];
}

static X86 *ioapic_target(const Pc *pc, u64 entry) {
    u32 id = (u32)(entry >> 56);
    if ((entry & 0x10f00) || id >= pc->cpu_count || (u8)entry < 16) return 0;
    X86 *target = &pc->cpu[id];
    return !target->wait_sipi && (target->apic.base_msr & 0x800) && (target->apic.spurious & 0x100) ? target : 0;
}

bool pc_irq_unmasked(const Pc *pc, u32 irq) {
    if (irq < IOAPIC_PINS && ioapic_target(pc, pc->redirection[irq])) return true;
    if (irq >= 16) return false;
    const Pic *master = &pc->pic[0];
    u32 line = irq < 8 ? irq : 2;
    if (master->phase || (master->mask & (1u << line)) || (master->active & ((2u << line) - 1))) return false;
    if (irq < 8) return true;
    const Pic *slave = &pc->pic[1];
    line = irq - 8;
    return !slave->phase && !(slave->mask & (1u << line)) && !(slave->active & ((2u << line) - 1));
}

static u8 pic_ready(const Pic *pic) {
    if (pic->phase) return 0;
    u32 limit = pic->active ? (1u << __builtin_ctz((u32)pic->active)) - 1 : 0xff;
    return pic->pending & (u8)~pic->mask & (u8)limit;
}

static void refresh_irq(Pc *pc) {
    Pic *master = &pc->pic[0], *slave = &pc->pic[1];
    for (u32 i = 0; i < 2; i++) {
        u8 level = pc->elcr[i], lines = (u8)(pc->io_lines >> (8 * i));
        pc->pic[i].pending = (pc->pic[i].pending & (u8)~level) | (lines & level);
    }
    if (pic_ready(slave)) master->pending |= 1u << 2;
    else master->pending &= (u8)~(1u << 2);
    pc->cpu->irq_pending = pic_ready(master) != 0;
}

static void ioapic_raise(Pc *pc, u32 irq, bool edge) {
    u64 entry = pc->redirection[irq];
    u32 pin = 1u << irq;
    bool level = (entry & 0x8000) != 0;
    X86 *target = ioapic_target(pc, entry);
    if (!target) return;
    if (level ? !(pc->io_lines & pin) || (pc->io_remote & pin) : !edge) return;
    if (level) { pc->io_remote |= pin; pc->io_vector[irq] = (u8)entry; pc->io_target[irq] = target->apic_id; }
    u8 vector = (u8)entry;
    if (irq == IRQ_SERIAL && !(target->apic.irr[vector >> 5] & (1u << (vector & 31))))
        pc->serial_apic_irqs++;
    x86_apic_raise(target, vector, level);
}

static void ioapic_eoi(void *bus, u8 id, u8 vector) {
    Pc *pc = bus;
    for (u32 irq = 0; irq < IOAPIC_PINS; irq++)
        if ((pc->io_remote & (1u << irq)) && pc->io_vector[irq] == vector && pc->io_target[irq] == id) {
            pc->io_remote &= ~(1u << irq);
            ioapic_raise(pc, irq, false);
        }
}

static bool ioapic_access(void *bus, u32 offset, u32 width, bool write, u64 *value) {
    Pc *pc = bus;
    if (width != 4) return false;
    if (!offset) {
        if (write) pc->io_index = (u8)*value;
        else *value = pc->io_index;
        return true;
    }
    if (offset != 0x10) return false;
    u32 index = pc->io_index;
    if (index == 0 || index == 2) {
        if (write && index == 0) pc->io_id = (u32)*value & 0xff000000u;
        else if (!write) *value = pc->io_id;
        return true;
    }
    if (index == 1) {
        if (!write) *value = 0x11 | ((IOAPIC_PINS - 1) << 16);
        return true;
    }
    if (index < 0x10 || index >= 0x10 + 2 * IOAPIC_PINS) return false;
    u32 irq = (index - 0x10) >> 1;
    u64 *entry = &pc->redirection[irq];
    if (index & 1) {
        if (write) *entry = (u32)*entry | ((*value & 0xff000000u) << 32);
        else *value = *entry >> 32;
    } else if (write) {
        *entry = (*entry & 0xffffffff00000000ull) | (*value & 0x1afffu);
        ioapic_raise(pc, irq, false);
    } else *value = (u32)*entry | ((pc->io_remote & (1u << irq)) ? 0x4000u : 0);
    return true;
}

void pc_irq_line(Pc *pc, u32 irq, bool asserted) {
    if (irq >= IOAPIC_PINS) die("emu: invalid IRQ line");
    u32 pin = 1u << irq;
    bool rising = asserted && !(pc->io_lines & pin);
    if (asserted) pc->io_lines |= pin;
    else pc->io_lines &= ~pin;
    if (asserted) ioapic_raise(pc, irq, rising);
    if (irq < 16 && irq != 2) {
        u8 line = (u8)(1u << (irq & 7));
        if (rising && !(pc->elcr[irq >> 3] & line)) pc->pic[irq >> 3].pending |= line;
        refresh_irq(pc);
    }
}

void pc_raise(Pc *pc, u32 irq) {
    pc_irq_line(pc, irq, true);
    pc_irq_line(pc, irq, false);
}

bool pc_deliver(Pc *pc) {
    if (pc->cpu->apic.ready) return x86_apic_deliver(pc->cpu);
    Pic *pic = &pc->pic[0];
    u8 ready = pic_ready(pic);
    if (!ready || !x86_irq_ready(pc->cpu)) return false;
    u32 irq = (u32)__builtin_ctz((u32)ready);
    u32 line = irq;
    Pic *slave = &pc->pic[1];
    u8 low = pic_ready(slave);
    if (irq == 2 && low) line = 8u + (u32)__builtin_ctz((u32)low);
    u8 vector = line < 8 ? (u8)(pic->vector + irq) : (u8)(slave->vector + line - 8);
    if (!x86_deliver_irq(pc->cpu, vector)) return false;
    pic->pending &= (u8)~(1u << irq);
    if (!pic->auto_eoi) pic->active |= (u8)(1u << irq);
    if (line >= 8) {
        slave->pending &= (u8)~(1u << (line - 8));
        if (!slave->auto_eoi) slave->active |= (u8)(1u << (line - 8));
    }
    pc->delivered[line]++;
    refresh_irq(pc);
    return true;
}

static bool pic_write(Pic *p, bool data, u8 value) {
    if (!data) {
        if (value == 0x20) { p->active &= (u8)(p->active - 1u); return true; }
        if ((value & 0xf8) == 0x60) { p->active &= (u8)~(1u << (value & 7)); return true; }
        if (value == 0x0a || value == 0x0b) { p->read_active = (value & 1) != 0; return true; }
        if (value != 0x11) return false;
        p->phase = 1;
        p->active = p->pending = 0;
        p->read_active = p->auto_eoi = false;
        return true;
    }
    switch (p->phase) {
    case 1: p->vector = value & 0xf8; p->phase = 2; break;
    case 2: p->cascade = value; p->phase = 3; break;
    case 3:
        if (value != 1 && value != 3) return false;
        p->auto_eoi = (value & 2) != 0;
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
        if (value != 0x30 && value != 0x34 && value != 0x36 && value != 0x38) return false;
        pit->phase = 1;
        pit->mode = (value >> 1) & 7;
        x86_set_bus_deadline(pc->cpu, USIZE_MAX);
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
    // Mode 4 raises OUT again one cycle after the terminal-count strobe.
    x86_set_bus_deadline(pc->cpu, deadline(pc_now(pc), (pit->period + (pit->mode == 4)) * pc->pit_scale));
    return true;
}

static u64 pit2_elapsed(const Pc *pc) {
    return pc->pit2.elapsed + ((pc->pit2.port61 & 1) ? pc_now(pc) - pc->pit2.start : 0);
}

static u16 pit2_count(const Pc *pc) {
    return pc->pit2.reload ? (u16)(pc->pit2.reload - pit2_elapsed(pc) / pc->pit_scale) : 0;
}

static bool pit2_control(Pc *pc, u8 value) {
    Pit2 *pit = &pc->pit2;
    if (value == 0x80) {
        if (!pit->latched) { pit->sample = pit2_count(pc); pit->latched = true; pit->high = false; }
        return true;
    }
    if (value != 0xb0) return false;
    pit->phase = 1;
    pit->reload = 0;
    pit->latched = pit->high = false;
    return true;
}

static bool pit2_write(Pc *pc, u8 value) {
    Pit2 *pit = &pc->pit2;
    if (pit->phase == 1) {
        pit->low = value;
        pit->phase = 2;
        return true;
    }
    if (pit->phase != 2) return false;
    u32 count = (u32)value << 8 | pit->low;
    pit->phase = 1;
    pit->reload = count ? count : 65536;
    pit->elapsed = 0;
    pit->start = pc_now(pc);
    pit->latched = pit->high = false;
    return true;
}

static u8 pit2_read(Pc *pc) {
    Pit2 *pit = &pc->pit2;
    if (pit->high) {
        pit->high = false;
        pit->latched = false;
        return (u8)(pit->sample >> 8);
    }
    if (!pit->latched) pit->sample = pit2_count(pc);
    pit->high = true;
    return (u8)pit->sample;
}

void pc_tick(Pc *pc) {
    X86 *x = pc->cpu;
    for (u32 i = 0; i < pc->cpu_count; i++)
        if (!x[i].wait_sipi) x86_apic_tick(&x[i]);
    if (x->bus_deadline == USIZE_MAX || x->ticks < x->bus_deadline) return;
    u64 elapsed = x->ticks - x->bus_deadline;
    u32 period = pc->pit.period * pc->pit_scale;
    x86_set_bus_deadline(x, (pc->pit.mode == 2 || pc->pit.mode == 3) ?
        deadline(x->ticks, period - (u32)(elapsed % period)) : USIZE_MAX);
    pc_raise(pc, IRQ_PIT);
}

static X86Io pc_write(void *bus, u16 port, u32 width, u32 value) {
    Pc *pc = bus;
    if (pc->acpi_power && port >= ACPI_PM_EVT && port <= ACPI_PM_CTL) {
        if (width == 2 && port == ACPI_PM_CTL) {
            if (value & 0x2000) {
                if (((value >> 10) & 7) != ACPI_S5) return X86_IO_MISSING;
                pc->exit_code = 0x10;
                pc->acpi_s5 = true;
                return X86_IO_EXIT;
            }
            pc->acpi_control = (u16)value | 1; // SCI_EN: ACPI mode is already enabled at boot.
            return X86_IO_OK;
        }
        if (width == 2 && port == ACPI_PM_EVT) return X86_IO_OK;
        if ((width == 2 && port == ACPI_PM_EVT + 2) || (width == 4 && port == ACPI_PM_EVT)) {
            pc->acpi_enable = (u16)(value >> (width == 4 ? 16 : 0));
            return X86_IO_OK;
        }
        return X86_IO_MISSING;
    }
    if (port == DEBUG_EXIT && width == 4) {
        pc->exit_code = value;
        return X86_IO_EXIT;
    }
    if (port == 0xcf9 && width == 1 && value == 0x06) {
        pc->reset_requested = true;
        pc->exit_code = 0x10;
        return X86_IO_EXIT;
    }
    if (port == FW_SELECT && width == 2 && (value == 0 || value == 5)) {
        pc->fw_select = (u16)value;
        pc->fw_offset = 0;
        return X86_IO_OK;
    }
    if (port == PCI_ADDRESS && width == 4) {
        pc->pci_address = value & 0x80fffffcu;
        return X86_IO_OK;
    }
    if (port == 0xcfb && width == 1 && value <= 1) { pc->pci_mode = (u8)value; return X86_IO_OK; }
    if (!pc->pci_mode && width == 1 && (port == 0xcf8 || port == 0xcfa)) return X86_IO_OK;
    if (pci_data_port(port, width))
        return pc_pci_config(pc, port - PCI_DATA, width, true, &value) ? X86_IO_OK : X86_IO_MISSING;
    if ((pc->net.command & 1) && pc->net.port && port >= pc->net.port && port - pc->net.port < PC_NET_PORTS)
        return pc_net_register(pc, port - pc->net.port, width, true, &value) ? X86_IO_OK : X86_IO_MISSING;
    if (width == 2 && port == 0x3d4) {
        u32 index = value & 31;
        if (index >= sizeof pc->vga.crtc) return X86_IO_MISSING;
        pc->vga.crtc_index = (u8)index;
        return vga_write(&pc->vga, port + 1, (u8)(value >> 8)) ? X86_IO_OK : X86_IO_MISSING;
    }
    if (width != 1) return X86_IO_MISSING;
    if (port >= COM1 && port < COM1 + 8) return uart_write(pc, port - COM1, (u8)value);
    if (absent_uart(port)) return X86_IO_OK;
    if (!pc->keyboard_present && (port == 0x60 || port == 0x64)) return X86_IO_OK;
    if (port == 0x20 || port == 0x21 || port == 0xa0 || port == 0xa1) {
        if (!pic_write(&pc->pic[port >> 7], (port & 1) != 0, (u8)value)) return X86_IO_MISSING;
        refresh_irq(pc);
        return X86_IO_OK;
    }
    if (port == 0x4d0 || port == 0x4d1) {
        pc->elcr[port & 1] = (u8)value & (port & 1 ? 0xde : 0xf8);
        refresh_irq(pc);
        return X86_IO_OK;
    }
    if (port == 0x43 && (value >> 6) == 2) return pit2_control(pc, (u8)value) ? X86_IO_OK : X86_IO_MISSING;
    if (port == 0x42) return pit2_write(pc, (u8)value) ? X86_IO_OK : X86_IO_MISSING;
    if (port == 0x40 || port == 0x43) return pit_write(pc, port, (u8)value) ? X86_IO_OK : X86_IO_MISSING;
    if (port == 0x61) {
        pc->pit2.elapsed = pit2_elapsed(pc);
        pc->pit2.start = pc_now(pc);
        pc->pit2.port61 = (u8)(value & 3);
        return X86_IO_OK;
    }
    if (port == RTC_INDEX) { pc->rtc.index = (u8)value; return X86_IO_OK; }
    if (port == RTC_DATA) return rtc_write(&pc->rtc, (u8)value) ? X86_IO_OK : X86_IO_MISSING;
    if (port == 0x80) return X86_IO_OK; // Legacy port I/O delay.
    if (vga_write(&pc->vga, port, (u8)value)) return X86_IO_OK;
    return X86_IO_MISSING;
}

static bool pc_read(void *bus, u16 port, u32 width, u32 *value) {
    Pc *pc = bus;
    if (pc->acpi_power && port >= ACPI_PM_EVT && port <= ACPI_PM_CTL) {
        if (width == 2 && port == ACPI_PM_CTL) *value = pc->acpi_control | 1u;
        else if (width == 2 && port == ACPI_PM_EVT) *value = 0;
        else if (width == 2 && port == ACPI_PM_EVT + 2) *value = pc->acpi_enable;
        else if (width == 4 && port == ACPI_PM_EVT) *value = (u32)pc->acpi_enable << 16;
        else return false;
        return true;
    }
    if (port == PCI_ADDRESS && width == 4) {
        *value = pc->pci_address;
        return true;
    }
    if (port == 0xcfb && width == 1) { *value = pc->pci_mode; return true; }
    if (!pc->pci_mode && width == 1 && (port == 0xcf8 || port == 0xcfa)) { *value = 0xff; return true; }
    if (pci_data_port(port, width)) return pc_pci_config(pc, port - PCI_DATA, width, false, value);
    if ((pc->net.command & 1) && pc->net.port && port >= pc->net.port && port - pc->net.port < PC_NET_PORTS)
        return pc_net_register(pc, port - pc->net.port, width, false, value);
    if (width != 1) return false;
    if (port >= COM1 && port < COM1 + 8) *value = uart_read(pc, port - COM1);
    else if (absent_uart(port)) *value = 0xff;
    else if (!pc->keyboard_present && (port == 0x60 || port == 0x64)) *value = 0xff;
    else if (port == 0x20 || port == 0xa0) {
        Pic *p = &pc->pic[port >> 7];
        *value = p->read_active ? p->active : p->pending;
    } else if (port == 0x21) *value = pc->pic[0].mask;
    else if (port == 0xa1) *value = pc->pic[1].mask;
    else if (port == 0x4d0 || port == 0x4d1) *value = pc->elcr[port & 1];
    else if (port == 0x87) *value = 0xff; // No legacy ISA DMA controller.
    else if (port == 0x42) *value = pit2_read(pc);
    else if (port == 0x61) *value = pc->pit2.port61 |
        (pc->pit2.reload && pit2_elapsed(pc) / pc->pit_scale >= pc->pit2.reload ? 0x20u : 0u);
    else if (port == RTC_INDEX) *value = pc->rtc.index;
    else if (port == RTC_DATA) *value = rtc_read(pc);
    else if (port == 0x64) *value = pc->scan_ready;
    else if (port == 0x60) {
        *value = pc->scan_ready ? pc->scan_code : 0;
        pc->scan_ready = false;
    } else if (vga_read(pc, port, value)) return true;
    else if (port == FW_DATA) {
        static const u8 signature[] = {'Q', 'E', 'M', 'U'};
        const u8 cpus[] = {pc->cpu_count, 0};
        u32 size = pc->fw_select == 0 ? sizeof signature : sizeof cpus;
        const u8 *bytes = pc->fw_select == 0 ? signature : cpus;
        *value = pc->fw_offset < size ? bytes[pc->fw_offset++] : 0;
    } else return false;
    return true;
}

static bool pc_ipi(void *bus, u8 source, u32 destination, u32 command);

static void bind_cpu(Pc *pc, X86 *cpu, u8 id) {
    cpu->in = pc_read;
    cpu->out = pc_write;
    cpu->bus = pc;
    cpu->random = pc->cpu->random;
    cpu->ioapic_mmio = ioapic_access;
    cpu->apic_eoi = ioapic_eoi;
    cpu->mmio = pc->cpu->mmio;
    cpu->mmio_base = pc->cpu->mmio_base;
    cpu->mmio_size = pc->cpu->mmio_size;
    cpu->apic.advertised = pc->cpu->apic.advertised;
    cpu->cpu_count = pc->cpu_count;
    cpu->apic_id = id;
    cpu->threads_per_core = pc->threads_per_core;
    if (pc->cpu_count > 1) {
        cpu->peers = pc->cpu;
        cpu->ipi = pc_ipi;
    }
}

static void reset_ap(Pc *pc, u8 id) {
    X86 *cpu = &pc->cpu[id];
    u64 now = pc_now(pc);
    x86_init(cpu, pc->cpu->ram, pc->cpu->ram_size, 0);
    bind_cpu(pc, cpu, id);
    cpu->ticks = now;
    cpu->cr0 &= ~1ull;
    cpu->apic.base_msr &= ~(1ull << 8);
    cpu->wait_sipi = true;
    cpu->bootstrap16 = true;
    memset(cpu->seg, 0, sizeof cpu->seg);
}

static bool pc_ipi(void *bus, u8 source, u32 destination, u32 command) {
    Pc *pc = bus;
    u32 delivery = (command >> 8) & 7, shorthand = (command >> 18) & 3;
    if ((command & 0x800) || (delivery != 0 && delivery != 5 && delivery != 6)) return false;
    if (delivery == 5 && !(command & 0x4000)) return true; // INIT deassert.
    for (u8 id = 0; id < pc->cpu_count; id++) {
        bool selected = shorthand == 1 ? id == source : shorthand == 2 ? true :
            shorthand == 3 ? id != source : id == destination;
        if (!selected) continue;
        X86 *target = &pc->cpu[id];
        if (!delivery) {
            if (!target->wait_sipi) x86_apic_raise(target, (u8)command, false);
        } else if (!id || id == source) return false;
        else if (delivery == 5) reset_ap(pc, id);
        else if (target->wait_sipi) {
            u8 vector = (u8)command;
            target->wait_sipi = false;
            target->seg[X86_CS] = (u16)((u16)vector << 8);
            target->rip = (u32)vector << 12;
        }
    }
    return true;
}

void pc_init_cpus(Pc *pc, X86 *cpu, u8 count, u8 threads_per_core) {
    if (!count || count > PC_MAX_CPUS || (threads_per_core != 1 && threads_per_core != 2) ||
        count % threads_per_core) die("emu: invalid CPU topology");
    *pc = (Pc){.cpu = cpu, .running = cpu, .last = cpu, .ticks = cpu->ticks, .cpu_count = count,
        .threads_per_core = threads_per_core, .pit_scale = 1, .pci_mode = 1, .keyboard_present = true,
        .rtc.bytes = {[RTC_A] = 0x26, [RTC_B] = 2, [0x15] = 0x7f, [0x16] = 2},
        .vga = {.palette_mask = 0xff, .misc = 0x67}};
    bind_cpu(pc, cpu, 0);
    if (cpu->apic.advertised && count > 1) pc->io_id = (u32)count << 24;
    for (u8 id = 1; id < count; id++) reset_ap(pc, id);
    for (u32 irq = 0; irq < IOAPIC_PINS; irq++) pc->redirection[irq] = 0x10000;
}

void pc_init(Pc *pc, X86 *cpu) { pc_init_cpus(pc, cpu, 1, 1); }

u64 pc_now(const Pc *pc) { return pc->running->ticks; }

void pc_advance(Pc *pc, u64 ticks) {
    pc->ticks = ticks;
    for (u32 i = 0; i < pc->cpu_count; i++) pc->cpu[i].ticks = ticks;
}

u64 pc_apic_wake(const Pc *pc) {
    u64 earliest = USIZE_MAX;
    for (u32 i = 0; i < pc->cpu_count; i++) {
        const X86 *cpu = &pc->cpu[i];
        if (!cpu->wait_sipi && x86_irq_ready(cpu) && x86_apic_timer_unmasked(cpu))
            earliest = min_size(earliest, cpu->apic.timer_at);
    }
    return earliest;
}

bool pc_cpu_wake_pending(const Pc *pc) {
    for (u32 i = 0; i < pc->cpu_count; i++) {
        const X86 *cpu = &pc->cpu[i];
        if (!cpu->wait_sipi && (cpu->apic.ready || cpu->irq_pending) && x86_irq_ready(cpu)) return true;
    }
    return false;
}

#ifdef __APPLE__
enum { WORKER_QUOTA = 16384, WORKER_MIN_QUOTA = 512 };

typedef struct RegisterJob {
    X86 *cpus;
    u32 quota, used[2], worker[2];
} RegisterJob;

static bool run_register_pair(void *arg, usize begin, usize end, Ctx *ctx) {
    RegisterJob *job = arg;
    for (usize i = begin; i < end; i++) {
        job->used[i] = x86_run_registers(&job->cpus[i], job->quota);
        job->worker[i] = ctx->worker;
    }
    return true;
}

void pc_start_workers(Pc *pc, Ctx *ctx) {
    if (pc->cpu_count != 2 || pc->worker_context) die("emu: host workers require exactly two vCPUs");
    executor_start();
    if (executor_width() < 2) die("emu: --host-workers requires at least two executor threads");
    pc->worker_context = ctx;
}

static bool register_epoch(Pc *pc, u64 budget) {
    if (!pc->worker_context || pc->ticks < pc->worker_retry_at || budget < 2 * WORKER_MIN_QUOTA ||
        !x86_register_candidate(&pc->cpu[0]) || !x86_register_candidate(&pc->cpu[1]) ||
        pc_cpu_wake_pending(pc)) return false;
    u64 deadline = min_size(pc->cpu[0].event_at, pc->cpu[1].event_at);
    if (deadline <= pc->ticks) return false;
    u32 quota = (u32)min_size(min_size(budget, deadline - pc->ticks) / 2, WORKER_QUOTA);
    if (quota < WORKER_MIN_QUOTA) return false;
    // Reserve both workers' ticks before publishing; neither can read the clock or change RAM.
    RegisterJob job = {.cpus = pc->cpu, .quota = quota};
    if (!par_for(pc->worker_context, 2, 1, run_register_pair, &job))
        die("emu: register workers failed");
    u32 used = job.used[0] + job.used[1];
    if (job.worker[0] != job.worker[1]) {
        pc->worker_rounds++;
        pc->worker_steps += used;
    }
    pc_advance(pc, pc->ticks + used);
    if (job.used[0] < WORKER_MIN_QUOTA || job.used[1] < WORKER_MIN_QUOTA)
        pc->worker_retry_at = pc->ticks + 8 * PC_CPU_SLICE;
    return true;
}
#endif

X86Stop pc_run_cpus(Pc *pc, u64 budget, const u64 *until) {
    pc_tick(pc);
#ifdef __APPLE__
    if (!until && register_epoch(pc, budget)) return X86_LIMIT;
#endif
    // A pending interrupt wakes its target even when all CPUs are halted.
    for (u8 offset = 0; offset < pc->cpu_count; offset++) {
        u8 id = (u8)((pc->next_cpu + offset) % pc->cpu_count);
        X86 *cpu = &pc->cpu[id];
        if (cpu->wait_sipi) continue;
        pc->last = cpu;
        if ((cpu->apic.ready || cpu->irq_pending) && x86_irq_ready(cpu)) {
            if (!budget) return X86_LIMIT;
            if (!(id ? x86_apic_deliver(cpu) : pc_deliver(pc))) return cpu->stop;
        }
        if (cpu->stop == X86_HALTED) continue;
        u64 slice = min_size(budget, PC_CPU_SLICE);
        for (u32 i = 0; i < pc->cpu_count; i++) {
            const X86 *peer = &pc->cpu[i];
            if (!peer->wait_sipi && peer->event_at > pc->ticks)
                slice = min_size(slice, peer->event_at - pc->ticks);
        }
        pc->running = cpu;
        X86Stop state = x86_run(cpu, slice, until);
        pc_advance(pc, cpu->ticks);
        pc->next_cpu = (u8)((id + 1) % pc->cpu_count);
        if (state == X86_EVENT || state == X86_HALTED) return X86_LIMIT;
        return state;
    }
    pc->last = pc->cpu;
    return X86_HALTED;
}
