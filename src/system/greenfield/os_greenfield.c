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
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_SSH)
    u32 a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(c & (1u << 30))) return -1;
    usize written = 0;
    while (written < len) {
        u64 word;
        u8 ok = 0;
        for (u32 attempt = 0; attempt < 10 && !ok; attempt++) {
            __asm__ volatile("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
        }
        if (!ok) {
            for (usize i = 0; i < written; i++) ((volatile u8 *)out)[i] = 0;
            return -1;
        }
        for (usize i = 0, n = min_size(len - written, sizeof word); i < n; i++) {
            out[written++] = (u8)word;
            word >>= 8;
        }
    }
    return 0;
#else
    (void)out;
    (void)len;
    return -1;
#endif
}
