#ifndef GREENFIELD_KERNEL_INTERNAL_H
#define GREENFIELD_KERNEL_INTERNAL_H

#include "kernel_boot.h"

enum { COM1 = 0x3f8, PIT_HZ = 1193182 };

typedef enum BootPhase {
    BOOT_LONG_MODE, BOOT_SERIAL_READY, BOOT_VM_READY, BOOT_CPU_READY,
    BOOT_INIT_LOADED, BOOT_SHELL_LOADED, BOOT_PROMPT_READY, BOOT_PHASES
} BootPhase;

_Noreturn void stop(u32 code);
bool guest_poweroff_supported(void);
i64 platform_reboot(void);
_Noreturn void panic(const char *message);
void console_byte(u8 byte);
void serial_text(const char *text);
int console_read_ready(void);
void console_irq(bool enable);

#ifdef BOOT_TIMING
void boot_mark(BootPhase phase);
void boot_ready(void);
#else
static inline void boot_mark(BootPhase phase) { (void)phase; }
static inline void boot_ready(void) {}
#endif

static inline void interrupt_wait(void) {
    __asm__ volatile("sti; hlt; cli" ::: "memory");
}

extern u64 clock_scale;
static inline u64 clock_ns(void) {
    return boot_clock_ns(clock_scale);
}

#endif
