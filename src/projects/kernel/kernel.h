#ifndef GREENFIELD_KERNEL_INTERNAL_H
#define GREENFIELD_KERNEL_INTERNAL_H

#include "kernel_boot.h"

enum { COM1 = 0x3f8, PIT_HZ = 1193182 };

typedef enum BootPhase {
    BOOT_LONG_MODE, BOOT_SERIAL_READY, BOOT_VM_READY, BOOT_CLOCK_START, BOOT_CLOCK_READY,
    BOOT_AP_START, BOOT_AP_READY, BOOT_CPU_READY,
    BOOT_INIT_LOADED, BOOT_SHELL_LOADED, BOOT_PROMPT_READY, BOOT_PHASES
} BootPhase;

typedef enum BootUefiPhase {
    BOOT_PCI_START, BOOT_PCI_READY, BOOT_USB_START, BOOT_USB_CONTROLLER_READY,
    BOOT_USB_ROOT_RESET_TICKS, BOOT_USB_READY, BOOT_UEFI_PHASES
} BootUefiPhase;

_Noreturn void stop(u32 code);
bool guest_poweroff_supported(void);
#ifdef GREENFIELD_UEFI
bool uefi_identity_dma_allowed(void);
#endif
i64 platform_reboot(void);
_Noreturn void panic(const char *message);
void console_byte(u8 byte);
void console_output(u8 byte);
void console_hex(u64 value, u32 width);
void console_decimal(u32 value);
void serial_text(const char *text);
int console_read_ready(void);
bool console_take_interrupt(void);
void console_irq(bool enable);
void boot_ready(void);

#ifdef BOOT_TIMING
static inline u64 boot_stamp_now(void) { return boot_tsc(); }
void boot_mark(BootPhase phase);
#ifdef GREENFIELD_UEFI
void boot_uefi_mark(BootUefiPhase phase);
void boot_uefi_add(BootUefiPhase phase, u64 started);
#endif
#else
static inline u64 boot_stamp_now(void) { return 0; }
static inline void boot_mark(BootPhase phase) { (void)phase; }
static inline void boot_uefi_mark(BootUefiPhase phase) { (void)phase; }
static inline void boot_uefi_add(BootUefiPhase phase, u64 started) { (void)phase; (void)started; }
#endif

void interrupt_wait(void);
void interrupt_poll_unlocked(void);

extern u64 clock_scale;
#ifdef __x86_64__
static inline u64 clock_ns(void) {
    return boot_clock_ns(clock_scale);
}
#else
u64 clock_ns(void);
#endif

#endif
