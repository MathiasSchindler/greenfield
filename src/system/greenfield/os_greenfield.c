#include "kernel_boot.h"
#include "memory.h"
#include "platform.h"

_Noreturn void process_exit(i32 status) {
    boot_exit((u32)status & 255u);
}

void write_all(u32 fd, const void *buf, usize size) {
    const u8 *p = buf;
    while (size) {
        usize n = min_size(size, 256);
        if (boot_call(fd == 2 ? BOOT_ERROR : BOOT_WRITE, (usize)p, n) != (i64)n)
            process_exit(74);
        p += n;
        size -= n;
    }
}

void *vm_reserve(usize size) {
    i64 addr = boot_call(BOOT_VM_RESERVE, 0, size);
    return addr < 0 ? 0 : (void *)(usize)addr;
}

bool vm_commit(void *p, usize size) {
    return boot_call(BOOT_VM_COMMIT, (usize)p, size) == 0;
}

void vm_decommit(void *p, usize size) {
    if (boot_call(BOOT_VM_DECOMMIT, (usize)p, size)) die("guest decommit failed");
}

void vm_release(void *p, usize size) {
    if (boot_call(BOOT_VM_RELEASE, (usize)p, size)) die("guest release failed");
}

void vm_advise_huge(void *p, usize size) { (void)p; (void)size; }

u64 time_ns(void) {
    static u64 cached;
    u64 scale = load_relaxed(&cached);
    if (!scale) {
        i64 result = boot_call(BOOT_CLOCK_SCALE, 0, 0);
        if (result <= 0) die("guest clock unavailable");
        scale = (u64)result;
        store_release(&cached, scale);
    }
    return boot_clock_ns(scale);
}

int platform_random_bytes(u8 *out, usize len) {
    usize written = 0;
    while (written < len) {
        usize n = min_size(len - written, BOOT_RANDOM_MAX);
        if (boot_call(BOOT_RANDOM, (usize)(out + written), n)) {
            for (usize i = 0; i < written; i++) ((volatile u8 *)out)[i] = 0;
            return -1;
        }

        written += n;
    }
    return 0;
}

u32 platform_width(void) {
    BootCpuInfo info;
    if (boot_call(BOOT_CPU_INFO, (usize)&info, sizeof info) ||
        !info.online || info.online > BOOT_MAX_CPUS) die("guest CPU topology unavailable");
    return info.online;
}

bool thread_start(void (*entry)(void *), void *arg) {
    BootThread request = {.entry = (usize)entry, .arg = (usize)arg, .cpu = BOOT_THREAD_ANY};
    return boot_call(BOOT_THREAD_START, (usize)&request, sizeof request) == 0;
}

void wait32(u32 *addr, u32 expected) { (void)boot_call(BOOT_WAIT32, (usize)addr, expected); }
void wake_one(u32 *addr) { (void)boot_call(BOOT_WAKE_ONE, (usize)addr, 0); }
void wake_all(u32 *addr) { (void)boot_call(BOOT_WAKE_ALL, (usize)addr, 0); }

void sleep_ns(u64 ns) {
    if (!ns) return;
    u64 ms = ns / 1000000 + (ns % 1000000 != 0);
    while (ms) {
        u64 step = min_size(ms, 5000);
        if (boot_call(BOOT_SLEEP, step, 0)) die("guest sleep failed");
        ms -= step;
    }
}
