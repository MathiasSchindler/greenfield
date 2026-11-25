#include "io.h"
#include "platform.h"
#include "pc.h"

enum { IMAGE_MAX = 64 * MiB, DISK_MAX = 128 * MiB, INPUT_CHUNK = 256 * KiB, MAX_KEYS = 4096, NET_SLICE = 65536 };

typedef struct Image { u8 *data; usize size; } Image;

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

static void complete_image_io(Io *io, IoOp *op) {
    IoOp *done;
    if (!io_submit(io, op) || io_wait(io, &done, 1) != 1 || done != op)
        die("emu: image I/O did not complete");
    if (op->status) die_os("emu: guest image I/O", (u32)op->os[1]);
    if (op->result > op->len) die("emu: invalid image I/O size");
}

static Image read_image(Arena *a, Io *io, const char *file, usize max) {
    i64 fd = io_open_read(file);
    if (fd < 0) die_os("emu: open guest image", (u32)-fd);
    usize used = 0, capacity = INPUT_CHUNK, start = arena_mark(a);
    u8 *image = arena_alloc(a, capacity, 1);
    for (;;) {
        if (used == capacity) {
            if (used > max) die("emu: input exceeds the guest image or disk size limit");
            usize next = min_size(capacity + INPUT_CHUNK, max + 1);
            image = arena_extend(a, image, capacity, next, 1);
            capacity = next;
        }
        IoOp op = {.kind = IO_READ, .handle = (u64)fd, .offset = used, .buf = image + used,
                   .len = (u32)(capacity - used)};
        complete_image_io(io, &op);
        if (!op.result) break;
        used += op.result;
    }
    IoOp close = {.kind = IO_CLOSE, .handle = (u64)fd};
    complete_image_io(io, &close);
    arena_rewind(a, start + used);
    return (Image){image, used};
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

static void trace_cpu(const X86 *x, const Pc *pc, u64 steps) {
    Out o = {0};
    out_text(&o, "trace steps="); out_u64(&o, steps);
    out_text(&o, " ticks="); out_u64(&o, x->ticks);
    out_text(&o, " rip="); hex(&o, x->rip);
    out_text(&o, " cr3="); hex(&o, x->cr3);
    out_text(&o, " flags="); hex(&o, x->flags);
    out_text(&o, " pit-irqs="); out_u64(&o, pc->delivered[IRQ_PIT]);
    out_text(&o, " pic-mask="); hex(&o, pc->pic[0].mask);
    out_text(&o, " pic-pending="); hex(&o, pc->pic[0].pending);
    out_text(&o, " pic-active="); hex(&o, pc->pic[0].active);
    out_text(&o, " pit-mode="); out_u64(&o, pc->pit.mode);
    out_text(&o, " pit-period="); out_u64(&o, pc->pit.period);
    out_text(&o, " event-at="); hex(&o, x->event_at);
    out_char(&o, '\n');
    out_flush(&o, 2);
}

static void timing(const char *label, u64 ns) {
    Out o = {0};
    out_text(&o, "timing "); out_text(&o, label);
    out_text(&o, "-ns="); out_u64(&o, ns);
    out_char(&o, '\n'); out_flush(&o, 2);
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    if (argc < 2) die("usage: emu IMAGE [--until HEX_ADDRESS] [--max-steps COUNT]"
        " [--serial-input TEXT | --stdin] [--pit-wakes COUNT] [--ps2-input TEXT] [--vga-text]"
        " [--ram-mib COUNT] [--initrd FILE] [--cmdline TEXT] [--until-serial TEXT]"
        " [--trace-every STEPS] [--time-handoff HEX_ADDRESS] [--disk FILE] [--apic] [--rtc-host]"
        " [--net-local PORT --net-peer PORT [--net-host-clock]] [--cpus COUNT] [--threads-per-core COUNT] [--host-workers]");
    u64 target, budget = 1000000;
    u64 trace = 0, handoff = 0, handoff_ns = 0;
    const u64 *until = 0;
    const char *input = 0, *keyboard = 0, *initrd_path = 0, *command = 0, *serial_mark = 0, *disk_path = 0;
    usize ram_mib = 0;
    u16 net_local = 0, net_peer = 0;
    u8 cpu_count = 1;
    u8 threads_per_core = 0;
    bool have_cpu_count = false, host_workers = false;
    bool net_host_clock = false;
    u64 pit_goal = 0;
    bool have_budget = false, stdin_mode = false, vga = false, timed = false, apic = false, rtc_host = false;
    for (int i = 2; i < argc; i++) {
        if (text_equal(argv[i], "--net-host-clock")) {
            if (net_host_clock) die("emu: duplicate --net-host-clock");
            net_host_clock = true;
            continue;
        }
        if (text_equal(argv[i], "--host-workers")) {
            if (host_workers) die("emu: duplicate --host-workers");
            host_workers = true;
            continue;
        }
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
        if (text_equal(argv[i], "--apic")) {
            if (apic) die("emu: duplicate --apic");
            apic = true;
            continue;
        }
        if (text_equal(argv[i], "--rtc-host")) {
            if (rtc_host) die("emu: duplicate --rtc-host");
            rtc_host = true;
            continue;
        }
        if (i + 1 == argc) die("emu: option needs a value");
        if (!until && !serial_mark && text_equal(argv[i], "--until")) { target = address_arg(argv[++i]); until = &target; }
        else if (!have_budget && text_equal(argv[i], "--max-steps")) {
            budget = parse_size(argv[++i], "emu: invalid instruction budget");
            if (!budget) die("emu: instruction budget is zero");
            have_budget = true;
        } else if (!pit_goal && text_equal(argv[i], "--pit-wakes")) {
            pit_goal = parse_size(argv[++i], "emu: invalid PIT wake count");
            if (!pit_goal) die("emu: PIT wake count is zero");
        } else if (!keyboard && text_equal(argv[i], "--ps2-input")) keyboard = argv[++i];
        else if (!trace && text_equal(argv[i], "--trace-every")) {
            trace = parse_size(argv[++i], "emu: invalid trace interval");
            if (!trace) die("emu: trace interval is zero");
        } else if (!timed && text_equal(argv[i], "--time-handoff")) {
            handoff = address_arg(argv[++i]);
            timed = true;
        }
        else if (!have_cpu_count && text_equal(argv[i], "--cpus")) {
            usize count = parse_size(argv[++i], "emu: invalid CPU count");
            if (!count || count > PC_MAX_CPUS) die("emu: CPU count must be 1..16");
            cpu_count = (u8)count;
            have_cpu_count = true;
        }
        else if (!threads_per_core && text_equal(argv[i], "--threads-per-core")) {
            usize count = parse_size(argv[++i], "emu: invalid threads per core");
            if (count != 1 && count != 2) die("emu: threads per core must be 1 or 2");
            threads_per_core = (u8)count;
        }
        else if (!input && !stdin_mode && text_equal(argv[i], "--serial-input")) input = argv[++i];
        else if (!initrd_path && text_equal(argv[i], "--initrd")) initrd_path = argv[++i];
        else if (!command && text_equal(argv[i], "--cmdline")) command = argv[++i];
        else if (!disk_path && text_equal(argv[i], "--disk")) disk_path = argv[++i];
        else if ((!net_local && text_equal(argv[i], "--net-local")) || (!net_peer && text_equal(argv[i], "--net-peer"))) {
            u16 *port = text_equal(argv[i], "--net-local") ? &net_local : &net_peer;
            usize value = parse_size(argv[++i], "emu: invalid loopback Ethernet UDP port");
            if (!value || value > 65535) die("emu: loopback Ethernet UDP port must be 1..65535");
            *port = (u16)value;
        }
        else if (!until && !serial_mark && text_equal(argv[i], "--until-serial")) serial_mark = argv[++i];
        else if (!ram_mib && text_equal(argv[i], "--ram-mib")) {
            ram_mib = parse_size(argv[++i], "emu: invalid RAM size");
            if (ram_mib < 16 || ram_mib > 1024 || ram_mib % 2) die("emu: RAM must be 16..1024 MiB in 2 MiB units");
        }
        else die("emu: unknown or duplicate option");
    }

    usize serial_mark_size = 0;
    if (serial_mark) {
        while (serial_mark_size <= SERIAL_MARK_MAX && serial_mark[serial_mark_size]) serial_mark_size++;
        if (!serial_mark_size || serial_mark_size > SERIAL_MARK_MAX) die("emu: serial marker must be 1..128 bytes");
    }
    if (timed && until) die("emu: --time-handoff requires a serial checkpoint or a full run");
    if (!threads_per_core) threads_per_core = 1;
    if (cpu_count % threads_per_core) die("emu: CPU count must be divisible by threads per core");
    if (host_workers && cpu_count != 2) die("emu: --host-workers requires --cpus 2");
#ifndef __APPLE__
    if (host_workers) die("emu: --host-workers is currently available only on macOS");
#endif
    if ((net_local == 0) != (net_peer == 0) || (net_local && net_local == net_peer))
        die("emu: --net-local and --net-peer require two distinct UDP ports");
#ifdef _WIN32
    if (net_local) die("emu: UDP networking is not available on Windows");
    if (stdin_mode) die("emu: --stdin is not available on Windows; use --serial-input");
#endif
    u64 load_started = timed ? time_ns() : 0;
    Arena *files = arena_create(2 * IMAGE_MAX + MiB, 0);
    if (!files) die("emu: cannot reserve image input arena");
    Io *io = io_create(files, 1);
    Image image = read_image(files, io, argv[1], IMAGE_MAX), initrd = {0}, disk = {0};
    bool is_linux = linux_bzimage(image.data, image.size);
    if (net_host_clock && (!net_local || is_linux || cpu_count != 1 || pit_goal))
        die("emu: --net-host-clock needs a single-vCPU Multiboot network guest without --pit-wakes");
    if (is_linux && cpu_count > 1 && !apic) die("emu: Linux SMP requires --apic");
    if (!have_budget) {
        if (is_linux) budget = cpu_count > 1 ? 12000000000ull : 1500000000;
        else if (cpu_count > 1) budget = 100000000;
    }
    if (!is_linux && (initrd_path || command || apic)) die("emu: --initrd, --cmdline and --apic require a Linux bzImage");
    if (initrd_path) {
        initrd = read_image(files, io, initrd_path, IMAGE_MAX);
        if (!initrd.size) die("emu: empty Linux initrd");
    }
    if (disk_path) {
        Arena *media = arena_create(DISK_MAX + MiB, 0);
        if (!media) die("emu: cannot reserve read-only disk arena");
        disk = read_image(media, io, disk_path, DISK_MAX);
        if (!disk.size) die("emu: empty read-only disk image");
    }
    usize ram_size = (ram_mib ? ram_mib : is_linux ? 256 : 64) * MiB;
    Arena *a = arena_create(ram_size + MiB, 0);
    if (!a) die("emu: cannot reserve machine arena");
    u8 *ram = arena_alloc(a, ram_size, VM_GRANULE);
    X86 *cpus = arena_alloc_array(a, cpu_count, sizeof *cpus, _Alignof(X86));
    bool elf = image.size >= 4 && !memcmp(image.data, "\x7f" "ELF", 4);
    if (!command) command = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200n8 debug nokaslr";
    const char *error = is_linux ? linux_load(cpus, ram, ram_size, image.data, image.size, initrd.data, initrd.size, command) :
        elf ? multiboot2_load(cpus, ram, ram_size, image.data, image.size) :
        multiboot_load(cpus, ram, ram_size, image.data, image.size);
    if (error) die(error);
#ifndef _WIN32
    cpus->random = platform_random_bytes;
#endif
    if (apic) linux_apic_tables(cpus, cpu_count);
    arena_destroy(files);
    Keys keys = keyboard ? encode_keys(a, keyboard) : (Keys){0};
    Pc pc;
    pc_init_cpus(&pc, cpus, cpu_count, threads_per_core);
#ifdef __APPLE__
    if (host_workers) pc_start_workers(&pc, ctx);
#endif
#ifndef _WIN32
    i64 net_socket = -1;
    if (net_local) pc_attach_udp(&pc, net_local, net_peer, &net_socket);
#endif
    pc.acpi_power = apic;
    if (rtc_host) {
        u64 now = platform_unix_seconds();
        if (now < 946684800) die("emu: --rtc-host requires a host date from 2000 onward");
        pc.rtc.seed_seconds = now - 946684800;
    }
    if (disk_path && !pc_attach_disk(&pc, disk.data, disk.size))
        die("emu: read-only disk image must be a multiple of 512 bytes");
    if (is_linux) {
        pc.pit_scale = LINUX_PIT_SCALE;
        pc.keyboard_present = keyboard != 0;
    }
    if (net_host_clock) pc.pit_scale = (1000000000u + PIT_HZ / 2) / PIT_HZ;
    if (input) {
        usize bytes = 0;
        while (input[bytes]) bytes++;
        pc_serial_input(&pc, (const u8 *)input, bytes);
    }
    pc.serial_mark = serial_mark;
    pc.mark_size = serial_mark_size;
#ifndef _WIN32
    u8 stream[1024];
#endif
    X86Stop state;
    bool handed_off = false;
    u64 running_since = timed ? time_ns() : 0, trace_left = trace, steps = 0;
    u64 wall_start = 0, tick_start = 0;
    if (timed) timing("image-load", running_since - load_started);
    for (;;) {
        u64 before = cpus->ticks, limit = trace ? min_size(budget, trace_left) : budget;
        if (net_local) limit = min_size(limit, NET_SLICE);
        const u64 *checkpoint = timed && !handed_off ? &handoff : until;
        state = cpu_count > 1 ? pc_run_cpus(&pc, limit, checkpoint) : x86_run(cpus, limit, checkpoint);
        u64 consumed = cpus->ticks - before;
        budget -= consumed;
        steps += consumed;
        if (trace) {
            trace_left -= consumed;
            if (!trace_left) {
                trace_cpu(pc.last, &pc, steps);
                trace_left = trace;
            }
        }
        bool sliced = state == X86_LIMIT && budget;
        if (net_host_clock && !wall_start && state == X86_HALTED) {
            wall_start = time_ns();
            tick_start = cpus->ticks;
        }
        if (wall_start && (sliced || state == X86_EVENT || state == X86_HALTED)) {
            // Multiboot network guests use one nanosecond per TSC tick.
            u64 wall_ticks = tick_start + (time_ns() - wall_start);
            if (wall_ticks > cpus->ticks) pc_advance(&pc, wall_ticks);
        }
        if (net_local && (sliced || state == X86_EVENT || state == X86_HALTED) && !pc_net_service(&pc))
            die("emu: invalid virtio-net queue or packet");
        if (sliced) continue;
        if (timed && !handed_off && state == X86_REACHED && pc.last->stop == X86_RUNNING) {
            handoff_ns = time_ns();
            timing("guest-to-handoff", handoff_ns - running_since);
            handed_off = true;
            continue;
        }
        if (state != X86_HALTED && state != X86_EVENT) break;
        pc_tick(&pc);
        if (cpu_count > 1 && state == X86_HALTED && pc_cpu_wake_pending(&pc)) continue;
        if (state == X86_HALTED && (cpu_count > 1 || x86_irq_ready(cpus))) {
            bool bsp_eligible = x86_irq_ready(cpus);
            if (bsp_eligible && !pc.scan_ready && keys.next < keys.count && pc_irq_unmasked(&pc, IRQ_KEYBOARD)) {
                pc.scan_ready = true;
                pc.scan_code = keys.code[keys.next++];
                pc_raise(&pc, IRQ_KEYBOARD);
                if (cpu_count > 1 && pc_cpu_wake_pending(&pc)) continue;
            }
#ifdef _WIN32
            bool serial_wait = false;
#else
            bool serial_ready = bsp_eligible && pc_irq_unmasked(&pc, IRQ_SERIAL) && (pc.uart.regs[1] & 1);
            bool serial_wait = stdin_mode && serial_ready && !pc.uart.left &&
                !cpus->irq_pending && !cpus->apic.ready &&
                ((!is_linux && !net_local && cpu_count == 1) || platform_stdin_ready());
#endif
            bool advance_timer = pc.delivered[IRQ_PIT] < pit_goal || (is_linux && !serial_wait);
            u64 next = advance_timer && pc_irq_unmasked(&pc, IRQ_PIT) ? cpus->bus_deadline : USIZE_MAX;
            if (!serial_wait && !net_host_clock) next = min_size(next, pc_apic_wake(&pc));
            if ((!bsp_eligible || (!cpus->irq_pending && !cpus->apic.ready)) && next != USIZE_MAX) {
                pc_advance(&pc, next);
                if (cpu_count > 1) continue;
                pc_tick(&pc);
            }
#ifndef _WIN32
            if (!cpus->irq_pending && !cpus->apic.ready && stdin_mode && (!net_local || serial_wait)) {
                if (!budget) { state = X86_LIMIT; break; }
                if (!serial_ready)
                    die("emu: halted without COM1 receive IRQ enabled");
                if (!pc.uart.left) {
                    i64 n = platform_read_stdin(stream, sizeof stream);
                    if (n < 0) die_os("emu: read stdin", (u32)-n);
                    if (!n) die("emu: stdin reached EOF while the guest was waiting for input");
                    if ((u64)n > sizeof stream) die("emu: invalid stdin read size");
                    pc_serial_input(&pc, stream, (usize)n);
                    // Preserve the direct Multiboot console wakeup when the guest leaves OUT2 clear.
                    if (!is_linux && !(pc.uart.regs[4] & 8)) pc_raise(&pc, IRQ_SERIAL);
                }
            }
#endif
        }
        if (cpu_count > 1 && state == X86_HALTED && pc_cpu_wake_pending(&pc)) continue;
        if ((cpus->irq_pending || cpus->apic.ready) && x86_irq_ready(cpus)) {
            if (!budget) { state = X86_LIMIT; break; }
            if (!pc_deliver(&pc)) { state = cpus->stop; break; }
        } else if (state == X86_HALTED) {
            if (!net_local || !budget || !x86_irq_ready(cpus)) break;
            sleep_ns(1000000);
        }
    }
    bool completed = keys.next == keys.count && !pc.scan_ready && pc.delivered[IRQ_PIT] >= pit_goal;
    bool ok = completed && (!timed || handed_off) && (state == X86_REACHED || (!until && !serial_mark &&
        ((state == X86_HALTED && !is_linux && !input && !stdin_mode) || (state == X86_EXITED && pc.exit_code == 0x10))));
    const X86 *report = pc.last;
#ifdef __APPLE__
    if (host_workers) {
        Out stats = {0};
        out_text(&stats, "host-worker rounds="); out_u64(&stats, pc.worker_rounds);
        out_text(&stats, " steps="); out_u64(&stats, pc.worker_steps);
        out_char(&stats, '\n'); out_flush(&stats, 2);
    }
#endif
    if (trace) trace_cpu(report, &pc, steps);
    if (timed) {
        if (handed_off) timing("kernel-after-handoff", time_ns() - handoff_ns);
        else warn("emu: guest did not reach timed handoff");
    }
    if (disk_path) {
        Out stats = {0};
        out_text(&stats, "disk requests="); out_u64(&stats, pc.disk.requests);
        out_text(&stats, " read-bytes="); out_u64(&stats, pc.disk.bytes_read);
        out_char(&stats, '\n'); out_flush(&stats, 2);
    }
    if (net_local) {
        Out stats = {0};
        out_text(&stats, "net sent="); out_u64(&stats, pc.net.sent);
        out_text(&stats, " received="); out_u64(&stats, pc.net.received);
        out_char(&stats, '\n'); out_flush(&stats, 2);
    }
    if (vga) vga_snapshot(report);
#ifdef RT_DIAGNOSTICS
    Out counts = {0};
    out_text(&counts, "page-walks fetch="); out_u64(&counts, report->fetch_walks);
    out_text(&counts, " read="); out_u64(&counts, report->read_walks);
    out_text(&counts, " write="); out_u64(&counts, report->write_walks);
    out_text(&counts, " fetch-hits="); out_u64(&counts, report->fetch_hits);
    out_text(&counts, " data-hits="); out_u64(&counts, report->data_hits);
    out_char(&counts, '\n');
    out_text(&counts, "execution warm-slices="); out_u64(&counts, report->warm_slices);
    out_text(&counts, " warm-ring0-events="); out_u64(&counts, report->warm_ring0_events);
    out_text(&counts, " rep-move-store-steps="); out_u64(&counts, report->string_steps);
    out_text(&counts, " bulk-steps="); out_u64(&counts, report->bulk_steps);
    out_text(&counts, " decode-lookups="); out_u64(&counts, report->decode_lookups);
    out_text(&counts, " decode-hits="); out_u64(&counts, report->decode_hits);
    out_text(&counts, " address-hits="); out_u64(&counts, report->address_hits);
    out_char(&counts, '\n');
    out_flush(&counts, 2);
#endif
    Out o = {0};
    out_text(&o, state == X86_REACHED ? "reached" : state == X86_HALTED ? "halted" :
        state == X86_EXITED ? "exited" : state == X86_LIMIT ? "instruction budget exhausted" :
        state == X86_FAULT ? "fault" : "unsupported");
    out_text(&o, " rip="); hex(&o, report->rip);
    out_text(&o, " mode="); out_u64(&o, report->mode64 ? 64 : report->bootstrap16 ? 16 : 32);
    out_text(&o, " cpl="); out_u64(&o, report->cpl);
    out_text(&o, " retired="); out_u64(&o, report->retired);
    if (cpu_count > 1) { out_text(&o, " cpu="); out_u64(&o, report->apic_id); }
    if (state == X86_EXITED) {
        out_text(&o, " guest-code="); hex(&o, pc.exit_code);
        if (pc.acpi_s5) out_text(&o, " acpi-s5");
        if (pc.reset_requested) out_text(&o, " system-reset");
    } else if (ok) {
        out_text(&o, " rdi="); hex(&o, report->gpr[X86_DI]);
        out_text(&o, " rsi="); hex(&o, report->gpr[X86_SI]);
        out_text(&o, " rsp="); hex(&o, report->gpr[X86_SP]);
        out_text(&o, " cr3="); hex(&o, report->cr3);
        out_text(&o, " tr="); hex(&o, report->tr);
        out_text(&o, " idt-limit="); hex(&o, report->idt_limit);
        out_text(&o, " lstar="); hex(&o, report->lstar);
        out_text(&o, " apic-spurious="); hex(&o, report->apic.spurious);
        out_text(&o, " pic-mask="); hex(&o, (u32)pc.pic[0].mask | (u32)pc.pic[1].mask << 8);
        out_text(&o, " com1-configured=");
        const Uart *u = &pc.uart;
        out_u64(&o, u->divisor[0] == 1 && u->divisor[1] == 0 &&
            u->regs[1] == 0 && u->regs[2] == 7 && u->regs[3] == 3 && u->regs[4] == 3);
    } else if (report->why) {
        out_text(&o, " opcode="); hex(&o, report->opcode);
        out_text(&o, " address="); hex(&o, report->fault_address);
        if (state == X86_FAULT && report->fault_pending) {
            out_text(&o, " vector="); out_u64(&o, report->fault_vector);
            out_text(&o, " error="); hex(&o, report->fault_error);
        }
        out_text(&o, ": "); out_text(&o, report->why);
    }
    if (stdin_mode && state == X86_EXITED) { out_text(&o, " serial-irqs="); out_u64(&o, pc.delivered[IRQ_SERIAL]); }
    if (apic) {
        out_text(&o, " apic-irqs="); out_u64(&o, report->apic.delivered);
        out_text(&o, " deadline-irqs="); out_u64(&o, report->apic.deadline_raised);
    }
    if (pit_goal || keyboard) {
        out_text(&o, " pit-irqs="); out_u64(&o, pc.delivered[IRQ_PIT]);
        out_text(&o, " ps2-irqs="); out_u64(&o, pc.delivered[IRQ_KEYBOARD]);
        if (!completed) out_text(&o, " (requested device input incomplete)");
    }
    out_char(&o, '\n');
    out_flush(&o, state == X86_REACHED && !serial_mark ? 1u : 2u);
    return ok ? 0 : 1;
}
