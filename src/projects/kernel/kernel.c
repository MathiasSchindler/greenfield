#include "kernel.h"
#include "process.h"
#include "vm.h"
#include "net.h"
#include "drivers/virtio_net.h"
#include "drivers/rtl8168.h"
#include "scheduler.h"
#include "query.h"
#include "thread.h"
#ifdef GREENFIELD_BLOCK
#include "drivers/block.h"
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
#endif

enum { QEMU_EXIT = 0xf4, XAPIC_BROADCAST = 255, IO_APIC_MAX = 4 };
enum { ROUTE_MASK = 1u << 16, NET_ROUTE = (1u << 13) | (1u << 15) };
#define IO_APIC_WINDOW 0xfebf0000u
extern const u8 __kernel_stack[], __kernel_stack_top[], __trap_stack[], __trap_stack_top[];
extern const u8 ap_trampoline_start[], ap_trampoline_end[], ap_pm_target[], ap_lm_target[], ap_gdt_base[];
extern void (*const trap_entries[32])(void);
extern void (*const device_irq_entries[DEVICE_VECTOR_END - DEVICE_VECTOR_FIRST])(void);
extern const u64 boot_gdt[5];
extern void syscall_entry(void);
extern void serial_entry(void);
extern void lapic_spurious_entry(void);
extern void ap_work_entry(void);
extern void dispatch_entry(void);
extern void quantum_entry(void);
extern void tlb_entry(void);
extern void thread_entry(void);

static _Alignas(PAGE) u64 lapic_pd[512], lapic_pt[512];
static _Alignas(PAGE) u64 ioapic_pt[512];
static struct IoApic {
    volatile u32 *regs;
    u32 first, pins;
} ioapics[IO_APIC_MAX];
static u32 ioapic_count, net_gsi;
static IrqRoute net_route;
static bool serial_routed;
bool lapic_x2;
#ifdef GREENFIELD_UEFI
static AcpiInfo uefi_devices;
static bool efi_booted, serial_present, efi_qemu;
bool uefi_identity_dma_allowed(void) {
    return !uefi_devices.ivrs_present && !uefi_devices.other_iommu_present;
}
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
static struct {
    _Alignas(CACHE_LINE) bool held;
} big_kernel_lock;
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
extern _Noreturn void resume_user(SysFrame *frame);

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
        pci_enumerate(save_pci);
        pci_scanned = true;
    }
}

static u8 pci_driver(const BootPciInfo *dev) {
#ifdef UEFI_RTL8168_NET
    if (rtl8168_active() && dev->bus == rtl8168_pci.bus && dev->slot == rtl8168_pci.slot &&
        dev->function == rtl8168_pci.function) return BOOT_PCI_RTL8168;
#endif
#ifdef GREENFIELD_UEFI
    if (xhci_claims(dev->bus, dev->slot, dev->function)) return BOOT_PCI_XHCI;
#endif
    if (virtio_net_claims(dev->bus, dev->slot, dev->function)) return BOOT_PCI_VIRTIO_NET;
#ifdef GREENFIELD_BLOCK
    u8 block_driver = block_pci_driver(dev->bus, dev->slot, dev->function);
    if (block_driver) return block_driver;
#endif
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
    cpu->idt[SERIAL_VECTOR] = interrupt_gate(serial_entry, 0);
    for (u32 i = DEVICE_VECTOR_FIRST; i < DEVICE_VECTOR_END; i++)
        cpu->idt[i] = interrupt_gate(device_irq_entries[i - DEVICE_VECTOR_FIRST], 0);
    cpu->idt[WORK_VECTOR] = interrupt_gate(ap_work_entry, 0);
    cpu->idt[DISPATCH_VECTOR] = interrupt_gate(dispatch_entry, 0);
    cpu->idt[QUANTUM_VECTOR] = interrupt_gate(quantum_entry, 0);
    cpu->idt[TLB_VECTOR] = interrupt_gate(tlb_entry, 0);
    cpu->idt[THREAD_VECTOR] = interrupt_gate(thread_entry, 0);
    cpu->idt[LAPIC_SPURIOUS] = interrupt_gate(lapic_spurious_entry, 0);
    struct __attribute__((packed)) { u16 limit; u64 base; } idtr = {
        .limit = sizeof cpu->idt - 1, .base = (u64)cpu->idt
    };
    __asm__ volatile("lidt %0" :: "m"(idtr) : "memory");
}

static void pic_mask(void) {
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

static void cpu_init(Cpu *cpu) {
    u32 max, features, extended;
    cpuid(0, 0, &max, &features, &extended);
    u64 cr4;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (max >= 7) {
        u32 unused;
        cpuid(7, 0, &unused, &features, &extended);
        if (features & (1u << 7)) cr4 |= 1u << 20;
        if (features & (1u << 20)) cr4 |= 1u << 21;
        if (extended & (1u << 2)) cr4 |= 1u << 11;
    }
    cpu->smap = (cr4 & (1u << 21)) != 0;
#ifdef GREENFIELD_USER_SIMD
    u32 a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    const u32 simd = (1u << 24) | (1u << 26);
    if ((d & simd) != simd) panic("user SIMD requires SSE2 and FXSAVE");
#ifdef GREENFIELD_DOCS_AES
    const u32 crypto = (1u << 25) | (1u << 9) | (1u << 1);
    if ((c & crypto) != crypto) panic("Docs AES build requires AES-NI, PCLMULQDQ and SSSE3");
#endif
    u64 cr0;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 = (cr0 & ~12ull) | 2;
    cr4 |= 0x600;
    __asm__ volatile("mov %0,%%cr0" :: "r"(cr0) : "memory");
#endif
    cpu->self = cpu;
    traps_init(cpu);
    wrmsr(0xc0000101, (u64)cpu); /* GS base in kernel mode. */
    wrmsr(0xc0000102, 0);       /* GS base in user mode. */
    wrmsr(0xc0000081, 8ull << 32);
    wrmsr(0xc0000082, (u64)syscall_entry);
    wrmsr(0xc0000084, 0x44700);  /* Clear AC, NT, DF, IF and TF on entry. */
    /* The entry code has enabled long mode and NX. Preserve firmware EFER bits. */
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1);
    __asm__ volatile("mov %0,%%cr4" :: "r"(cr4) : "memory");
}

static u32 qemu_cpu_count(void) {
    out16(0x510, 0);
    if (in8(0x511) != 'Q' || in8(0x511) != 'E' || in8(0x511) != 'M' || in8(0x511) != 'U')
        return 1;
    out16(0x510, 5); /* FW_CFG_NB_CPUS */
    u32 count = in8(0x511);
    return count | (u32)in8(0x511) << 8;
}

static u32 lapic_read(usize offset) {
    return lapic_x2 ? (u32)rdmsr(0x800 + (u32)(offset >> 4)) :
                      *(const volatile u32 *)(LAPIC_BASE + offset);
}

static void lapic_write(usize offset, u32 value) {
    if (lapic_x2) wrmsr(0x800 + (u32)(offset >> 4), value);
    else *(volatile u32 *)(LAPIC_BASE + offset) = value;
}

u32 lapic_id(void) { return lapic_x2 ? lapic_read(0x20) : lapic_read(0x20) >> 24; }

void lapic_eoi(void) { lapic_write(LAPIC_EOI, 0); }

u32 irq_cpu_count(void) { return secondary_count + 1; }

static Cpu *cpu_at(u32 id) { return id ? &ap_cpus[id - 1] : &boot_cpu; }

static void irq_lock(Cpu *cpu) {
    while (__atomic_test_and_set(&cpu->irq_lock, __ATOMIC_ACQUIRE)) cpu_relax();
}

bool irq_allocate(u32 cpu_index, IrqHandler *handler, void *context, IrqRoute *route) {
    if (cpu_index >= irq_cpu_count() || !handler || route->cpu) return false;
    Cpu *cpu = cpu_at(cpu_index);
    if (cpu->apic_id >= XAPIC_BROADCAST) return false;
    enum { VECTORS = DEVICE_VECTOR_END - DEVICE_VECTOR_FIRST };
    _Static_assert(VECTORS * sizeof(IrqEntry) <= PAGE, "IRQ table size");
    irq_lock(cpu);
    if (!cpu->irqs) cpu->irqs = (IrqEntry *)vm_permanent_page();
    if (cpu->irqs) for (u32 i = 0; i < VECTORS; i++) {
        u32 slot = (cpu->irq_next + i) % VECTORS;
        IrqEntry *entry = &cpu->irqs[slot];
        if (entry->handler) continue;
        *entry = (IrqEntry){handler, context};
        *route = (IrqRoute){cpu, cpu->apic_id, (u8)(DEVICE_VECTOR_FIRST + slot)};
        cpu->irq_next = (u8)((slot + 1) % VECTORS);
        break;
    }
    __atomic_clear(&cpu->irq_lock, __ATOMIC_RELEASE);
    return route->cpu != 0;
}

bool irq_allocate_msi(u32 preferred_cpu, IrqHandler *handler, void *context, IrqRoute *route) {
    if (preferred_cpu >= irq_cpu_count() || !handler || route->cpu) return false;
    if (cpu_at(preferred_cpu)->apic_id < XAPIC_BROADCAST)
        return irq_allocate(preferred_cpu, handler, context, route);
    for (u32 cpu = 0; cpu < irq_cpu_count(); cpu++)
        if (irq_allocate(cpu, handler, context, route)) return true;
    return false;
}

void irq_release(IrqRoute *route) {
    Cpu *cpu = route->cpu;
    if (!cpu) return;
    irq_lock(cpu);
    cpu->irqs[route->vector - DEVICE_VECTOR_FIRST] = (IrqEntry){0};
    __atomic_clear(&cpu->irq_lock, __ATOMIC_RELEASE);
    *route = (IrqRoute){0};
}

void device_interrupt(u32 vector, Cpu *cpu) {
    irq_lock(cpu);
    if (cpu->irqs) {
        const IrqEntry *entry = &cpu->irqs[vector - DEVICE_VECTOR_FIRST];
        if (entry->handler) entry->handler(entry->context);
    }
    __atomic_clear(&cpu->irq_lock, __ATOMIC_RELEASE);
    lapic_eoi();
}

static void ioapic_write(const struct IoApic *io, u32 reg, u32 value) {
    io->regs[0] = reg;
    io->regs[4] = value;
}

static void ioapic_init(void) {
    lapic_pd[(IO_APIC_WINDOW >> 21) & 511] = (u64)ioapic_pt | PTE_PRESENT | PTE_WRITE;
    u32 count = 1;
#ifdef GREENFIELD_UEFI
    if (efi_booted) count = uefi_devices.io_apics;
#endif
    for (u32 i = 0; i < count; i++) {
        usize physical = 0xfec00000;
        u32 first = 0;
#ifdef GREENFIELD_UEFI
        if (efi_booted) {
            physical = uefi_devices.io_apic[i].base;
            first = uefi_devices.io_apic[i].gsi;
            if (!vm_mmio_range(physical, PAGE)) panic("invalid I/O APIC MMIO range");
        }
#endif
        usize addr = IO_APIC_WINDOW + i * PAGE;
        ioapic_pt[(addr >> 12) & 511] = physical | PTE_PRESENT | PTE_WRITE | PTE_NX | PTE_UNCACHED;
        ioapics[i] = (struct IoApic){.regs = (volatile u32 *)addr, .first = first};
    }
    vm_activate_kernel();
    ioapic_count = count;
    for (u32 i = 0; i < count; i++) {
        struct IoApic *io = &ioapics[i];
        io->regs[0] = 1;
        io->pins = ((io->regs[4] >> 16) & 255) + 1;
        if (io->pins > 120 || io->first > (u32)-1 - io->pins) panic("invalid I/O APIC pin range");
        for (u32 pin = 0; pin < io->pins; pin++) ioapic_write(io, 0x10 + 2 * pin, 1u << 16);
    }
}

static bool ioapic_route(u32 gsi, u32 config) {
    if (boot_cpu.apic_id >= XAPIC_BROADCAST) return false;
    for (u32 i = 0; i < ioapic_count; i++) {
        const struct IoApic *io = &ioapics[i];
        if (gsi < io->first || gsi - io->first >= io->pins) continue;
        u32 reg = 0x10 + 2 * (gsi - io->first);
        ioapic_write(io, reg + 1, boot_cpu.apic_id << 24);
        ioapic_write(io, reg, config);
        return true;
    }
    return false;
}

static void route_console_irq(void) {
    u32 gsi = 4, config = SERIAL_VECTOR;
#ifdef GREENFIELD_UEFI
    const AcpiIsaIrq *irq = &uefi_devices.isa[4];
    if (efi_booted && !serial_present) return;
    if (efi_booted && irq->present) {
        gsi = irq->gsi;
        if ((irq->flags & 3) == 3) config |= 1u << 13;
        if ((irq->flags >> 2) == 3) config |= 1u << 15;
    }
#endif
    serial_routed = ioapic_route(gsi, config);
    if (!serial_routed) serial_text("kernel: serial interrupt unavailable; polling with LAPIC timer\n");
}

bool console_irq_available(void) {
#ifdef GREENFIELD_UEFI
    if (efi_booted && !serial_present) return true; /* USB keyboard uses MSI. */
#endif
    return serial_routed;
}

static void net_legacy_wake(void *context) { (void)context; net_interrupt_ack(); }

bool net_irq_prepare(u32 gsi) {
    /* A masked PCI route must still latch asserted levels before it is unmasked. */
    if (!gsi || (!net_route.cpu && !irq_allocate(0, net_legacy_wake, 0, &net_route))) return false;
    return ioapic_route(gsi, net_route.vector | NET_ROUTE | ROUTE_MASK);
}

bool net_irq_enable(u32 gsi) {
    if (!gsi || !net_route.cpu || !ioapic_route(gsi, net_route.vector | NET_ROUTE)) return false;
    net_gsi = gsi;
    return true;
}

void net_irq_disable(void) {
    if (net_gsi) {
        (void)ioapic_route(net_gsi, net_route.vector | NET_ROUTE | ROUTE_MASK);
        net_gsi = 0;
    }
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
    for (u32 i = 0; i < info.online; i++) {
        const Cpu *cpu = cpu_at(i);
        info.apic_ids[i] = cpu->apic_id;
        info.ap_busy_ticks[i] = load_relaxed(&cpu->ap_busy_ticks);
        info.ap_clock_errors[i] = load_relaxed(&cpu->ap_clock_errors);
        info.bkl_acquisitions[i] = cpu->bkl_acquisitions;
        info.bkl_spins[i] = cpu->bkl_spins;
        info.bkl_contended[i] = cpu->bkl_contended;
        info.bkl_wait_ticks[i] = cpu->bkl_wait_ticks;
        info.rx_wake_samples[i] = load_relaxed(&cpu->rx_wake_samples);
        info.rx_wake_ticks[i] = load_relaxed(&cpu->rx_wake_ticks);
        info.rx_wake_max[i] = load_relaxed(&cpu->rx_wake_max);
        info.rx_wake_preferred[i] = load_relaxed(&cpu->rx_wake_preferred);
        info.block_sleeps[i] = cpu->block_sleeps;
        info.block_polls[i] = cpu->block_polls;
        info.vm_local_changes[i] = load_relaxed(&cpu->vm_local_changes);
        info.futex_fast_waits[i] = load_relaxed(&cpu->futex_fast_waits);
        info.futex_fast_wakes[i] = load_relaxed(&cpu->futex_fast_wakes);
        info.futex_native_wakes[i] = load_relaxed(&cpu->futex_native_wakes);
        info.futex_ap_parks[i] = load_relaxed(&cpu->futex_ap_parks);
        info.ap_local_renewals[i] = load_relaxed(&cpu->ap_local_renewals);
        info.ap_local_switches[i] = load_relaxed(&cpu->ap_local_switches);
        info.ap_local_stops[i] = load_relaxed(&cpu->ap_local_stops);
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
    if (!lapic_x2 && ((base & PTE_ADDR) != LAPIC_BASE || (base & (1u << 10))))
        panic("unsupported local APIC mode or base");
    if (!(base & (1u << 11))) {
        base |= 1u << 11;
        wrmsr(0x1b, base);
    }
    if (lapic_x2 && !(base & (1u << 10))) wrmsr(0x1b, base | (1u << 10));
    lapic_write(0x80, 0);
    lapic_write(0xf0, (1u << 8) | LAPIC_SPURIOUS);
    lapic_write(0x350, 1u << 16);
    lapic_write(0x360, 1u << 16);
}

static void lapic_timer_init(Cpu *cpu) {
    u32 a, b, features;
    cpuid(1, 0, &a, &b, &features);
    cpu->tsc_deadline = (features & (1u << 24)) != 0;
    if (cpu->tsc_deadline) {
        lapic_write(0x320, QUANTUM_VECTOR | (2u << 17));
        if (!lapic_x2) __asm__ volatile("mfence" ::: "memory");
        wrmsr(0x6e0, 0);
        return;
    }
    lapic_write(0x320, QUANTUM_VECTOR | (1u << 16));
    lapic_write(0x3e0, 3); /* Divide by 16. */
    u64 started = clock_ns();
    lapic_write(0x380, (u32)-1);
    while (clock_ns() - started < 2000000) cpu_relax();
    u32 ticks = (u32)-1 - lapic_read(0x390);
    u64 hz = ticks * 1000000000ull / (clock_ns() - started);
    if (!hz || hz > (u32)-1 || ticks == (u32)-1) panic("local APIC timer calibration failed");
    cpu->timer_hz = (u32)hz;
    lapic_write(0x380, 0);
    lapic_write(0x320, QUANTUM_VECTOR);
}

void lapic_timer(u64 ns) {
    Cpu *cpu;
    __asm__ volatile("mov %%gs:%c1,%0" : "=r"(cpu) : "i"(CPU_SELF));
    if (cpu->tsc_deadline) {
        u64 ticks = ns ? (ns * BOOT_CLOCK_UNIT + clock_scale - 1) / clock_scale : 0;
        wrmsr(0x6e0, ns ? boot_tsc() + ticks : 0);
    } else {
        u64 ticks = (ns * cpu->timer_hz + 999999999) / 1000000000;
        lapic_write(0x380, (u32)min_size(ticks, (u32)-1));
    }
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
    if (lapic_x2) return;
    u64 start = clock_ns();
    while (lapic_read(0x300) & (1u << 12)) {
        if (clock_ns() - start >= 500000000) panic("xAPIC delivery timeout");
        cpu_relax();
    }
}

static void lapic_send(u32 id, u32 command) {
    if (lapic_x2) {
        __asm__ volatile("mfence; lfence" ::: "memory");
        wrmsr(0x830, (u64)id << 32 | command);
        return;
    }
    lapic_wait_delivery();
    lapic_write(0x310, id << 24);
    lapic_write(0x300, command);
}

Cpu *current_cpu(void) {
    Cpu *cpu;
    __asm__ volatile("mov %%gs:%c1,%0" : "=r"(cpu) : "i"(CPU_SELF));
    return cpu;
}

static void tlb_local(Cpu *cpu) {
    u32 request = load_acquire(&cpu->tlb_request);
    if (load_relaxed(&cpu->tlb_ack) == request) return;
    u64 cr3;
    __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(cr3) :: "memory");
    store_release(&cpu->tlb_ack, request);
}

void kernel_relax(void) {
    tlb_local(current_cpu());
    cpu_relax();
}

void kernel_lock(Cpu *cpu) {
    if (cpu->kernel_locked) panic("recursive kernel lock");
    if (__atomic_test_and_set(&big_kernel_lock.held, __ATOMIC_ACQUIRE)) {
        u64 start = boot_tsc(), spins = 0;
        do {
            spins++;
            /* A CPU with IF clear must still acknowledge invalidations from the lock owner. */
            tlb_local(cpu);
            __asm__ volatile("sti; pause; cli" ::: "memory");
        } while (load_relaxed(&big_kernel_lock.held) ||
                 __atomic_test_and_set(&big_kernel_lock.held, __ATOMIC_ACQUIRE));
        cpu->bkl_contended++;
        cpu->bkl_wait_ticks += boot_tsc() - start;
        cpu->bkl_spins += spins;
    }
    cpu->kernel_locked = true;
    cpu->bkl_acquisitions++;
}

void kernel_unlock(Cpu *cpu) {
    cpu->kernel_locked = false;
    __atomic_clear(&big_kernel_lock.held, __ATOMIC_RELEASE);
}

void interrupt_wait(void) {
    Cpu *cpu = current_cpu();
    bool locked = cpu->kernel_locked;
    if (locked) kernel_unlock(cpu);
    __asm__ volatile("sti; hlt; cli" ::: "memory");
    if (locked) kernel_lock(cpu);
}

void interrupt_poll_unlocked(void) {
    Cpu *cpu = current_cpu();
    kernel_unlock(cpu);
    __asm__ volatile("sti" ::: "memory");
    for (u32 i = 0; i < 32; i++) cpu_relax();
    __asm__ volatile("cli" ::: "memory");
    kernel_lock(cpu);
}

#ifdef GREENFIELD_BLOCK
void block_irq_wake(void *context) {
    BlockWait *wait = context;
    u32 remote = load_acquire(&wait->cpus) & ~(1u << current_cpu()->id);
    for (; remote; remote &= remote - 1) thread_kick((u32)__builtin_ctz(remote));
}

#ifdef GREENFIELD_BLOCK_BUSY_POLL
enum { block_sleep_enabled = false };
#else
enum { block_sleep_enabled = true };
#endif

void block_wait_arm(BlockWait *wait, bool irq) {
    if (irq && block_sleep_enabled) __atomic_fetch_or(&wait->cpus, 1u << current_cpu()->id, __ATOMIC_SEQ_CST);
}

void block_wait_disarm(BlockWait *wait, bool irq) {
    if (irq && block_sleep_enabled) __atomic_fetch_and(&wait->cpus, ~(1u << current_cpu()->id), __ATOMIC_RELEASE);
}

void block_wait_pause(bool irq, u64 deadline) {
    Cpu *cpu = current_cpu();
    if (!irq || !block_sleep_enabled) {
        cpu->block_polls++;
        interrupt_poll_unlocked();
        return;
    }
    u64 now = clock_ns();
    if (now >= deadline) return;
    u64 ns = min_size(deadline - now, 1000000000);
    cpu->block_sleeps++;
    if (cpu->tsc_deadline) {
        u64 prior = rdmsr(0x6e0), start = boot_tsc();
        u64 fallback = start + (ns * BOOT_CLOCK_UNIT + clock_scale - 1) / clock_scale;
        bool override = !prior || fallback < prior;
        if (override) wrmsr(0x6e0, fallback);
        interrupt_wait();
        if (override) wrmsr(0x6e0, prior);
    } else {
        u32 prior = lapic_read(0x390);
        u64 prior_ns = (u64)prior * 1000000000 / cpu->timer_hz;
        bool override = !prior || ns < prior_ns;
        if (override) lapic_timer(ns);
        interrupt_wait();
        if (override) {
            u64 elapsed = clock_ns() - now;
            lapic_timer(prior ? (elapsed < prior_ns ? prior_ns - elapsed : 1) : 0);
        }
    }
}
#endif

void thread_kick(u32 cpu_index) {
    lapic_send(cpu_at(cpu_index)->apic_id, THREAD_VECTOR);
}

void tlb_shootdown(u32 cpus) {
    if (!cpus) return;
    Cpu *local = current_cpu();
    u32 tickets[BOOT_MAX_CPUS];
    for (u32 bits = cpus; bits; bits &= bits - 1) {
        Cpu *target = cpu_at((u32)__builtin_ctz(bits));
        tickets[target->id] = __atomic_add_fetch(&target->tlb_request, 1, __ATOMIC_ACQ_REL);
        if (target == local) tlb_local(local);
        else lapic_send(target->apic_id, TLB_VECTOR);
    }
    u64 start = clock_ns();
    for (u32 bits = cpus; bits; bits &= bits - 1) {
        Cpu *target = cpu_at((u32)__builtin_ctz(bits));
        /* Outstanding tickets are bounded by the CPU count, even across wrap. */
        while (load_acquire(&target->tlb_ack) - tickets[target->id] >= 0x80000000u) {
            if (clock_ns() - start > 1000000000) panic("TLB shootdown acknowledgement timed out");
            tlb_local(local);
            cpu_relax();
        }
    }
}

void irq_notify_boot_cpu(void) {
    u32 cpu;
    __asm__ volatile("mov %%gs:%c1,%0" : "=r"(cpu) : "i"(CPU_ID));
    if (cpu) lapic_send(boot_cpu.apic_id, DISPATCH_VECTOR);
}

static void ap_wait_since(u64 start, u64 delay) {
    while (ap_clock_ns() - start < delay) cpu_relax();
}

static void ap_delay(u64 delay) { ap_wait_since(ap_clock_ns(), delay); }

_Noreturn void ap_idle(Cpu *cpu) {
    Dispatch *work = &cpu->dispatch;
    u32 done = load_relaxed(&cpu->completed);
    for (;;) {
        u32 state = load_acquire(&work->state);
        if (state == DISPATCH_RUNNING || state == DISPATCH_QUEUED ||
            thread_has_local_net_waiters(cpu->id)) {
            kernel_lock(cpu);
            state = load_acquire(&work->state);
            if (state == DISPATCH_RUNNING) {
                store_release(&work->state, DISPATCH_DONE);
                lapic_send(boot_cpu.apic_id, DISPATCH_VECTOR);
            } else if (state == DISPATCH_QUEUED) {
                store_release(&work->state, DISPATCH_RUNNING);
                if (work->space->query_worker) query_watchdog(true);
                start_program(cpu, work->space);
            }
            thread_network_poll(cpu);
            kernel_unlock(cpu);
        }
        u32 received = load_acquire(&cpu->work_ipis);
        if (done != received) {
            u32 request = load_acquire(&cpu->request);
            if (request != received || request != done + 1) panic("unexpected CPU work notification");
            cpu->result = cpu->input ^ ((u64)lapic_id() << 32);
            done = request;
            store_release(&cpu->completed, done);
        }
        SysFrame *next = thread_pick(cpu);
        if (next) resume_user(next);
        /* Publishers send an IPI; IF stays clear from the checks through STI; HLT. */
        interrupt_wait();
    }
}

_Noreturn void ap_main(Cpu *cpu) {
    cpu_init(cpu);
    lapic_enable();
    lapic_timer_init(cpu);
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
    u32 a, b, features;
    cpuid(1, 0, &a, &b, &features);
    lapic_x2 = (rdmsr(0x1b) & (1u << 10)) || (features & (1u << 21));
    lapic_enable();
    boot_cpu.apic_id = lapic_id();
    lapic_timer_init(&boot_cpu);
    ioapic_init();
    route_console_irq();
    serial_text(lapic_x2 ? "kernel: x2APIC active; legacy PIC masked\n" :
                           "kernel: xAPIC active; legacy PIC masked\n");
    serial_text(boot_cpu.tsc_deadline ? "kernel: local APIC TSC-deadline timer ready\n" :
                                       "kernel: calibrated local APIC one-shot timer ready\n");

#ifdef GREENFIELD_UEFI
    if (efi_booted) {
        u32 firmware_count = uefi_devices.cpus;
        bool found_bsp = false;
        for (u32 i = 0; i < min_size(firmware_count, BOOT_MAX_CPUS); i++) {
            u32 id = uefi_devices.apic_ids[i];
            if (id == boot_cpu.apic_id) found_bsp = true;
            else if ((lapic_x2 || id < XAPIC_BROADCAST) && count < BOOT_MAX_CPUS - 1) targets[count++] = id;
        }
        if (!found_bsp) {
            serial_text("kernel: SMP unavailable: boot APIC ID missing from MADT\n");
            return false;
        }
        if (count + 1 < firmware_count)
            serial_text("kernel: some firmware CPUs exceed the APIC addressing or CPU limit\n");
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
        if (!lapic_x2) {
            lapic_send(id, 0x8500);
            ap_delay(200000);
        }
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
    kernel_unlock(cpu);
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
        if (cpu->current) {
            kernel_lock(cpu);
            SysFrame *next = cpu->thread ? thread_exit(cpu, BOOT_FAULT_BASE + vector) :
                                         process_exit_status(cpu, BOOT_FAULT_BASE + vector);
            kernel_unlock(cpu);
            return next;
        }
        break;
    }
    kernel_trap(frame);
}

static SysFrame *call_locked(usize arg, usize len, SysFrame *frame, Cpu *cpu) {
    Space *current = cpu->current;
    if (cpu->thread && load(&current->thread_stopping)) return thread_exit(cpu, 0);
    u32 error = load_relaxed(&current->thread_error);
    if (!cpu->thread && error) return process_exit_status(cpu, error);
    if (cpu->thread && !thread_allows_call(cpu, frame->rax)) {
        frame->rax = (u64)BOOT_INVALID;
        return frame;
    }
    if (frame->rax == BOOT_SCHED_SAMPLE) return scheduler_sample(cpu, frame, arg, len);
    if (current->query_worker) {
        if (frame->rax == BOOT_QUERY_DONE && len <= BOOT_QUERY_OUTPUT_MAX &&
            copy_from_user(&current->vm, cpu->dispatch.result_bytes, arg, len))
            query_worker_done(cpu, arg, len);
        if (frame->rax != BOOT_EXIT && frame->rax != BOOT_CPU_ID && frame->rax != BOOT_RANDOM) {
            frame->rax = (u64)BOOT_INVALID;
            return frame;
        }
    }
    if (frame->rax >= BOOT_THREAD_START && frame->rax <= BOOT_WAKE_ALL)
        return thread_call(cpu, frame, arg, len);
    if (!cpu->thread && !scheduler_allows_call(cpu, frame->rax)) {
        frame->rax = (u64)BOOT_INVALID;
        return frame;
    }
    switch (frame->rax) {
    case BOOT_RANDOM:
        frame->rax = (u64)random_user(&current->vm, arg, len);
        return frame;
    case BOOT_ERROR:
    case BOOT_WRITE: {
        u8 bytes[256];
        if (len <= sizeof bytes && copy_from_user(&current->vm, bytes, arg, len)) {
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
#ifdef GREENFIELD_BLOCK
    case BOOT_BLOCK_SIZE:
        if (!current->may_block || arg || len) break;
#ifdef GREENFIELD_DOCS_NVME
        if (!block_permitted(&current->vm)) { frame->rax = (u64)BOOT_BLOCK_BUSY; return frame; }
#endif
        frame->rax = (u64)block_size();
        return frame;
    case BOOT_BLOCK_READ: {
        BootBlockRead req;
        if (!current->may_block || len != sizeof req || arg % _Alignof(BootBlockRead) ||
            !copy_from_user(&current->vm, &req, arg, len)) break;
        if (!req.size || req.size > BOOT_BLOCK_MAX ||
            !user_range(&current->vm, (usize)req.buffer, req.size, true)) break;
#ifdef GREENFIELD_DOCS_NVME
        if (!block_permitted(&current->vm)) { frame->rax = (u64)BOOT_BLOCK_BUSY; return frame; }
#endif
        frame->rax = (u64)block_read(&current->vm, req.offset, (usize)req.buffer, req.size);
        if (cpu->thread && load(&current->thread_stopping)) return thread_exit(cpu, 0);
        return frame;
    }
    case BOOT_BLOCK_SUBMIT: {
        BootBlockSubmit req;
        if (!current->may_block || len != sizeof req || arg % _Alignof(BootBlockSubmit) ||
            !copy_from_user(&current->vm, &req, arg, len)) break;
#ifdef GREENFIELD_DOCS_NVME
        if (!block_permitted(&current->vm)) { frame->rax = (u64)BOOT_BLOCK_BUSY; return frame; }
#endif
        frame->rax = (u64)block_submit(&current->vm, &req);
        return frame;
    }
    case BOOT_BLOCK_COLLECT: {
        BootBlockCollect req;
        if (!current->may_block || len != sizeof req || arg % _Alignof(BootBlockCollect) ||
            !copy_from_user(&current->vm, &req, arg, len)) break;
        frame->rax = (u64)block_collect(&current->vm, &req);
        return frame;
    }
#ifdef GREENFIELD_DOCS_NVME
    case BOOT_BLOCK_CLAIM:
        if (!current->may_block || arg || len) break;
        frame->rax = (u64)block_claim(&current->vm);
        return frame;
#endif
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
    case BOOT_NET_BIND_SHARED:
    case BOOT_NET_QUEUE:
    case BOOT_NET_READ:
    case BOOT_NET_WRITE:
    case BOOT_NET_BATCH:
    case BOOT_NET_TX_PENDING:
    case BOOT_NET_STATS:
    case BOOT_NET_TRAFFIC:
        frame->rax = (u64)net_call(current, frame->rax, arg, len);
        return frame;
    case BOOT_FILE_LIST: {
        if (!user_range(&current->vm, arg, BOOT_WORD, true)) break;
        char name[BOOT_WORD];
        i64 n = ram_list(len, name);
        if (n >= 0 && !copy_to_user(&current->vm, arg, name, (usize)n + 1)) break;
        frame->rax = (u64)n;
        return frame;
    }
    case BOOT_FILE_READ: {
        BootFile file;
        if (len != sizeof file || !user_range(&current->vm, arg, len, true) ||
            !copy_from_user(&current->vm, file.name, arg, sizeof file.name)) break;
        i64 n = ram_read(&file);
        if (n > 0 && !copy_to_user(&current->vm, arg + __builtin_offsetof(BootFile, data),
                                   file.data, (usize)n)) break;
        frame->rax = (u64)n;
        return frame;
    }
    case BOOT_FILE_STORE: {
        BootFile file;
        if (len > BOOT_FILE_MAX || !copy_from_user(&current->vm, &file, arg, sizeof file)) break;
        frame->rax = (u64)ram_store(&file, len);
        return frame;
    }
    case BOOT_FILE_TOUCH:
    case BOOT_FILE_REMOVE: {
        char name[BOOT_WORD];
        if (len != sizeof name || !copy_from_user(&current->vm, name, arg, len)) break;
        frame->rax = (u64)(frame->rax == BOOT_FILE_TOUCH ? ram_open(name, false) : ram_remove(name));
        return frame;
    }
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
    case BOOT_LOG_READ: {
        if (cpu != &boot_cpu || arg % _Alignof(BootLog) ||
            !user_range(&current->vm, arg, sizeof(BootLog), true)) break;
#ifdef UEFI_AMDVI
        if (!len) amdvi_report_events();
#endif
        if (__atomic_test_and_set(&log_lock, __ATOMIC_ACQUIRE)) break;
        BootLog out;
        bool found = len < log_count;
        usize used = sizeof out.micros;
        if (found) {
            const KernelLogLine *line = &log_lines[(log_next + LOG_SLOTS - log_count + len) % LOG_SLOTS];
            out.micros = uptime_scale ? elapsed_ns(line->ticks) / 1000 : (u64)-1;
            for (usize i = 0; i < sizeof out.text; i++) {
                used++;
                if (!(out.text[i] = line->text[i])) break;
            }
        }
        __atomic_clear(&log_lock, __ATOMIC_RELEASE);
        if (found && !copy_to_user(&current->vm, arg, &out, used)) break;
        frame->rax = found;
        return frame;
    }
    case BOOT_NET_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootNetInfo) || arg % _Alignof(BootNetInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        scan_pci();
        u32 state = BOOT_NET_ABSENT, driver = BOOT_PCI_UNCLAIMED;
#ifdef EMU_RTL8153_NET
        if (rtl8153_net_generation()) {
            bool active = rtl8153_net_refresh();
            state = !active ? BOOT_NET_INACTIVE : net_link() ? BOOT_NET_UP : BOOT_NET_DOWN;
            driver = BOOT_PCI_RTL8153;
        } else
#endif
#ifdef UEFI_RTL8168_NET
        if (rtl8168_generation()) {
            state = rtl8168_active() ? (net_link() ? BOOT_NET_UP : BOOT_NET_DOWN) : BOOT_NET_INACTIVE;
            driver = BOOT_PCI_RTL8168;
        } else
#endif
        {
            for (usize i = 0; i < pci_count; i++) {
                const BootPciInfo *dev = &pci_inventory[i];
                if ((dev->class_code >> 16) != 2) continue;
                if (dev->vendor == 0x1af4 &&
                    (dev->device == 0x1000 || dev->device == 0x1041)) {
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
        }
        BootNetInfo out = net_info(state, driver);
        if (!copy_to_user(&current->vm, arg, &out, len)) break;
        frame->rax = 0;
        return frame;
    }
    case BOOT_PCI_INFO: {
        if (cpu != &boot_cpu || arg % _Alignof(BootPciInfo) ||
            !user_range(&current->vm, arg, sizeof(BootPciInfo), true)) break;
        scan_pci();
        if (len >= pci_count) frame->rax = pci_truncated ? (u64)BOOT_NO_SPACE : 0;
        else {
            BootPciInfo out = pci_inventory[len];
            out.driver = pci_driver(&out);
            if (!copy_to_user(&current->vm, arg, &out,
                              __builtin_offsetof(BootPciInfo, driver) + sizeof out.driver)) break;
            frame->rax = 1;
        }
        return frame;
    }
    case BOOT_USB_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootUsbInput) || arg % _Alignof(BootUsbInput) ||
            !user_range(&current->vm, arg, len, true)) break;
        frame->rax = (u64)BOOT_NOT_FOUND;
#ifdef GREENFIELD_UEFI
        if (efi_booted) {
            BootUsbInput out = {0};
            xhci_input_info(&out);
            if (!copy_to_user(&current->vm, arg, &out,
                              __builtin_offsetof(BootUsbInput, mouse_buttons) + sizeof out.mouse_buttons)) break;
            if (out.keyboard.port || out.mouse.port) frame->rax = 0;
        }
#endif
        return frame;
    }
    case BOOT_RTL8168_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootRtl8168Info) || arg % _Alignof(BootRtl8168Info) ||
            !user_range(&current->vm, arg, len, true)) break;
        scan_pci();
        if (!rtl8168_pci.vendor) frame->rax = (u64)BOOT_NOT_FOUND;
        else if (rtl8168_ambiguous) frame->rax = (u64)BOOT_NO_SPACE;
        else {
            BootRtl8168Info info = {0};
            rtl8168_read_pci(&rtl8168_pci, &info);
#ifdef GREENFIELD_UEFI
            if (efi_booted) uefi_rtl8168_read(&info);
#endif
            if (!copy_to_user(&current->vm, arg, &info, len)) break;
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
        if (arg && !copy_to_user(&current->vm, arg, &load, len)) break;
#else
        frame->rax = (u64)BOOT_UNSUPPORTED;
#endif
        return frame;
    }
    case BOOT_MEM_INFO: {
        if (cpu != &boot_cpu || len != sizeof(BootMemInfo) || arg % _Alignof(BootMemInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        BootMemInfo out = vm_memory_info();
        if (!copy_to_user(&current->vm, arg, &out, len)) break;
        frame->rax = 0;
        return frame;
    }
    case BOOT_CPU_INFO: {
        if (len != sizeof(BootCpuInfo) || arg % _Alignof(BootCpuInfo) ||
            !user_range(&current->vm, arg, len, true)) break;
        BootCpuInfo out;
        cpu_info(&out);
        if (!copy_to_user(&current->vm, arg, &out, len)) break;
        frame->rax = 0;
        return frame;
    }
    default:
        break;
    }
    frame->rax = ~(u64)0;
    return frame;
}

SysFrame *kernel_call(usize arg, usize len, SysFrame *frame, Cpu *cpu) {
    if (frame->rax >= BOOT_WAIT32 && frame->rax <= BOOT_WAKE_ALL && thread_futex_fast(cpu, frame->rax, arg, len)) {
        frame->rax = 0;
        return frame;
    }
    if (frame->rax == BOOT_WAIT32) {
        SysFrame *next = thread_futex_park_ap(cpu, frame, arg, len);
        if (next) return next;
    }
    if (cpu->thread && !load(&cpu->current->thread_stopping)) {
        /* Teardown waits for this running thread before destroying its VM. */
        if (!arg && frame->rax == BOOT_VM_RESERVE) {
            frame->rax = (u64)vm_reserve_range(&cpu->current->vm, len);
            return frame;
        }
        if (!arg && !len && (frame->rax == BOOT_CPU_ID || frame->rax == BOOT_CLOCK_SCALE)) {
            frame->rax = frame->rax == BOOT_CPU_ID ? cpu->id : clock_scale;
            return frame;
        }
        if (cpu->current->vm.mapping_lock && frame->rax >= BOOT_VM_COMMIT && frame->rax <= BOOT_VM_RELEASE) {
            i64 status = vm_change(&cpu->current->vm, false, frame->rax, arg, len);
            if (!status) __atomic_add_fetch(&cpu->vm_local_changes, 1, __ATOMIC_RELAXED);
            frame->rax = (u64)status;
            return frame;
        }
    }
    kernel_lock(cpu);
    SysFrame *next = call_locked(arg, len, frame, cpu);
    kernel_unlock(cpu);
    return next;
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
#ifdef EMU_RTL8153_NET
    (void)net_irq_prepare(EMU_XHCI_IRQ);
#endif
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
    vm_enable_page_caches();
    pci_map_init();
#ifdef UEFI_TRAP_TEST
    /* UEFI leaves the page at 4 KiB unmapped once the kernel owns CR3. */
    __asm__ volatile("mov (%0), %%rax" :: "r"((usize)PAGE) : "rax", "memory");
#endif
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
    vm_activate(&boot_chain.spaces[0].vm);
    user_copy_check();
    vm_activate_kernel();
    boot_mark(BOOT_INIT_LOADED);
    serial_text("kernel: x86-64 booted\n");
    kernel_lock(&boot_cpu);
    start_program(&boot_cpu, &boot_chain.spaces[0]);
}

_Noreturn void kernel_main(u32 magic, u32 info) {
    boot_tsc_start = boot_tsc();
    boot_mark(BOOT_LONG_MODE);
    serial_init();
    pic_mask();
    boot_mark(BOOT_SERIAL_READY);
    if (magic != 0x2badb002) panic("bad Multiboot magic");
    pages_init(info);
    paging_init();
    boot_mark(BOOT_VM_READY);
    random_init(0, false);
    if (qemu_platform()) (void)pci_q35_ecam_init();
    u64 hz = measure_boot_clock(1000000);
    /* Multiboot scheduling retains the virtual TSC scale used by the emulators. */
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

_Noreturn void kernel_uefi_main(UefiBoot *boot) {
    boot_tsc_start = boot_tsc();
#ifdef BOOT_TIMING
    boot_entry_tsc = boot_tsc_start;
#endif
    boot_mark(BOOT_LONG_MODE);
    efi_booted = true;
    efi_qemu = qemu_platform();
    serial_present = in8(COM1 + 5) != 0xff;
    if (serial_present) serial_init();
    pic_mask();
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
    random_init(boot->entropy, boot->entropy_available);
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
    if (info->dmar_present) {
        if (!info->dmar_valid) serial_text("kernel: ACPI DMAR invalid; VT-d not configured\n");
        else {
            serial_text("kernel: ACPI DMAR remapping units=0x");
            console_hex(info->dmar_count, 2);
            serial_text(info->dmar_interrupt_remapping ?
                "; interrupt remapping advertised; VT-d not configured\n" :
                "; interrupt remapping not advertised; VT-d not configured\n");
        }
    }
    boot_uefi_mark(BOOT_PCI_START);
    uefi_pci_init(info, efi_qemu, save_pci, &rtl8168_pci, &rtl8168_ambiguous);
    pci_scanned = true;
    boot_uefi_mark(BOOT_PCI_READY);
    serial_text("kernel: calibrating TSC against PIT\n");
    uefi_clock_init();
    kernel_start();
}
#endif
