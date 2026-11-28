#include "pc.h"
#include "usb_xhci.h"

enum { RAM_BYTES = 64 * MiB, IMAGE_BYTES = 8 * MiB, INPUT_BYTES = 1024, MAX_SLICE = 1000000 };
enum { WASM_MORE, WASM_INPUT, WASM_EXIT, WASM_ERROR, WASM_USB, WASM_IDLE };
static u8 ram[RAM_BYTES], image[IMAGE_BYTES], input[INPUT_BYTES];
static X86 cpu;
static Pc pc;
static bool started, stopped, network;
static u64 idle_until;

__attribute__((import_module("host"), import_name("output")))
void host_output(u32 offset, u32 size);
__attribute__((import_module("host"), import_name("report")))
void host_report(u32 offset, u32 size);
__attribute__((import_module("host"), import_name("random")))
int host_random(u32 offset, u32 size);

static int random_bytes(u8 *out, usize len) {
    return host_random((u32)(usize)out, (u32)len);
}

void write_all(u32 fd, const void *data, usize size) {
    if (fd != 1) __builtin_trap();
    host_output((u32)(usize)data, (u32)size);
}

static void report(const char *text) {
    u32 size = 0;
    while (text[size]) size++;
    host_report((u32)(usize)text, size);
}

_Noreturn void die(const char *text) {
    report(text);
    __builtin_trap();
}

void *memcpy(void *restrict dst, const void *restrict src, usize size) {
    u8 *d = dst;
    const u8 *s = src;
    for (usize i = 0; i < size; i++) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, usize size) {
    u8 *d = dst;
    const u8 *s = src;
    if ((usize)d > (usize)s && (usize)d - (usize)s < size) {
        while (size) { size--; d[size] = s[size]; }
    } else {
        for (usize i = 0; i < size; i++) d[i] = s[i];
    }
    return dst;
}

void *memset(void *dst, int value, usize size) {
    u8 *d = dst;
    for (usize i = 0; i < size; i++) d[i] = (u8)value;
    return dst;
}

int memcmp(const void *a, const void *b, usize size) {
    const u8 *x = a, *y = b;
    for (usize i = 0; i < size; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

#define EXPORT(name) __attribute__((export_name(#name)))
EXPORT(image_offset) u32 image_offset(void) { return (u32)(usize)image; }
EXPORT(image_capacity) u32 image_capacity(void) { return IMAGE_BYTES; }
EXPORT(input_offset) u32 input_offset(void) { return (u32)(usize)input; }
EXPORT(input_capacity) u32 input_capacity(void) { return INPUT_BYTES; }
EXPORT(retired) u64 retired(void) { return cpu.retired; }
EXPORT(idle_delay_ns) u32 idle_delay_ns(void) {
    return idle_until > cpu.ticks ? (u32)min_size(idle_until - cpu.ticks, 0xffffffffu) : 0;
}

EXPORT(boot) bool boot(u32 size, u32 usb) {
    if (started || !size || size > sizeof image) {
        report("invalid image size or instance already booted");
        return false;
    }
    const char *error = multiboot_load(&cpu, ram, sizeof ram, image, size);
    if (error) {
        report(error);
        return false;
    }
    cpu.random = random_bytes;
    cpu.apic.advertised = true;
    pc_init(&pc, &cpu);
    network = usb >= 2;
    if (usb && !usb_xhci_attach(&cpu, usb == 3, network)) {
        report("could not attach virtual xHCI");
        return false;
    }
    if (network) pc.pit_scale = (1000000000u + PIT_HZ / 2) / PIT_HZ;
    started = true;
    return true;
}

static bool awaiting_input(void) {
    return x86_irq_ready(&cpu) && pc_irq_unmasked(&pc, IRQ_SERIAL) &&
           (pc.uart.regs[1] & 1) && !pc.uart.left;
}

EXPORT(serial_input) bool serial_input(u32 size) {
    if (!started || stopped || cpu.stop != X86_HALTED || !awaiting_input() ||
        !size || size > sizeof input) return false;
    pc_serial_input(&pc, input, size);
    if (!(pc.uart.regs[4] & 8)) pc_raise(&pc, IRQ_SERIAL);
    return true;
}

EXPORT(step) u32 step(u32 budget, u32 idle_ns) {
    if (!started || stopped || !budget || budget > MAX_SLICE) {
        report("invalid emulator state or slice budget");
        return WASM_ERROR;
    }
    u64 left = budget;
    if (usb_xhci_pending()) return WASM_USB;
    if (idle_until) {
        u64 advance = min_size(idle_ns, idle_delay_ns());
        pc_advance(&pc, cpu.ticks + advance);
        idle_until = 0;
    }
    while (left) {
        u64 before = cpu.ticks;
        X86Stop state = x86_run(&cpu, left, 0);
        left -= cpu.ticks - before;
        if (usb_xhci_pending()) return WASM_USB;
        if (state == X86_LIMIT) return WASM_MORE;
        if (state == X86_EXITED && pc.exit_code == 0x10) {
            stopped = true;
            return WASM_EXIT;
        }
        if (state != X86_EVENT && state != X86_HALTED) goto failed;
        pc_tick(&pc);
        if ((cpu.irq_pending || cpu.apic.ready) && x86_irq_ready(&cpu)) {
            if (!pc_deliver(&pc)) goto failed;
        } else if (state == X86_HALTED) {
            u64 pit_wake = pc_irq_unmasked(&pc, IRQ_PIT) ? cpu.bus_deadline : USIZE_MAX;
            u64 wake = min_size(pit_wake, pc_apic_wake(&pc));
            if (network && wake != USIZE_MAX && x86_irq_ready(&cpu)) {
                idle_until = wake;
                return WASM_IDLE;
            }
            if (awaiting_input()) return WASM_INPUT;
            if (wake != USIZE_MAX && x86_irq_ready(&cpu)) {
                pc_advance(&pc, wake);
                pc_tick(&pc);
                continue;
            }
            report("guest halted without serial input enabled");
            stopped = true;
            return WASM_ERROR;
        } else if (before == cpu.ticks) {
            report("guest event did not advance");
            stopped = true;
            return WASM_ERROR;
        }
    }
    return WASM_MORE;
failed:
    report(cpu.why ? cpu.why : "guest stopped unexpectedly");
    stopped = true;
    return WASM_ERROR;
}
