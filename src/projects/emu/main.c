#include "io.h"
#include "platform.h"
#include "pc.h"

enum { IMAGE_MAX = 8 * MiB, RAM_SIZE = 64 * MiB, MAX_KEYS = 4096 };

typedef struct Keys { usize next, count; u8 *code; } Keys;

static Keys encode_keys(Arena *a, const char *text) {
    static const struct { u8 first; bool shift; const char *keys; } rows[] = {
        {2, false, "1234567890-=\b\t"}, {16, false, "qwertyuiop[]\n"},
        {30, false, "asdfghjkl;'`"}, {43, false, "\\zxcvbnm,./"}, {57, false, " "},
        {2, true, "!@#$%^&*()_+"}, {16, true, "QWERTYUIOP{}"},
        {30, true, "ASDFGHJKL:\"~"}, {43, true, "|ZXCVBNM<>?"},
    };
    usize n = 0;
    while (text[n]) {
        if (n == MAX_KEYS) die("emu: PS/2 script exceeds 4096 characters");
        n++;
    }
    Keys encoded = {.code = arena_alloc(a, n * 4, 1)};
    for (usize i = 0; i < n; i++) {
        char key = text[i] == '\r' ? '\n' : text[i];
        bool found = false;
        for (usize r = 0; r < sizeof rows / sizeof *rows && !found; r++) {
            for (u32 col = 0; rows[r].keys[col]; col++) {
                if (rows[r].keys[col] != key) continue;
                if (rows[r].shift) encoded.code[encoded.count++] = 0x2a;
                u8 code = (u8)(rows[r].first + col);
                encoded.code[encoded.count++] = code;
                encoded.code[encoded.count++] = code | 0x80;
                if (rows[r].shift) encoded.code[encoded.count++] = 0xaa;
                found = true;
                break;
            }
        }
        if (!found) die("emu: PS/2 script needs US keyboard characters");
    }
    return encoded;
}

static void vga_snapshot(const X86 *x) {
    enum { BASE = 0xb8000, ROWS = 25, COLS = 80 };
    static const char title[] = "\n--- VGA text (80x25) ---\n";
    write_all(1, title, sizeof title - 1);
    char row[COLS + 1];
    for (u32 y = 0; y < ROWS; y++) {
        usize end = 0;
        for (u32 col = 0; col < COLS; col++) {
            u8 c = x->ram[BASE + (y * COLS + col) * 2];
            row[col] = !c ? ' ' : c < 32 || c > 126 ? '?' : (char)c;
            if (row[col] != ' ') end = col + 1;
        }
        row[end++] = '\n';
        write_all(1, row, end);
    }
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
    if (argc < 2) die("usage: emu IMAGE [--until HEX_ADDRESS] [--max-steps COUNT]"
        " [--serial-input TEXT | --stdin] [--pit-wakes COUNT] [--ps2-input TEXT] [--vga-text]");
    u64 target, budget = 1000000;
    const u64 *until = 0;
    const char *input = 0, *keyboard = 0;
    u64 pit_goal = 0;
    bool have_budget = false, stdin_mode = false, vga = false;
    for (int i = 2; i < argc; i++) {
        if (text_equal(argv[i], "--stdin")) {
            if (stdin_mode || input) die("emu: duplicate --stdin or --serial-input");
            stdin_mode = true;
            continue;
        }
        if (text_equal(argv[i], "--vga-text")) {
            if (vga) die("emu: duplicate --vga-text");
            vga = true;
            continue;
        }
        if (i + 1 == argc) die("emu: option needs a value");
        if (!until && text_equal(argv[i], "--until")) { target = address_arg(argv[++i]); until = &target; }
        else if (!have_budget && text_equal(argv[i], "--max-steps")) {
            budget = parse_size(argv[++i], "emu: invalid instruction budget");
            if (!budget) die("emu: instruction budget is zero");
            have_budget = true;
        } else if (!pit_goal && text_equal(argv[i], "--pit-wakes")) {
            pit_goal = parse_size(argv[++i], "emu: invalid PIT wake count");
            if (!pit_goal) die("emu: PIT wake count is zero");
        } else if (!keyboard && text_equal(argv[i], "--ps2-input")) keyboard = argv[++i];
        else if (!input && !stdin_mode && text_equal(argv[i], "--serial-input")) input = argv[++i];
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
    Keys keys = keyboard ? encode_keys(a, keyboard) : (Keys){0};
    Pc pc;
    pc_init(&pc, &cpu);
    pc.uart.input = (const u8 *)input;
    if (input) while (input[pc.uart.left]) pc.uart.left++;
    u8 stream[1024];
    X86Stop state;
    for (;;) {
        u64 before = cpu.ticks;
        state = x86_run(&cpu, budget, until);
        budget -= cpu.ticks - before;
        if (state != X86_HALTED && state != X86_EVENT) break;
        pc_tick(&pc);
        if (state == X86_HALTED && x86_irq_ready(&cpu)) {
            if (!pc.scan_ready && keys.next < keys.count && pc_irq_unmasked(&pc, IRQ_KEYBOARD)) {
                pc.scan_ready = true;
                pc.scan_code = keys.code[keys.next++];
                pc_raise(&pc, IRQ_KEYBOARD);
            }
            if (!cpu.irq_pending && pc.delivered[IRQ_PIT] < pit_goal && cpu.event_at != USIZE_MAX &&
                pc_irq_unmasked(&pc, IRQ_PIT)) {
                cpu.ticks = cpu.event_at;
                pc_tick(&pc);
            }
            if (!cpu.irq_pending && stdin_mode) {
                if (!budget) { state = X86_LIMIT; break; }
                if (!pc_irq_unmasked(&pc, IRQ_SERIAL) || !(pc.uart.regs[1] & 1))
                    die("emu: halted without COM1 receive IRQ enabled");
                if (!pc.uart.left) {
                    i64 n = platform_read_stdin(stream, sizeof stream);
                    if (n < 0) die_os("emu: read stdin", (u32)-n);
                    if (!n) die("emu: stdin reached EOF while the guest was waiting for input");
                    if ((u64)n > sizeof stream) die("emu: invalid stdin read size");
                    pc.uart.input = stream;
                    pc.uart.left = (usize)n;
                }
                pc_raise(&pc, IRQ_SERIAL);
            }
        }
        if (cpu.irq_pending && x86_irq_ready(&cpu)) {
            if (!budget) { state = X86_LIMIT; break; }
            if (!pc_deliver(&pc)) { state = cpu.stop; break; }
        } else if (state == X86_HALTED) break;
    }
    bool completed = keys.next == keys.count && !pc.scan_ready && pc.delivered[IRQ_PIT] >= pit_goal;
    bool ok = completed && (state == X86_REACHED || (!until &&
        ((state == X86_HALTED && !input && !stdin_mode) || (state == X86_EXITED && pc.exit_code == 0x10))));
    if (vga) vga_snapshot(&cpu);
#ifdef RT_DIAGNOSTICS
    Out counts = {0};
    out_text(&counts, "page-walks fetch="); out_u64(&counts, cpu.fetch_walks);
    out_text(&counts, " read="); out_u64(&counts, cpu.read_walks);
    out_text(&counts, " write="); out_u64(&counts, cpu.write_walks);
    out_text(&counts, " fetch-hits="); out_u64(&counts, cpu.fetch_hits);
    out_text(&counts, " data-hits="); out_u64(&counts, cpu.data_hits);
    out_char(&counts, '\n');
    out_flush(&counts, 2);
#endif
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
    if (stdin_mode && state == X86_EXITED) { out_text(&o, " serial-irqs="); out_u64(&o, pc.delivered[IRQ_SERIAL]); }
    if (pit_goal || keyboard) {
        out_text(&o, " pit-irqs="); out_u64(&o, pc.delivered[IRQ_PIT]);
        out_text(&o, " ps2-irqs="); out_u64(&o, pc.delivered[IRQ_KEYBOARD]);
        if (!completed) out_text(&o, " (requested device input incomplete)");
    }
    out_char(&o, '\n');
    out_flush(&o, state == X86_REACHED ? 1u : 2u);
    return ok ? 0 : 1;
}
