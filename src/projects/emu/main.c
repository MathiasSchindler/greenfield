#include "io.h"
#include "platform.h"
#include "x86.h"

enum { IMAGE_MAX = 8 * MiB, RAM_SIZE = 64 * MiB, COM1 = 0x3f8, FW_SELECT = 0x510, FW_DATA = 0x511, DEBUG_EXIT = 0xf4 };

typedef struct Uart { const u8 *input; usize left; u8 divisor[2], regs[8]; } Uart;
typedef struct Pic { u8 phase, vector, cascade, mask; bool irq4_in_service; } Pic;
typedef struct Pc {
    Uart uart;
    Pic pic[2];
    u16 fw_select, text_cursor;
    u8 crtc_index;
    u32 fw_offset, exit_code;
} Pc;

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
    if (i == 2) return 1; // No interrupt pending.
    if (i == 5) return (u8)(0x60 | (u->left != 0));
    return u->regs[i];
}

static bool pic_write(Pic *p, bool data, u8 value) {
    if (!data) {
        if (value == 0x20) { p->irq4_in_service = false; return true; }
        if (value != 0x11) return false;
        p->phase = 1;
        p->irq4_in_service = false;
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
    if ((port == 0x20 || port == 0x21) && pic_write(&pc->pic[0], port == 0x21, (u8)value)) return X86_IO_OK;
    if ((port == 0xa0 || port == 0xa1) && pic_write(&pc->pic[1], port == 0xa1, (u8)value)) return X86_IO_OK;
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
    else if (port == 0x3d4) *value = pc->crtc_index;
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

static usize read_image(Arena *a, const char *file, u8 *image) {
    Io *io = io_create(a, 1);
    i64 fd = io_open_read(file);
    if (fd < 0) die_os("emu: open guest image", (u32)-fd);
    usize used = 0;
    while (used <= IMAGE_MAX) {
        IoOp *done;
        IoOp op = {.kind = IO_READ, .handle = (u64)fd, .offset = used, .buf = image + used,
                   .len = (u32)min_size(IMAGE_MAX + 1 - used, 64 * KiB)};
        if (!io_submit(io, &op) || io_wait(io, &done, 1) != 1 || done != &op)
            die("emu: image I/O did not complete");
        if (op.status) die_os("emu: read guest image", (u32)op.os[1]);
        if (op.result > op.len) die("emu: invalid image read size");
        if (!op.result) return used;
        used += op.result;
    }
    die("emu: guest image exceeds 8 MiB");
}

static u64 address_arg(const char *s) {
    if (s[0] == '0' && s[1] == 'x') s += 2;
    if (!*s) die("emu: --until needs a hexadecimal guest address");
    u64 value = 0;
    for (; *s; s++) {
        char ch = *s;
        u32 digit;
        if (ch >= '0' && ch <= '9') digit = (u32)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') digit = (u32)(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') digit = (u32)(ch - 'A' + 10);
        else die("emu: invalid hexadecimal guest address");
        if (value > (USIZE_MAX - digit) / 16) die("emu: guest address overflows");
        value = value * 16 + digit;
    }
    return value;
}

static void hex(Out *o, u64 n) {
    static const char chars[] = "0123456789abcdef";
    char b[16];
    u32 size = 0;
    do { b[size++] = chars[n & 15]; n >>= 4; } while (n);
    out_text(o, "0x");
    while (size) out_char(o, b[--size]);
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    if (argc < 2) die("usage: emu IMAGE [--until HEX_ADDRESS] [--max-steps COUNT] [--serial-input TEXT | --stdin]");
    u64 target, budget = 1000000;
    const u64 *until = 0;
    const char *input = 0;
    bool have_budget = false, stdin_mode = false;
    for (int i = 2; i < argc; i++) {
        if (text_equal(argv[i], "--stdin")) {
            if (stdin_mode || input) die("emu: duplicate --stdin or --serial-input");
            stdin_mode = true;
            continue;
        }
        if (i + 1 == argc) die("emu: option needs a value");
        if (!until && text_equal(argv[i], "--until")) { target = address_arg(argv[++i]); until = &target; }
        else if (!have_budget && text_equal(argv[i], "--max-steps")) {
            budget = parse_size(argv[++i], "emu: invalid instruction budget");
            if (!budget) die("emu: instruction budget is zero");
            have_budget = true;
        } else if (!input && !stdin_mode && text_equal(argv[i], "--serial-input")) input = argv[++i];
        else die("emu: unknown or duplicate option");
    }

    Arena *a = arena_create(80 * MiB, 0);
    if (!a) die("emu: cannot reserve machine arena");
    u8 *ram = arena_alloc(a, RAM_SIZE, VM_GRANULE);
    u8 *image = arena_alloc(a, IMAGE_MAX + 1, 1);
    usize size = read_image(a, argv[1], image);
    X86 cpu;
    bool elf = size >= 4 && !memcmp(image, "\x7f" "ELF", 4);
    const char *error = elf ? multiboot2_load(&cpu, ram, RAM_SIZE, image, size) :
        multiboot_load(&cpu, ram, RAM_SIZE, image, size);
    if (error) die(error);
    Pc pc = {.uart = {.input = (const u8 *)input}};
    if (input) while (input[pc.uart.left]) pc.uart.left++;
    cpu.in = pc_read; cpu.out = pc_write; cpu.bus = &pc;
    u8 stream[1024];
    u64 serial_irqs = 0;
    X86Stop state;
    for (;;) {
        u64 before = cpu.ticks;
        state = x86_run(&cpu, budget, until);
        budget -= cpu.ticks - before;
        if (!stdin_mode || state != X86_HALTED) break;
        if (!budget) { state = X86_LIMIT; break; }
        Pic *master = &pc.pic[0];
        if (!x86_halted_with_if(&cpu) || master->phase || master->irq4_in_service ||
            (master->mask & 0x10) || !(pc.uart.regs[1] & 1))
            die("emu: halted without COM1 receive IRQ enabled");
        if (!pc.uart.left) {
            i64 n = platform_read_stdin(stream, sizeof stream);
            if (n < 0) die_os("emu: read stdin", (u32)-n);
            if (!n) die("emu: stdin reached EOF while the guest was waiting for input");
            if ((u64)n > sizeof stream) die("emu: invalid stdin read size");
            pc.uart.input = stream;
            pc.uart.left = (usize)n;
        }
        if (!x86_wake_irq(&cpu, (u8)(master->vector + 4))) { state = cpu.stop; break; }
        master->irq4_in_service = true;
        serial_irqs++;
    }
    bool ok = state == X86_REACHED || (!until &&
        ((state == X86_HALTED && !input) || (state == X86_EXITED && pc.exit_code == 0x10)));
    Out o = {0};
    out_text(&o, state == X86_REACHED ? "reached" : state == X86_HALTED ? "halted" :
        state == X86_EXITED ? "exited" : state == X86_LIMIT ? "instruction budget exhausted" :
        state == X86_FAULT ? "fault" : "unsupported");
    out_text(&o, " rip="); hex(&o, cpu.rip);
    out_text(&o, " mode="); out_u64(&o, cpu.mode64 ? 64 : 32);
    out_text(&o, " cpl="); out_u64(&o, cpu.cpl);
    out_text(&o, " retired="); out_u64(&o, cpu.retired);
    if (state == X86_EXITED) {
        out_text(&o, " guest-code="); hex(&o, pc.exit_code);
        if (stdin_mode) { out_text(&o, " serial-irqs="); out_u64(&o, serial_irqs); }
    } else if (ok) {
        out_text(&o, " rdi="); hex(&o, cpu.gpr[X86_DI]);
        out_text(&o, " rsi="); hex(&o, cpu.gpr[X86_SI]);
        out_text(&o, " rsp="); hex(&o, cpu.gpr[X86_SP]);
        out_text(&o, " cr3="); hex(&o, cpu.cr3);
        out_text(&o, " tr="); hex(&o, cpu.tr);
        out_text(&o, " idt-limit="); hex(&o, cpu.idt_limit);
        out_text(&o, " lstar="); hex(&o, cpu.lstar);
        out_text(&o, " apic-spurious="); hex(&o, cpu.apic.spurious);
        out_text(&o, " pic-mask="); hex(&o, (u32)pc.pic[0].mask | (u32)pc.pic[1].mask << 8);
        out_text(&o, " com1-configured=");
        const Uart *u = &pc.uart;
        out_u64(&o, u->divisor[0] == 1 && u->divisor[1] == 0 &&
            u->regs[1] == 0 && u->regs[2] == 7 && u->regs[3] == 3 && u->regs[4] == 3);
    } else if (cpu.why) {
        out_text(&o, " opcode="); hex(&o, cpu.opcode);
        out_text(&o, " address="); hex(&o, cpu.fault_address);
        out_text(&o, ": "); out_text(&o, cpu.why);
    }
    out_char(&o, '\n');
    out_flush(&o, state == X86_REACHED ? 1u : 2u);
    return ok ? 0 : 1;
}
