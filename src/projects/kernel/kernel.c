#include "kernel.h"
#include "process.h"
#include "vm.h"
#include "net.h"
#include "drivers/virtio_net.h"
#include "drivers/rtl8168.h"
#include "scheduler.h"
#include "query.h"
#if defined(GREENFIELD_GND) || defined(GREENFIELD_DOCS_TLS)
#include "drivers/virtio_blk.h"
#endif
#include "elf.h"
#include "ramfs.h"
#include "cpu.h"
#include "port.h"
#include "pci.h"
#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
#include "emu_xhci.h"
#include "drivers/xhci.h"
#endif
#ifdef EMU_RTL8153_NET
#include "drivers/rtl815x.h"
#endif
#ifdef GREENFIELD_UEFI
#include "framebuffer.h"
#include "drivers/xhci.h"
#include "uefi_platform.h"
#ifdef UEFI_AMDVI
#include "drivers/amdvi.h"
#endif
extern void xhci_entry(void);
#endif

enum { QEMU_EXIT = 0xf4, XAPIC_BROADCAST = 255 };
extern const u8 __kernel_stack[], __kernel_stack_top[], __trap_stack[], __trap_stack_top[];
extern const u8 ap_trampoline_start[], ap_trampoline_end[], ap_pm_target[], ap_lm_target[], ap_gdt_base[];
extern void (*const trap_entries[32])(void);
extern const u64 boot_gdt[5];
extern void syscall_entry(void);
extern void pit_entry(void);
#ifdef UEFI_RTL8168_MSI
extern void rtl8168_entry(void);
#endif
extern void serial_entry(void);
extern void net_irq_9(void), net_irq_10(void), net_irq_11(void), net_irq_12(void);
extern void pic_spurious_entry(void);
extern void ap_work_entry(void);
extern void dispatch_entry(void);
extern void quantum_entry(void);

static _Alignas(PAGE) u64 lapic_pd[512], lapic_pt[512];
#ifdef GREENFIELD_UEFI
static AcpiInfo uefi_devices;
static bool efi_booted, serial_present, efi_qemu;
#endif

static BootChain boot_chain;
static _Alignas(CACHE_LINE) Cpu boot_cpu;
static _Alignas(CACHE_LINE) Cpu ap_cpus[BOOT_MAX_CPUS - 1];
static u32 secondary_count, next_secondary;
static usize ap_trampoline;
static BootPciInfo pci_inventory[256];
static PciDevice rtl8168_pci;
static bool rtl8168_ambiguous;
static usize pci_count;
static bool pci_scanned, pci_truncated;
static u64 boot_tsc_start, uptime_scale;
static bool log_lock;
typedef struct KernelLogLine {
    u64 ticks;
    char text[BOOT_LOG_TEXT];
} KernelLogLine;
static KernelLogLine log_lines[65];
enum { LOG_SLOTS = sizeof log_lines / sizeof *log_lines };
static usize log_next, log_count, log_len;
u64 clock_scale = BOOT_CLOCK_UNIT;
u32 ap_boot_cr3;
usize ap_boot_stack;
Cpu *ap_boot_cpu;
extern _Noreturn void ap_resume(Cpu *cpu);

static bool qemu_platform(void) {
    out16(0x510, 0);
    return in8(0x511) == 'Q' && in8(0x511) == 'E' && in8(0x511) == 'M' && in8(0x511) == 'U';
}

bool guest_poweroff_supported(void) {
#ifdef GREENFIELD_UEFI
    if (efi_booted) return efi_qemu;
#endif
    return qemu_platform();
}

i64 platform_reboot(void) {
    u16 port = 0;
    u8 value = 0;
    bool virtual = false;
#ifdef GREENFIELD_UEFI
    if (efi_booted) {
        port = uefi_devices.reset_port;
        value = uefi_devices.reset_value;
        virtual = efi_qemu;
    } else
#endif
        virtual = qemu_platform();
    if (!port && virtual) { port = 0xcf9; value = 0x06; }
    if (!port) return BOOT_UNSUPPORTED;
#ifdef UEFI_RTL8168_NET
    if (!rtl8168_stop()) serial_text("kernel: RTL8168H DMA stop could not be confirmed\n");
#endif
    serial_text("reboot: requesting system reset\n");
    out8(port, value);
    u64 start = clock_ns();
    while (clock_ns() - start < 100000000) cpu_relax();
    return BOOT_INVALID;
}

_Noreturn void stop(u32 code) {
#ifdef UEFI_RTL8168_NET
    if (!rtl8168_stop()) serial_text("kernel: RTL8168H DMA stop could not be confirmed\n");
#endif
#ifdef GREENFIELD_UEFI
    if (efi_booted) xhci_keyboard_stop();
#endif
#ifdef UEFI_AMDVI
    amdvi_report_events();
#endif
#if defined(UEFI_FAULT_TEST) || defined(UEFI_TRAP_TEST)
    if (efi_booted && code == 0x11) for (;;) __asm__ volatile("cli; hlt");
#endif
#ifdef GREENFIELD_UEFI
    if (!efi_booted || efi_qemu)
#endif
    __asm__ volatile("outl %0, %1" :: "a"(code), "Nd"((u16)QEMU_EXIT) : "memory");
    for (;;) __asm__ volatile("cli; hlt");
}

static void serial_init(void) {
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 0x80);
    out8(COM1, 1);
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 3);
    out8(COM1 + 2, 7);
    out8(COM1 + 4, 3);
}

static void serial_byte(u8 byte) {
#ifdef GREENFIELD_UEFI
    if (efi_booted && !serial_present) return;
#endif
    for (u32 n = 0; n < 1000000; n++) {
        if (in8(COM1 + 5) & 0x20) {
            out8(COM1, byte);
            return;
        }
        cpu_relax();
    }
#ifdef GREENFIELD_UEFI
    if (efi_booted) { serial_present = false; return; }
#endif
    stop(0x11);
}

static u64 elapsed_ns(u64 ticks) {
    return (u64)(((__uint128_t)ticks * uptime_scale) >> 32);
}

void console_output(u8 byte) {
#ifdef GREENFIELD_UEFI
    framebuffer_byte(byte);
#endif
    if (byte == '\n') serial_byte('\r');
    serial_byte(byte);
}

/* Keep the current line separate from the 64 completed lines. */
static void log_byte(u8 byte) {
    if (!__atomic_test_and_set(&log_lock, __ATOMIC_ACQUIRE)) {
        KernelLogLine *line = &log_lines[log_next];
        if (!log_len) line->ticks = boot_tsc() - boot_tsc_start;
        if (byte == '\n') {
            line->text[log_len] = 0;
            log_next = (log_next + 1) % LOG_SLOTS;
            if (log_count < LOG_SLOTS - 1) log_count++;
            log_len = 0;
        } else if (log_len + 1 < sizeof line->text) line->text[log_len++] = (char)byte;
        __atomic_clear(&log_lock, __ATOMIC_RELEASE);
    }
}

void console_byte(u8 byte) {
    log_byte(byte);
    console_output(byte);
}

void serial_text(const char *text) {
    while (*text) console_byte((u8)*text++);
}

void console_hex(u64 value, u32 width) {
    static const char digits[] = "0123456789abcdef";
    while (width) console_byte((u8)digits[(value >> (--width * 4)) & 15u]);
}

#ifdef BOOT_TIMING
u64 boot_entry_tsc;
static u64 boot_stamp[BOOT_PHASES];
#ifdef GREENFIELD_UEFI
static u64 boot_uefi_stamp[BOOT_UEFI_PHASES];

void boot_uefi_mark(BootUefiPhase phase) { boot_uefi_stamp[phase] = boot_stamp_now(); }

void boot_uefi_add(BootUefiPhase phase, u64 started) {
    boot_uefi_stamp[phase] += boot_stamp_now() - started;
}
#endif

void boot_mark(BootPhase phase) {
    u32 lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    boot_stamp[phase] = ((u64)hi << 32) | lo;
}

static void boot_hex(u64 value) {
    static const char digits[] = "0123456789abcdef";
    for (u32 shift = 64; shift;) {
        shift -= 4;
        serial_byte((u8)digits[(value >> shift) & 15]);
    }
}

static void boot_emit_timings(void) {
    serial_text("\nboot-timing: ");
    boot_hex(boot_entry_tsc);
    for (u32 i = 0; i < BOOT_PHASES; i++) {
        serial_byte(' ');
        boot_hex(boot_stamp[i]);
    }
    console_byte('\n');
#ifdef GREENFIELD_UEFI
    if (efi_booted) {
        serial_text("boot-uefi:");
        for (u32 i = 0; i < BOOT_UEFI_PHASES; i++) {
            serial_byte(' ');
            boot_hex(boot_uefi_stamp[i]);
        }
        console_byte('\n');
    }
#endif
}
#endif

void boot_ready(void) {
    static bool first_prompt;
    if (first_prompt) return;
    first_prompt = true;
    boot_mark(BOOT_PROMPT_READY);
#ifdef GREENFIELD_UEFI
    if (efi_booted)
        for (const char *s = "kernel: first shell prompt ready\n"; *s; s++) log_byte((u8)*s);
#endif
#ifdef BOOT_TIMING
    boot_emit_timings();
#endif
}

static int console_input_byte(void) {
#ifdef GREENFIELD_UEFI
    int byte = xhci_keyboard_read();
    if (byte >= 0) return byte;
    if (byte == -2) serial_text("kernel: USB keyboard transfer failed\n");
    if (efi_booted && !serial_present) return -1;
#endif
    return (in8(COM1 + 5) & 1) ? in8(COM1) : -1;
}

static int console_next_input(void) {
    static bool skip_lf;
    for (;;) {
        int byte = console_input_byte();
        if (byte < 0) return byte;
        bool skip = skip_lf && byte == '\n';
        skip_lf = byte == '\r';
        if (!skip) return skip_lf ? '\n' : byte;
    }
}

static u8 typeahead[256], typeahead_read, typeahead_write;
static bool typeahead_full;

int console_read_ready(void) {
    typeahead_full = false;
    if (typeahead_read != typeahead_write) return typeahead[typeahead_read++];
    return console_next_input();
}

bool console_take_interrupt(void) {
    for (u32 i = 0; i < 8; i++) {
        int byte = console_next_input();
        if (byte < 0) break;
        if (byte == 3) return true;
        if ((u8)(typeahead_write + 1) != typeahead_read) typeahead[typeahead_write++] = (u8)byte;
        else if (!typeahead_full) {
            typeahead_full = true;
            serial_text("kernel: console typeahead full; dropping input other than Ctrl+C\n");
        }
    }
    return false;
}

void console_irq(bool enable) {
#ifdef GREENFIELD_UEFI
    if (efi_booted && !serial_present) return;
#endif
    out8(COM1 + 1, enable ? 1 : 0);
}

_Noreturn void panic(const char *message) {
    serial_text("kernel: ");
    serial_text(message);
    serial_text("\n");
    stop(0x11);
}

static void save_pci(const PciDevice *dev) {
    if (rtl8168_matches(dev)) {
        if (rtl8168_pci.vendor) rtl8168_ambiguous = true;
        else rtl8168_pci = *dev;
    }
    if (pci_count == sizeof pci_inventory / sizeof pci_inventory[0]) {
        pci_truncated = true;
        return;
    }
    pci_inventory[pci_count++] = (BootPciInfo){
        .class_code = dev->class_code, .vendor = dev->vendor, .device = dev->device,
        .bus = dev->bus, .slot = dev->slot, .function = dev->function, .revision = dev->revision,
    };
}

static void scan_pci(void) {
    if (!pci_scanned) {
        const PciEcam legacy = {.last_bus = 255};
        pci_enumerate(0, &legacy, save_pci);
        pci_scanned = true;
    }
}

static u8 pci_driver(const BootPciInfo *dev) {
#ifdef UEFI_RTL8168_NET
    if (rtl8168_active() && dev->bus == rtl8168_pci.bus && dev->slot == rtl8168_pci.slot &&
        dev->function == rtl8168_pci.function) return BOOT_PCI_RTL8168;
#endif
#ifdef GREENFIELD_UEFI
    BootUsbInfo keyboard;
    if (uefi_usb_info(&keyboard) && dev->bus == keyboard.bus && dev->slot == keyboard.slot &&
        dev->function == keyboard.function) return BOOT_PCI_XHCI;
#endif
    if (!dev->bus && !dev->function) {
        if (dev->slot == virtio_net_slot()) return BOOT_PCI_VIRTIO_NET;
#if defined(GREENFIELD_GND) || defined(GREENFIELD_DOCS_TLS)
        if (dev->slot == virtio_blk_slot()) return BOOT_PCI_VIRTIO_BLOCK;
#endif
    }
    return BOOT_PCI_UNCLAIMED;
}

void console_decimal(u32 value) {
    u8 digits[10];
    usize n = 0;
    do { digits[n++] = (u8)('0' + value % 10); } while (value /= 10);
    while (n) console_byte(digits[--n]);
}

#ifdef GREENFIELD_UEFI
static void uefi_framebuffer_rebind(volatile u32 *pixels, usize count) {
    u8 *cells = vm_reserve_low_pages((count + PAGE - 1) / PAGE);
    if (!cells) {
        framebuffer_rebind(pixels);
        serial_text("kernel: no low memory for GOP scroll cache\n");
        return;
    }
    /* Seed the text cache from the boot transcript without touching GOP memory. */
    framebuffer_rebind(0);
    framebuffer_shadow(cells);
    usize first = (log_next + LOG_SLOTS - log_count) % LOG_SLOTS;
    for (usize i = 0; i < log_count; i++) {
        const char *line = log_lines[(first + i) % LOG_SLOTS].text;
        while (*line) framebuffer_byte((u8)*line++);
        framebuffer_byte('\n');
    }
    for (usize i = 0; i < log_len; i++) framebuffer_byte((u8)log_lines[log_next].text[i]);
    framebuffer_rebind(pixels);
}

#endif

static u64 pit_tsc_sample(u32 count) {
    u8 state = in8(0x61);
    out8(0x61, (u8)(state & ~3u));
    out8(0x43, 0xb0);
    out8(0x42, (u8)count);
    out8(0x42, (u8)(count >> 8));
    u64 start = boot_tsc(), elapsed = 0;
    out8(0x61, (u8)((state & ~2u) | 1u));
    while (!(in8(0x61) & 0x20)) {
        if (boot_tsc() - start >= 500000000) break;
        cpu_relax();
    }
    if (in8(0x61) & 0x20) elapsed = boot_tsc() - start;
    out8(0x61, state);
    return elapsed * PIT_HZ / count;
}

static u64 measure_clock(u64 minimum, u32 count, u32 spread_divisor) {
    u64 a = pit_tsc_sample(count), b = pit_tsc_sample(count), c = pit_tsc_sample(count);
    if (a < minimum || a > 20000000000ull || b < minimum || b > 20000000000ull ||
        c < minimum || c > 20000000000ull) return 0;
    u64 low = min_size(a, min_size(b, c)), high = max_size(a, max_size(b, c));
    u64 hz = a + b + c - low - high;
    return high - low > hz / spread_divisor ? 0 : hz;
}

static u64 measure_boot_clock(u64 minimum) {
    boot_mark(BOOT_CLOCK_START);
    u64 hz = 0;
#ifdef GREENFIELD_FAST_BOOT
    if (qemu_platform()) hz = measure_clock(minimum, (PIT_HZ + 250) / 500, 100);
#endif
    if (!hz) hz = measure_clock(minimum, (PIT_HZ + 50) / 100, 20);
    boot_mark(BOOT_CLOCK_READY);
    return hz;
}

#ifdef GREENFIELD_UEFI
static void uefi_clock_init(void) {
    if (!efi_qemu) {
        u32 leaf = 0x80000000u, flags;
        __asm__ volatile("cpuid" : "+a"(leaf) :: "rbx", "rcx", "rdx");
        if (leaf < 0x80000007u) panic("invariant TSC is required");
        leaf = 0x80000007u;
        __asm__ volatile("cpuid" : "+a"(leaf), "=d"(flags) :: "rbx", "rcx");
        if (!(flags & (1u << 8))) panic("invariant TSC is required");
    }
    u64 hz = measure_boot_clock(100000000);
    if (!hz) panic("TSC calibration against PIT failed or was unstable");
    uptime_scale = clock_scale = (1000000000ull * BOOT_CLOCK_UNIT) / hz;
    serial_text("kernel: TSC calibrated to ");
    console_decimal((u32)(hz / 1000));
    serial_text(" kHz using PIT\n");
}


#endif

static Gate interrupt_gate(void (*entry)(void), u8 ist) {
    u64 address = (u64)entry;
    return (Gate){.low = (u16)address, .selector = 8, .ist = ist, .attr = 0x8e,
                  .mid = (u16)(address >> 16), .high = (u32)(address >> 32)};
}

static void traps_init(Cpu *cpu) {
    for (usize i = 0; i < 5; i++) cpu->gdt[i] = boot_gdt[i];
    cpu->tss.rsp[0] = cpu->syscall_stack;
    cpu->tss.ist[0] = cpu->trap_stack;
    cpu->tss.iomap = sizeof cpu->tss;
    u64 base = (u64)&cpu->tss;
    cpu->gdt[5] = (sizeof cpu->tss - 1) | ((base & 0xffffff) << 16) |
                 (0x89ull << 40) | ((base & 0xff000000) << 32);
    cpu->gdt[6] = base >> 32;
    struct __attribute__((packed)) { u16 limit; u64 base; } gdtr = {
        .limit = sizeof cpu->gdt - 1, .base = (u64)cpu->gdt
    };
    __asm__ volatile("lgdt %0" :: "m"(gdtr) : "memory");
    __asm__ volatile("ltr %0" :: "r"((u16)0x28) : "memory");

    for (u32 i = 0; i < 32; i++) cpu->idt[i] = interrupt_gate(trap_entries[i], 1);
    cpu->idt[32] = interrupt_gate(pit_entry, 0);
#ifdef UEFI_RTL8168_MSI
    cpu->idt[RTL8168_VECTOR] = interrupt_gate(rtl8168_entry, 0);
#endif
    cpu->idt[36] = interrupt_gate(serial_entry, 0);
    cpu->idt[39] = interrupt_gate(pic_spurious_entry, 0);
    cpu->idt[41] = interrupt_gate(net_irq_9, 0);
    cpu->idt[42] = interrupt_gate(net_irq_10, 0);
    cpu->idt[43] = interrupt_gate(net_irq_11, 0);
    cpu->idt[44] = interrupt_gate(net_irq_12, 0);
    cpu->idt[WORK_VECTOR] = interrupt_gate(ap_work_entry, 0);
    cpu->idt[DISPATCH_VECTOR] = interrupt_gate(dispatch_entry, 0);
    cpu->idt[QUANTUM_VECTOR] = interrupt_gate(quantum_entry, 0);
#ifdef GREENFIELD_UEFI
    cpu->idt[XHCI_VECTOR] = interrupt_gate(xhci_entry, 0);
#endif
    cpu->idt[LAPIC_SPURIOUS] = interrupt_gate(pic_spurious_entry, 0);
    struct __attribute__((packed)) { u16 limit; u64 base; } idtr = {
        .limit = sizeof cpu->idt - 1, .base = (u64)cpu->idt
    };
    __asm__ volatile("lidt %0" :: "m"(idtr) : "memory");
}

static void pic_init(void) {
    out8(0x20, 0x11); out8(0xa0, 0x11);
    out8(0x21, 0x20); out8(0xa1, 0x28);
    out8(0x21, 4);    out8(0xa1, 2);
    out8(0x21, 1);    out8(0xa1, 1);
    out8(0x21, 0xff); out8(0xa1, 0xff);
}

static void wrmsr(u32 reg, u64 value) {
    __asm__ volatile("wrmsr" :: "c"(reg), "a"((u32)value), "d"((u32)(value >> 32)) : "memory");
}

static u64 rdmsr(u32 reg) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(reg));
    return (u64)hi << 32 | lo;
}

static void cpuid(u32 leaf, u32 subleaf, u32 *a, u32 *b, u32 *c) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c) : "a"(leaf), "c"(subleaf) : "rdx");
}

static void enable_smep(void) {
    u32 max, a, b, c;
    cpuid(0, 0, &max, &b, &c);
    if (max < 7) return;
    cpuid(7, 0, &a, &b, &c);
    if (b & (1u << 7)) {
        u64 cr4;
        __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
        __asm__ volatile("mov %0,%%cr4" :: "r"(cr4 | (1ull << 20)) : "memory");
    }
}

static void cpu_init(Cpu *cpu) {
#ifdef GREENFIELD_DOCS_AES
    u32 a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    const u32 crypto = (1u << 25) | (1u << 9) | (1u << 1);
    if ((c & crypto) != crypto ||
        (d & ((1u << 24) | (1u << 26))) != ((1u << 24) | (1u << 26)))
        panic("Docs AES build requires AES-NI, PCLMULQDQ, SSSE3, SSE2 and FXSAVE");
    u64 cr0, cr4;
    __asm__ volatile("mov %%cr0,%0; mov %%cr4,%1" : "=r"(cr0), "=r"(cr4));
    cr0 = (cr0 & ~12ull) | 2;
    cr4 |= 0x600;
    __asm__ volatile("mov %0,%%cr0; mov %1,%%cr4" :: "r"(cr0), "r"(cr4) : "memory");
#endif
    cpu->self = cpu;
    traps_init(cpu);
    enable_smep();
    wrmsr(0xc0000101, (u64)cpu); /* GS base in kernel mode. */
    wrmsr(0xc0000102, 0);       /* GS base in user mode. */
    wrmsr(0xc0000081, 8ull << 32);
    wrmsr(0xc0000082, (u64)syscall_entry);
    wrmsr(0xc0000084, 0x44700);  /* Clear AC, NT, DF, IF and TF on entry. */
    /* The entry code has enabled long mode and NX. Preserve firmware EFER bits. */
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1);
}

static u32 qemu_cpu_count(void) {
    out16(0x510, 0);
    if (in8(0x511) != 'Q' || in8(0x511) != 'E' || in8(0x511) != 'M' || in8(0x511) != 'U')
        return 1;
    out16(0x510, 5); /* FW_CFG_NB_CPUS */
    u32 count = in8(0x511);
    return count | (u32)in8(0x511) << 8;
}

static u32 lapic_id(void) {
    return *lapic_reg(0x20) >> 24;
}

static u32 smt_width(u32 *shift) {
    u32 max, a, b, c;
    cpuid(0, 0, &max, &b, &c);
    for (u32 leaf = 0x1f; ; leaf = 0x0b) {
        if (max >= leaf) {
            cpuid(leaf, 0, &a, &b, &c);
            if ((c >> 8 & 255u) == 1 && (b & 65535u)) {
                *shift = a & 31u;
                return b & 65535u;
            }
        }
        if (leaf == 0x0b) break;
    }
    cpuid(0x80000000u, 0, &max, &b, &c);
    if (max >= 0x8000001eu) {
        cpuid(0x80000001u, 0, &a, &b, &c);
        if (c & (1u << 22)) {
            cpuid(0x8000001eu, 0, &a, &b, &c);
            u32 threads = (b >> 8 & 255u) + 1;
            *shift = threads == 1 ? 0 : 32u - (u32)__builtin_clz(threads - 1);
            return threads;
        }
    }
    return 0;
}

static void cpu_info(BootCpuInfo *out) {
    BootCpuInfo info;
    void *bytes = &info;
    usize size = sizeof info;
    __asm__ volatile("rep stosb" : "+D"(bytes), "+c"(size) : "a"(0u) : "memory");
    info.online = 1 + secondary_count;
    info.cores = secondary_count ? 0 : 1;
#ifdef GREENFIELD_UEFI
    info.firmware = uefi_devices.cpus;
#endif
    info.apic_ids[0] = boot_cpu.apic_id;
    for (u32 i = 0; i < secondary_count; i++) {
        info.apic_ids[i + 1] = ap_cpus[i].apic_id;
        info.ap_busy_ticks[i + 1] = load_relaxed(&ap_cpus[i].ap_busy_ticks);
        info.ap_clock_errors[i + 1] = load_relaxed(&ap_cpus[i].ap_clock_errors);
    }
    u32 shift = 0;
    info.threads_per_core = smt_width(&shift);
    if (info.threads_per_core) {
        info.cores = 0;
        for (u32 i = 0; i < info.online; i++) {
            u32 core = info.apic_ids[i] >> shift, j = 0;
            while (j < i && (info.apic_ids[j] >> shift) != core) j++;
            if (j == i) info.cores++;
        }
    }
    *out = info;
}

static void lapic_enable(void) {
    u64 base = rdmsr(0x1b);
    if (base & (1u << 10)) panic("x2APIC mode is not supported; xAPIC firmware mode is required");
    if ((base & PTE_ADDR) != LAPIC_BASE) panic("unsupported local APIC MMIO base");
    if (!(base & (1u << 11))) wrmsr(0x1b, base | (1u << 11));
    *lapic_reg(0x80) = 0;
    *lapic_reg(0xf0) = (1u << 8) | LAPIC_SPURIOUS;
}

static u64 ap_clock_ns(void) {
    return boot_clock_ns(uptime_scale ? uptime_scale : clock_scale);
}

static bool wait_cpu(const u32 *value, u32 expected, u64 timeout) {
    u64 start = ap_clock_ns();
    do {
        if (load_acquire(value) == expected) return true;
        cpu_relax();
    } while (ap_clock_ns() - start < timeout);
    return false;
}

static void lapic_wait_delivery(void) {
    u64 start = clock_ns();
    while (*lapic_reg(0x300) & (1u << 12)) {
        if (clock_ns() - start >= 500000000) panic("xAPIC delivery timeout");
        cpu_relax();
    }
}

static void lapic_send(u32 id, u32 command) {
    lapic_wait_delivery();
    *lapic_reg(0x310) = id << 24;
    *lapic_reg(0x300) = command;
}

static void ap_wait_since(u64 start, u64 delay) {
    while (ap_clock_ns() - start < delay) cpu_relax();
}

static void ap_delay(u64 delay) { ap_wait_since(ap_clock_ns(), delay); }

_Noreturn void ap_idle(Cpu *cpu) {
    Dispatch *work = &cpu->dispatch;
    if (load_relaxed(&work->state) == DISPATCH_RUNNING) {
        store_release(&work->state, DISPATCH_DONE);
        lapic_send(boot_cpu.apic_id, DISPATCH_VECTOR);
    }

    u32 done = load_relaxed(&cpu->completed);
    for (;;) {
        if (load_acquire(&work->state) == DISPATCH_QUEUED) {
            store_release(&work->state, DISPATCH_RUNNING);
            if (work->space->query_worker) query_watchdog(true);
            start_program(cpu, work->space);
        }
        u32 received = load_acquire(&cpu->work_ipis);
        if (done != received) {
            u32 request = load_acquire(&cpu->request);
            if (request != received || request != done + 1) panic("unexpected CPU work notification");
            cpu->result = cpu->input ^ ((u64)lapic_id() << 32);
            done = request;
            store_release(&cpu->completed, done);
        }
        interrupt_wait();
    }
}

_Noreturn void ap_main(Cpu *cpu) {
    cpu_init(cpu);
    lapic_enable();
    *lapic_reg(0x350) = 1u << 16;
    *lapic_reg(0x360) = 1u << 16;
    Cpu *self;
    usize sp;
    __asm__ volatile("mov %%gs:%c2, %0; mov %%rsp, %1"
                     : "=r"(self), "=r"(sp) : "i"(CPU_SELF));
    if (self != cpu || lapic_id() != cpu->apic_id ||
        sp < cpu->syscall_stack - AP_STACK_SIZE || sp >= cpu->syscall_stack)
        panic("secondary CPU identity or stack mismatch");
    /* No further references to the trampoline after switching stacks and GDT. */
    __asm__ volatile("invlpg (%0)" :: "r"(ap_trampoline) : "memory");
    store_release(&cpu->online, 1);
    ap_idle(cpu);
}

static void relocate_trampoline(usize base, const u8 *field) {
    u32 offset = (u32)field[0] | (u32)field[1] << 8 | (u32)field[2] << 16 | (u32)field[3] << 24;
    u8 *out = (u8 *)(base + ((usize)field - (usize)ap_trampoline_start));
    u32 addr = (u32)base + offset;
    for (u32 i = 0; i < 4; i++) out[i] = (u8)(addr >> (8 * i));
}

static bool smp_start(void (*during_init_wait)(void)) {
    bool overlapped = false;
    u32 targets[BOOT_MAX_CPUS - 1], count = 0;
    vm_set_kernel_pdpt_slot(3, (u64)lapic_pd | PTE_PRESENT | PTE_WRITE);
    lapic_pd[(LAPIC_BASE >> 21) & 511] = (u64)lapic_pt | PTE_PRESENT | PTE_WRITE;
    lapic_pt[(LAPIC_BASE >> 12) & 511] = LAPIC_BASE | PTE_PRESENT | PTE_WRITE | PTE_NX | PTE_UNCACHED;
    vm_activate_kernel();
    lapic_enable();
    boot_cpu.apic_id = lapic_id();
    *lapic_reg(0x320) = QUANTUM_VECTOR; /* One-shot, divide by one. */
    *lapic_reg(0x3e0) = 0x0b;
    *lapic_reg(0x380) = 0;

#ifdef GREENFIELD_UEFI
    if (efi_booted) {
        u32 firmware_count = uefi_devices.cpus;
        bool found_bsp = false;
        for (u32 i = 0; i < min_size(firmware_count, BOOT_MAX_CPUS); i++) {
            u32 id = uefi_devices.apic_ids[i];
            if (id == boot_cpu.apic_id) found_bsp = true;
            else if (id < XAPIC_BROADCAST && count < BOOT_MAX_CPUS - 1) targets[count++] = id;
        }
        if (!found_bsp) {
            serial_text("kernel: SMP unavailable: boot APIC ID missing from MADT\n");
            return false;
        }
        if (count + 1 < firmware_count)
            serial_text("kernel: some firmware CPUs exceed the Greenfield xAPIC or CPU limit\n");
    } else
#endif
    {
        u32 firmware_count = qemu_cpu_count();
        if (!firmware_count || firmware_count > BOOT_MAX_CPUS ||
            (firmware_count > 1 && boot_cpu.apic_id >= firmware_count))
            panic("unsupported Multiboot CPU topology");
        for (u32 id = 0; firmware_count > 1 && id < firmware_count; id++)
            if (id != boot_cpu.apic_id) targets[count++] = id;
        if (vm_trampoline_usable()) ap_trampoline = MB_AP_TRAMPOLINE;
    }
    if (!count) return false;
    if (!ap_trampoline) {
        serial_text("kernel: SMP unavailable: no reserved low-memory trampoline page\n");
        return false;
    }

    usize size = (usize)ap_trampoline_end - (usize)ap_trampoline_start;
    if (!size || size > PAGE) panic("secondary CPU trampoline does not fit");
    vm_set_low_page(ap_trampoline, ap_trampoline | PTE_PRESENT | PTE_WRITE | PTE_NX);
    usize dest = ap_trampoline;
    const u8 *src = ap_trampoline_start;
    __asm__ volatile("rep movsb" : "+D"(dest), "+S"(src), "+c"(size) :: "memory");
    relocate_trampoline(ap_trampoline, ap_pm_target);
    relocate_trampoline(ap_trampoline, ap_lm_target);
    relocate_trampoline(ap_trampoline, ap_gdt_base);
    vm_set_low_page(ap_trampoline, ap_trampoline | PTE_PRESENT);
    vm_activate_kernel();
    ap_boot_cr3 = (u32)vm_kernel_root();
    u32 prepared = 0;
    for (u32 i = 0; i < count; i++) {
        Cpu *cpu = &ap_cpus[i];
        if (!vm_ap_stack(i, &cpu->syscall_stack, &cpu->trap_stack)) {
            serial_text("kernel: SMP stopped adding CPUs: out of memory for AP stacks\n");
            break;
        }
        cpu->id = i + 1;
        cpu->apic_id = targets[i];
        prepared++;
    }
#ifdef GREENFIELD_FAST_BOOT
    if (prepared) {
        /* Share the INIT wait, but keep the trampoline handoff serial. */
        for (u32 i = 0; i < prepared; i++) lapic_send(targets[i], 0xc500);
        lapic_wait_delivery();
        u64 started = ap_clock_ns();
        if (during_init_wait) {
            during_init_wait();
            overlapped = true;
        }
        ap_wait_since(started, 10000000);
    }
#else
    (void)during_init_wait;
#endif
    for (u32 i = 0; i < prepared; i++) {
        Cpu *cpu = &ap_cpus[i];
        u32 id = cpu->apic_id;
        ap_boot_cpu = cpu;
        ap_boot_stack = cpu->syscall_stack;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#ifndef GREENFIELD_FAST_BOOT
        lapic_send(id, 0xc500); /* INIT level assert, then deassert. */
        ap_delay(10000000);
#endif
        lapic_send(id, 0x8500);
        ap_delay(200000);
        u32 sipi = 0x4600 | (u32)(ap_trampoline / PAGE);
        lapic_send(id, sipi);
        if (!wait_cpu(&cpu->online, 1, 200000)) {
            lapic_send(id, sipi);
            if (!wait_cpu(&cpu->online, 1, 500000000)) {
                serial_text("kernel: startup timeout for APIC ID ");
                console_decimal(id);
                console_byte('\n');
                panic("secondary CPU startup timeout");
            }
        }
        secondary_count++;
    }

    for (u32 round = 1; round <= 2; round++) {
        for (u32 i = 0; i < secondary_count; i++) {
            Cpu *cpu = &ap_cpus[i];
            cpu->input = round * 101u + cpu->id;
            store_release(&cpu->request, round);
            lapic_send(cpu->apic_id, WORK_VECTOR);
        }
        for (u32 i = 0; i < secondary_count; i++) {
            Cpu *cpu = &ap_cpus[i];
            if (!wait_cpu(&cpu->completed, round, 500000000) ||
                cpu->result != (round * 101ull + cpu->id) + ((u64)cpu->apic_id << 32))
                panic("secondary CPU work check failed");
        }
    }
    vm_set_low_page(ap_trampoline, 0);
    __asm__ volatile("invlpg (%0)" :: "r"(ap_trampoline) : "memory");
    if (secondary_count) {
        serial_text("kernel: SMP verified ");
        console_decimal(secondary_count + 1);
        serial_text(" CPUs\n");
    }
    return overlapped;
}

Cpu *idle_secondary(void) {
    for (u32 n = 0; n < secondary_count; n++) {
        Cpu *target = &ap_cpus[next_secondary];
        next_secondary = (next_secondary + 1) % secondary_count;
        if (load_acquire(&target->dispatch.state) == DISPATCH_IDLE) return target;
    }
    return 0;
}

Cpu *query_cpu(u32 slot) {
    if (slot >= secondary_count) return 0;
    Cpu *cpu = &ap_cpus[slot];
    return load_acquire(&cpu->dispatch.state) == DISPATCH_IDLE ? cpu : 0;
}

void dispatch_to(Cpu *target, Space *child) {
    Dispatch *work = &target->dispatch;
    if (load_relaxed(&work->state) != DISPATCH_IDLE) panic("secondary CPU already scheduled");

    work->space = child;
    work->result = 0;
    work->result_size = 0;
    store_release(&work->state, DISPATCH_QUEUED);
    lapic_send(target->apic_id, DISPATCH_VECTOR);
}

u32 join_secondary(Cpu *target) {
    Dispatch *work = &target->dispatch;
    while (load_acquire(&work->state) != DISPATCH_DONE) interrupt_wait();
    u32 status = work->status;
    work->space->ap_ticks += work->run_ticks;
    work->space = 0;
    store_release(&work->state, DISPATCH_IDLE);
    return status;
}

_Noreturn void exit_secondary(Cpu *cpu, u32 status) {
    if (load_relaxed(&cpu->dispatch.state) != DISPATCH_RUNNING ||
        cpu->dispatch.space != cpu->current) panic("secondary CPU exited without a job");
    u64 end = boot_tsc();
    u64 ticks = 0;
    if (end >= cpu->ap_run_started) ticks = end - cpu->ap_run_started;
    else __atomic_store_n(&cpu->ap_clock_errors, load_relaxed(&cpu->ap_clock_errors) + 1, __ATOMIC_RELAXED);
    cpu->dispatch.run_ticks = ticks;
    __atomic_store_n(&cpu->ap_busy_ticks, load_relaxed(&cpu->ap_busy_ticks) + ticks, __ATOMIC_RELAXED);
    if (cpu->current->query_worker) query_watchdog(false);
    // Detach and flush locally before the parent is allowed to free these pages.
    leave_space(cpu);
    cpu->dispatch.status = status;
    ap_resume(cpu);
}

_Noreturn void kernel_trap(const TrapFrame *frame) {
    u64 address = 0;
    if (frame->vector == 14) __asm__ volatile("mov %%cr2, %0" : "=r"(address));
    serial_text("kernel: exception 0x");
    console_hex(frame->vector, 2);
    serial_text(" at RIP=0x");
    console_hex(frame->ip, 16);
    serial_text(" error=0x");
    console_hex(frame->error, 16);
    if (frame->vector == 14) {
        serial_text("\nkernel: page fault address 0x");
        console_hex(address, 16);
    }
    console_byte('\n');
    stop(0x11);
}

SysFrame *kernel_user_fault(const TrapFrame *frame, Cpu *cpu) {
    u32 vector = (u32)frame->vector;
    switch (vector) {
    case 0: case 1: case 3: case 4: case 5: case 6: case 7:
    case 10: case 11: case 12: case 13: case 14: case 16: case 17:
    case 19: case 21:
        if (cpu->current) return process_exit_status(cpu, BOOT_FAULT_BASE + vector);
        break;
    }
    kernel_trap(frame);
}

SysFrame *kernel_call(usize arg, usize len, SysFrame *frame, Cpu *cpu) {
    Space *current = cpu->current;
    if (frame->rax == BOOT_SCHED_SAMPLE) return scheduler_sample(cpu, frame, arg, len);
    if (current->query_worker) {
        if (frame->rax == BOOT_QUERY_DONE && (!len ||
            (len <= BOOT_QUERY_OUTPUT_MAX && user_range(&current->vm, arg, len, false))))
            query_worker_done(cpu, arg, len);
        if (frame->rax != BOOT_EXIT && frame->rax != BOOT_CPU_ID) {
            frame->rax = (u64)BOOT_INVALID;
            return frame;
        }
    }
    if (!scheduler_allows_call(cpu, frame->rax)) {
        frame->rax = (u64)BOOT_INVALID;
        return frame;
    }
    switch (frame->rax) {
    case BOOT_ERROR:
    case BOOT_WRITE: {
        if (len <= 256 && user_range(&current->vm, arg, len, false)) {
            const u8 *bytes = (const u8 *)arg;
#ifdef GREENFIELD_SSH
            if (current->capture_output) {
                process_capture_write(bytes, len);
                frame->rax = len;
            } else
#endif
            if (frame->rax == BOOT_WRITE && current->output)
                frame->rax = (u64)ram_write(current->output, bytes, len);
            else {
                for (usize i = 0; i < len; i++) console_output(bytes[i]);
                frame->rax = len;
            }
            return frame;
        }
        break;
    }
    case BOOT_READ:
    case BOOT_START:
    case BOOT_JOB:
    case BOOT_NET_IDLE:
    case BOOT_QUERY_WAIT:
    case BOOT_PROCESSES:
    case BOOT_SLEEP:
        return scheduler_call(cpu, frame, arg, len);
    case BOOT_QUERY_OPEN:
    case BOOT_QUERY_SUBMIT:
    case BOOT_QUERY_COLLECT:
    case BOOT_QUERY_CLOSE:
        frame->rax = (u64)query_call(current, frame->rax, arg, len);
        return frame;
#if defined(GREENFIELD_GND) || defined(GREENFIELD_DOCS_TLS)
    case BOOT_BLOCK_SIZE:
        if (!current->may_block || arg || len) break;
        frame->rax = (u64)virtio_blk_size();
        return frame;
    case BOOT_BLOCK_READ: {
        if (!current->may_block || len != sizeof(BootBlockRead) || arg % _Alignof(BootBlockRead) ||
            !user_range(&current->vm, arg, len, false)) break;
        BootBlockRead req = *(const BootBlockRead *)arg;
        if (!req.size || req.size > BOOT_BLOCK_MAX ||
            !user_range(&current->vm, (usize)req.buffer, req.size, true)) break;
        frame->rax = (u64)virtio_blk_read(req.offset, req.buffer, req.size);
        return frame;
    }
#endif
    case BOOT_RUN:
#ifdef GREENFIELD_SSH
    case BOOT_RUN_CAPTURE:
#endif
    case BOOT_EXIT:
    case BOOT_SHUTDOWN:
    case BOOT_REBOOT:
        return process_call(cpu, frame, arg, len);
    case BOOT_VM_RESERVE:
        if (arg) break;
        frame->rax = (u64)vm_reserve_range(&current->vm, len);
        return frame;
    case BOOT_VM_COMMIT:
    case BOOT_VM_DECOMMIT:
    case BOOT_VM_RELEASE:
        frame->rax = (u64)vm_change(&current->vm, current->may_net, frame->rax, arg, len);
        return frame;
    case BOOT_NET_OPEN:
    case BOOT_NET_CONFIG:
    case BOOT_NET_SET_CONFIG:
    case BOOT_NET_BIND:
    case BOOT_NET_READ:
    case BOOT_NET_WRITE:
    case BOOT_NET_BATCH:
    case BOOT_NET_TX_PENDING:
    case BOOT_NET_STATS:
    case BOOT_NET_TRAFFIC:
        frame->rax = (u64)net_call(current, frame->rax, arg, len);
        return frame;
    case BOOT_FILE_LIST:
        if (!user_range(&current->vm, arg, BOOT_WORD, true)) break;
        frame->rax = (u64)ram_list(len, (char *)arg);
        return frame;
    case BOOT_FILE_READ:
        if (len != sizeof(BootFile) || !user_range(&current->vm, arg, len, true)) break;
        frame->rax = (u64)ram_read((BootFile *)arg);
        return frame;
    case BOOT_FILE_STORE:
        if (len > BOOT_FILE_MAX || !user_range(&current->vm, arg, sizeof(BootFile), false)) break;
        frame->rax = (u64)ram_store((const BootFile *)arg, len);
        return frame;
    case BOOT_FILE_TOUCH:
    case BOOT_FILE_REMOVE:
        if (len != BOOT_WORD || !user_range(&current->vm, arg, len, false)) break;
        frame->rax = (u64)(frame->rax == BOOT_FILE_TOUCH ? ram_open((const char *)arg, false)
                                                        : ram_remove((const char *)arg));
        return frame;
    case BOOT_CPU_ID:
        if (arg || len) break;
        frame->rax = cpu->id;
        return frame;
    case BOOT_CLOCK_SCALE:
        if (arg || len) break;
        frame->rax = clock_scale;
        return frame;
    case BOOT_UPTIME:
        if (cpu != &boot_cpu || !uptime_scale || arg || len) break;
        frame->rax = elapsed_ns(boot_tsc() - boot_tsc_start) / 1000000;
        return frame;
    case BOOT_CONSOLE_CLEAR:
        if (cpu != &boot_cpu || !cpu->chain || cpu->chain->depth != 1 ||
            scheduler_is_job(cpu) || arg || len) break;
#ifdef GREENFIELD_UEFI
        framebuffer_clear();
#endif
        for (const char *s = "\033[2J\033[H"; *s; s++) serial_byte((u8)*s);
        frame->rax = 0;
        return frame;
    case BOOT_LOG_READ:
        if (cpu != &boot_cpu || arg % _Alignof(BootLog) ||
            !user_range(&current->vm, arg, sizeof(BootLog), true)) break;
#ifdef UEFI_AMDVI
        if (!len) amdvi_report_events();
#endif
        if (__atomic_test_and_set(&log_lock, __ATOMIC_ACQUIRE)) break;
        frame->rax = 0;
        if (len < log_count) {
            BootLog *out = (BootLog *)arg;
            const KernelLogLine *line = &log_lines[(log_next + LOG_SLOTS - log_count + len) % LOG_SLOTS];
            out->micros = uptime_scale ? elapsed_ns(line->ticks) / 1000 : (u64)-1;
            for (usize i = 0; i < sizeof out->text; i++)
                if (!(out->text[i] = line->text[i])) break;
            frame->rax = 1;
        }
        __atomic_clear(&log_lock, __ATOMIC_RELEASE);
        return frame;
    case BOOT_NET_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootNetInfo) || arg % _Alignof(BootNetInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        scan_pci();
        u32 state = BOOT_NET_ABSENT, driver = BOOT_PCI_UNCLAIMED;
#ifdef EMU_RTL8153_NET
        if (rtl8153_net_generation()) {
            bool active = rtl8153_net_refresh();
            *(BootNetInfo *)arg = net_info(!active ? BOOT_NET_INACTIVE : net_link() ? BOOT_NET_UP : BOOT_NET_DOWN,
                                          BOOT_PCI_RTL8153);
            frame->rax = 0;
            return frame;
        }
#endif
#ifdef UEFI_RTL8168_NET
        if (rtl8168_generation()) {
            state = rtl8168_active() ? (net_link() ? BOOT_NET_UP : BOOT_NET_DOWN) : BOOT_NET_INACTIVE;
            *(BootNetInfo *)arg = net_info(state, BOOT_PCI_RTL8168);
            frame->rax = 0;
            return frame;
        }
#endif
        for (usize i = 0; i < pci_count; i++) {
            const BootPciInfo *dev = &pci_inventory[i];
            if ((dev->class_code >> 16) != 2) continue;
            if (!dev->bus && !dev->function && dev->vendor == 0x1af4 && dev->device == 0x1000) {
                state = virtio_net_state();
                driver = BOOT_PCI_VIRTIO_NET;
                break;
            }
            state = BOOT_NET_UNSUPPORTED;
        }
        if (pci_truncated && state <= BOOT_NET_UNSUPPORTED) {
            frame->rax = (u64)BOOT_NO_SPACE;
            return frame;
        }
        *(BootNetInfo *)arg = net_info(state, driver);
        frame->rax = 0;
        return frame;
    }
    case BOOT_PCI_INFO:
        if (cpu != &boot_cpu || arg % _Alignof(BootPciInfo) ||
            !user_range(&current->vm, arg, sizeof(BootPciInfo), true)) break;
        scan_pci();
        if (len >= pci_count) frame->rax = pci_truncated ? (u64)BOOT_NO_SPACE : 0;
        else {
            BootPciInfo *out = (BootPciInfo *)arg;
            *out = pci_inventory[len];
            out->driver = pci_driver(out);
            frame->rax = 1;
        }
        return frame;
    case BOOT_USB_INFO:
        if (cpu != &boot_cpu || len != sizeof(BootUsbInfo) || arg % _Alignof(BootUsbInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        frame->rax = (u64)BOOT_NOT_FOUND;
#ifdef GREENFIELD_UEFI
        if (uefi_usb_info((BootUsbInfo *)arg)) frame->rax = 0;
#endif
        return frame;
    case BOOT_RTL8168_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootRtl8168Info) || arg % _Alignof(BootRtl8168Info) ||
            !user_range(&current->vm, arg, len, true)) break;
        scan_pci();
        if (!rtl8168_pci.vendor) frame->rax = (u64)BOOT_NOT_FOUND;
        else if (rtl8168_ambiguous) frame->rax = (u64)BOOT_NO_SPACE;
        else {
            BootRtl8168Info *info = (BootRtl8168Info *)arg;
            rtl8168_read_pci(&rtl8168_pci, info);
#ifdef GREENFIELD_UEFI
            if (efi_booted) uefi_rtl8168_read(info);
#endif
            frame->rax = 0;
        }
        return frame;
    }
    case BOOT_RTL8168_TEST: {
        if (cpu != &boot_cpu || !current->may_test_rtl8168) break;
        if ((arg || len) && (!arg || len != sizeof(BootRtl8168Load) || arg % _Alignof(BootRtl8168Load) ||
                            !user_range(&current->vm, arg, len, true))) break;
#ifdef UEFI_RTL8168_TEST
        BootRtl8168Load load = {0};
        frame->rax = (u64)(efi_booted && uptime_scale ? uefi_rtl8168_test(arg ? &load : 0) : BOOT_UNSUPPORTED);
        if (arg) *(BootRtl8168Load *)arg = load;
#else
        frame->rax = (u64)BOOT_UNSUPPORTED;
#endif
        return frame;
    }
    case BOOT_MEM_INFO:
        if (cpu != &boot_cpu || len != sizeof(BootMemInfo) || arg % _Alignof(BootMemInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        *(BootMemInfo *)arg = vm_memory_info();
        frame->rax = 0;
        return frame;
    case BOOT_CPU_INFO: {
        if (len != sizeof(BootCpuInfo) || arg % _Alignof(BootCpuInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        cpu_info((BootCpuInfo *)arg);
        frame->rax = 0;
        return frame;
    }
    default:
        break;
    }
    frame->rax = ~(u64)0;
    return frame;
}

#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
static void emu_usb_test(void) {
    static _Alignas(PAGE) u64 pdpt[512], pd[512], pt[512];
    static const PciDevice dev = {.slot = EMU_XHCI_PCI_SLOT};
    u64 bar;
    if (pci_read32(&dev, 0) != EMU_XHCI_PCI_ID || pci_read32(&dev, 8) >> 8 != 0x0c0330 ||
        !pci_assigned_memory_bar0(&dev, &bar) || bar != EMU_XHCI_BAR) {
        serial_text("kernel: virtual USB controller not found\n");
        return;
    }
    pdpt[0] = (u64)pd | PTE_WRITE | PTE_PRESENT;
    pd[0] = (u64)pt | PTE_WRITE | PTE_PRESENT;
    for (usize i = 0; i < EMU_XHCI_SIZE / PAGE; i++)
        pt[i] = (bar + i * PAGE) | PTE_PRESENT | PTE_WRITE | PTE_NX | PTE_UNCACHED;
    vm_set_kernel_slot(2, (u64)pdpt | PTE_WRITE | PTE_PRESENT);
    vm_activate_kernel();
    const char *failure = xhci_emu_test(&dev, (volatile void *)(2ull << 39), EMU_XHCI_SIZE);
    if (failure) {
        serial_text("kernel: virtual USB test failed: ");
        serial_text(failure);
        console_byte('\n');
    }
}
#endif

static _Noreturn void kernel_start(void) {
    boot_cpu.syscall_stack = (usize)__kernel_stack_top;
    boot_cpu.trap_stack = (usize)__trap_stack_top;
    boot_cpu.chain = &boot_chain;
#ifdef GREENFIELD_UEFI
    if (efi_booted) serial_text("kernel: initializing boot CPU and exceptions\n");
#endif
    cpu_init(&boot_cpu);
#ifdef UEFI_TRAP_TEST
    /* UEFI leaves the page at 4 KiB unmapped once the kernel owns CR3. */
    __asm__ volatile("mov (%0), %%rax" :: "r"((usize)PAGE) : "rax", "memory");
#endif
    pic_init();
#ifdef GREENFIELD_UEFI
    if (efi_booted) serial_text("kernel: initializing local APIC\n");
#endif
    boot_mark(BOOT_AP_START);
#if defined(GREENFIELD_UEFI) && defined(GREENFIELD_FAST_BOOT)
    bool usb_overlapped = smp_start(efi_qemu ? uefi_keyboard_init : 0);
#else
    bool usb_overlapped = smp_start(0);
#endif
    boot_mark(BOOT_AP_READY);
#ifdef GREENFIELD_UEFI
#ifdef UEFI_RTL8168_NET
    if (efi_booted) uefi_rtl8168_net_init();
#endif
    if (efi_booted && !usb_overlapped) uefi_keyboard_init();
#else
    (void)usb_overlapped;
#endif
#if defined(EMU_RTL8152) || defined(EMU_RTL8153_NET)
    emu_usb_test();
#endif
    boot_mark(BOOT_CPU_READY);
    check_page_reuse();
    i64 status = prepare_init(&boot_chain.spaces[0]);
    if (status == BOOT_NO_MEMORY) panic("out of memory loading init");
    if (status) panic("invalid init ELF");
    boot_mark(BOOT_INIT_LOADED);
    serial_text("kernel: x86-64 booted\n");
    start_program(&boot_cpu, &boot_chain.spaces[0]);
}

_Noreturn void kernel_main(u32 magic, u32 info) {
    boot_tsc_start = boot_tsc();
    boot_mark(BOOT_LONG_MODE);
    serial_init();
    boot_mark(BOOT_SERIAL_READY);
    if (magic != 0x2badb002) panic("bad Multiboot magic");
    pages_init(info);
    paging_init();
    boot_mark(BOOT_VM_READY);
    u64 hz = measure_boot_clock(1000000);
    if (hz) uptime_scale = (1000000000ull * BOOT_CLOCK_UNIT) / hz;
    else serial_text("kernel: uptime clock calibration failed\n");
    kernel_start();
}

#ifdef GREENFIELD_UEFI
static usize uefi_ap_page(const UefiBoot *boot) {
    usize page = boot->ap_trampoline;
    if (page < PAGE || page > UEFI_AP_TRAMPOLINE_MAX - PAGE + 1 || page % PAGE) return 0;
    for (usize i = 0; i < boot->map_size; i += boot->descriptor_size) {
        const UefiMemory *m = uefi_memory_at(boot, i);
        if (m->type == UEFI_LOADER_DATA && !(m->physical % PAGE) &&
            page >= m->physical && (page - m->physical) / PAGE < m->pages) return page;
    }
    return 0;
}

_Noreturn void kernel_uefi_main(const UefiBoot *boot) {
    boot_tsc_start = boot_tsc();
#ifdef BOOT_TIMING
    boot_entry_tsc = boot_tsc_start;
#endif
    boot_mark(BOOT_LONG_MODE);
    efi_booted = true;
    efi_qemu = qemu_platform();
    serial_present = in8(COM1 + 5) != 0xff;
    if (serial_present) serial_init();
    boot_mark(BOOT_SERIAL_READY);
    volatile u32 *pixels = uefi_framebuffer_map(boot);
    usize cells = (usize)(boot->width / CELL_W) * (boot->height / CELL_H);
    framebuffer_init((volatile u32 *)(usize)boot->framebuffer, boot->width, boot->height, boot->pitch);
    serial_text("kernel: UEFI GOP console\n");
    serial_text("kernel: GOP ");
    console_decimal(boot->width);
    console_byte('x');
    console_decimal(boot->height);
    serial_text(" stride=");
    console_decimal(boot->pitch);
    console_byte('\n');
    serial_text("kernel: validating UEFI memory map\n");
#ifdef UEFI_FAULT_TEST
    UefiBoot broken = *boot;
    broken.map_size = 0;
    uefi_memory_init(&broken);
#endif
    UefiRam ram = uefi_memory_init(boot);
    ap_trampoline = uefi_ap_page(boot);
    serial_text("kernel: UEFI RAM eligible ");
    console_decimal((u32)(ram.pages / (MiB / PAGE)));
    serial_text(" MiB (");
    console_decimal((u32)(ram.high_pages / (MiB / PAGE)));
    serial_text(" MiB above 4 GiB)\n");
    serial_text("kernel: UEFI RAM bounds [0x");
    console_hex(ram.first, 16);
    serial_text(",0x");
    console_hex(ram.end, 16);
    serial_text(")\n");
    AcpiInfo *info = &uefi_devices;
    serial_text("kernel: checking ACPI tables\n");
    if (!acpi_discover(boot, info)) panic("invalid or unsupported ACPI tables");
    serial_text("kernel: switching to kernel page tables\n");
    paging_init();
    boot_mark(BOOT_VM_READY);
    uefi_framebuffer_rebind(pixels, cells);
    serial_text("kernel: kernel page tables active\n");
    serial_text("kernel: ACPI MADT CPUs=0x");
    console_hex(info->cpus, 8);
    serial_text(" IOAPICs=0x");
    console_hex(info->io_apics, 8);
    serial_text("; MCFG validated\n");
    serial_text(info->ivrs_valid ? "kernel: ACPI IVRS checksum valid; DMA remapping not configured\n" :
                info->ivrs_present ? "kernel: ACPI IVRS invalid; DMA remapping not configured\n" :
                "kernel: ACPI IVRS not found\n");
    boot_uefi_mark(BOOT_PCI_START);
    uefi_pci_init(info, efi_qemu, save_pci, &rtl8168_pci, &rtl8168_ambiguous);
    pci_scanned = true;
    boot_uefi_mark(BOOT_PCI_READY);
    serial_text("kernel: calibrating TSC against PIT\n");
    uefi_clock_init();
    kernel_start();
}
#endif
