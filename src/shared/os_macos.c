#include "memory.h"
#include "platform.h"
#include "darwin.h"
#include "diagnostics.h"

#if !defined(__APPLE__) || !defined(__aarch64__)
#error macOS ARM64 backend only
#endif

static char **environment;
static u64 counter_hz;
u64 __stack_chk_guard;

int platform_random_bytes(u8 *out, usize len) {
    while (len) {
        usize chunk = min_size(len, 256);
        i64 r = darwin_call(D_GETENTROPY, (usize)out, chunk, 0, 0, 0, 0);
        if (r == -4) continue;
        if (r) return -1;
        out += chunk;
        len -= chunk;
    }
    return 0;
}

_Noreturn void process_exit(i32 status) {
    darwin_call(D_EXIT, (u32)status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

i64 platform_read_stdin(void *buf, usize size) {
    i64 r;
    do r = darwin_call(D_READ, 0, (usize)buf, size, 0, 0, 0); while (r == -4);
    return r;
}

bool platform_stdin_ready(void) {
    for (;;) {
        u32 input[32] = {1};
        struct { i64 sec; i32 usec; i32 pad; } timeout = {0};
        i64 r = darwin_call(D_SELECT, 1, (usize)input, 0, 0, (usize)&timeout, 0);
        if (r == -4) continue;
        if (r < 0) die_os("select stdin", (u32)-r);
        return r != 0;
    }
}

u64 platform_unix_seconds(void) {
    struct { i64 sec; i32 usec; i32 pad; } t = {.sec = -1};
    i64 r = darwin_call(D_GETTIMEOFDAY, (usize)&t, 0, 0, 0, 0, 0);
    if (r < 0) die_os("gettimeofday", (u32)-r);
    if (r || t.sec < 0) die("invalid host wall clock");
    return (u64)t.sec;
}

void write_all(u32 fd, const void *data, usize size) {
    const u8 *p = data;
    while (size) {
        i64 n = darwin_call(D_WRITE, fd, (usize)p, size, 0, 0, 0);
        if (n == -4) continue;
        if (n <= 0) {
            static const char message[] = "fatal: write failed\n";
            if (fd != 2) darwin_call(D_WRITE, 2, (usize)message, sizeof message-1, 0, 0, 0);
            process_exit(74);
        }
        p += (usize)n;
        size -= (usize)n;
    }
}

static void check_range(void *p, usize size) {
    if (!p || ((usize)p & (VM_GRANULE - 1)) || !size ||
        (size & (VM_GRANULE - 1)) || (usize)p > USIZE_MAX - size)
        die("VM: invalid range");
}

static void unmap_raw(void *p, usize n) {
    i64 r = darwin_call(D_MUNMAP, (usize)p, n, 0, 0, 0, 0);
    if (r < 0) die_os("munmap", (u32)-r);
}

void *vm_reserve(usize size) {
    if (!size || (size & (VM_GRANULE - 1))) die("vm_reserve: invalid size");
    usize total;
    if (__builtin_add_overflow(size, VM_GRANULE, &total)) return 0;
    i64 r = darwin_call(D_MMAP, 0, size, 0, 0x1002, (u64)-1, 0);
    if (r < 0) return 0;
    if (!((usize)r & (VM_GRANULE - 1))) return (void *)(usize)r;
    unmap_raw((void *)(usize)r, size);
    r = darwin_call(D_MMAP, 0, total, 0, 0x1002, (u64)-1, 0);
    if (r < 0) return 0;
    usize raw = (usize)r, base = (raw + VM_GRANULE - 1) & ~(VM_GRANULE - 1);
    if (base > raw) unmap_raw((void *)raw, base - raw);
    if (raw + total > base + size)
        unmap_raw((void *)(base + size), raw + total - base - size);
    return (void *)base;
}

void vm_decommit(void *p, usize size) {
    check_range(p, size);
    i64 r = darwin_call(D_MMAP, (usize)p, size, 0, 0x1012, (u64)-1, 0);
    if (r < 0) die_os("decommit mmap", (u32)-r);
    if ((usize)r != (usize)p) die("decommit mmap returned a different address");
}

bool vm_commit(void *p, usize size) {
    check_range(p, size);
    i64 r = darwin_call(D_MPROTECT, (usize)p, size, 3, 0, 0, 0);
    if (r >= 0) return true;
    vm_decommit(p, size);
    return false;
}

void vm_release(void *p, usize size) { check_range(p, size); unmap_raw(p, size); }
void vm_advise_huge(void *p, usize size) { (void)p; (void)size; }

u64 platform_thread_id(void) {
    i64 r = darwin_call(D_THREAD_ID, 0, 0, 0, 0, 0, 0);
    if (r < 0) die_os("thread_selfid", (u32)-r);
    return (u64)r;
}

u64 time_ns(void) {
    u64 ticks;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks) : : "memory");
    return ticks / counter_hz * 1000000000ull +
           ticks % counter_hz * 1000000000ull / counter_hz;
}

void sleep_ns(u64 ns) {
    /* select's timeout is an input/output timeval; retry against a deadline. */
    u64 deadline = time_ns() + ns;
    for (;;) {
        u64 now = time_ns();
        if (now >= deadline) return;
        u64 left = deadline - now;
        struct { i64 sec; i32 usec; i32 pad; } tv = {
            (i64)(left / 1000000000ull), (i32)((left % 1000000000ull + 999) / 1000), 0};
        if (tv.usec == 1000000) { tv.sec++; tv.usec = 0; }
        i64 r = darwin_call(D_SELECT, 0, 0, 0, 0, (usize)&tv, 0);
        if (r < 0 && r != -4) die_os("select sleep", (u32)-r);
    }
}

void wait32(u32 *addr, u32 expected) {
    i64 r = darwin_call(D_ULOCK_WAIT, 1, (usize)addr, expected, 0, 0, 0);
    if (r < 0 && r != -4 && r != -14 && r != -16)
        die_os("ulock wait", (u32)-r);
}
static void wake(u32 *addr, bool all) {
    i64 r = darwin_call(D_ULOCK_WAKE, all ? 0x101 : 1, (usize)addr, 0, 0, 0, 0);
    if (r < 0 && r != -2) die_os("ulock wake", (u32)-r);
}
void wake_one(u32 *addr) { wake(addr, false); }
void wake_all(u32 *addr) { wake(addr, true); }

static bool workers_override(void) {
    for (char **e = environment; *e; e++)
        if ((*e)[0] == 'W' && (*e)[1] == 'O' && (*e)[2] == 'R' && (*e)[3] == 'K' &&
            (*e)[4] == 'E' && (*e)[5] == 'R' && (*e)[6] == 'S' && (*e)[7] == '=') return true;
    return false;
}

static void sysctl_name(const char *name, void *out, usize *size) {
    usize len = 0;
    while (name[len]) len++;
    i64 r = darwin_call(D_SYSCTLBYNAME, (usize)name, len, (usize)out, (usize)size, 0, 0);
    if (r < 0) die_os("sysctlbyname", (u32)-r);
}

u32 platform_width(void) {
    for (char **e = environment; *e; e++) {
        static const char key[] = "WORKERS=";
        usize i = 0;
        while (key[i] && key[i] == (*e)[i]) i++;
        if (!key[i]) {
            usize n = parse_size(*e + i, "WORKERS must be an unsigned decimal integer");
            return (u32)min_size(max_size(n, 1), WORKERS_MAX);
        }
    }
    u32 count = 0;
    usize size = sizeof count;
    sysctl_name("hw.logicalcpu", &count, &size);
    if (size != sizeof count || !count) die("invalid hw.logicalcpu");
    return (u32)min_size(count, WORKERS_MAX);
}

extern void darwin_thread_entry(void) __attribute__((visibility("hidden")));
extern void darwin_workqueue_entry(void) __attribute__((visibility("hidden")));
static u32 registration;
static usize pthread_signature_token;

static bool existing_pthread_layout(void) {
    usize tsd;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tsd));
    if (!tsd || (tsd & 15)) return false;
    usize self = *(usize *)tsd;
    if (!self || (self & 15) || self > USIZE_MAX - 0xe0 || self + 0xe0 != tsd) return false;
    usize signature = *(usize *)self;
    if (!signature) return false;
    pthread_signature_token = signature ^ self;
    return true;
}

static void block_pointer(u8 *block, usize offset, usize value) {
    memcpy(block + offset, &value, sizeof value);
}

static void prepare_pthread(u8 *block, u8 *base, usize size,
                            void (*entry)(void *), void *arg) {
    /* Existing-registration layout follows newos (CC0), tested Darwin only. */
    block_pointer(block, 0, (usize)block ^ pthread_signature_token);
    block_pointer(block, 144, (usize)entry);
    block_pointer(block, 152, (usize)arg);
    block_pointer(block, 176, (usize)block);
    block_pointer(block, 184, (usize)base + VM_GRANULE);
    block_pointer(block, 192, (usize)base);
    block_pointer(block, 200, size);
    block_pointer(block, 208, VM_GRANULE);
    block_pointer(block, 0xe0, (usize)block);
    block_pointer(block, 0xe8, (usize)block + 172);
}

bool thread_start(void (*entry)(void *), void *arg) {
    if (!registration) {
        char release[64] = {0};
        usize length = sizeof release;
        sysctl_name("kern.osrelease", release, &length);
        u32 major = 0;
        for (u32 i = 0; i < 3 && release[i] >= '0' && release[i] <= '9'; i++)
            major = major * 10 + (u32)(release[i] - '0');
        if (major != 27 && !workers_override()) {
            warn("untested Darwin thread ABI; serial fallback (WORKERS explicitly overrides)");
            return false;
        }
        /* Registration layout adapted from newos (CC0), private Darwin ABI. */
        u32 data[14] = {0};
        data[0] = 0x38; data[2] = 0xa0; data[6] = 0xe0;
        data[7] = 0x28; data[8] = 0x18; data[12] = 0x188; data[13] = 0x3c0;
        i64 r = darwin_call7(D_THREAD_REGISTER, (usize)darwin_thread_entry,
                           (usize)darwin_workqueue_entry,
                           0x18e0, (usize)data, sizeof data, 0xa0, 0);
        if (r >= 0) registration = 1;
        else if (r == -22 && existing_pthread_layout()) registration = 2;
        else { warn_os("bsdthread_register; serial fallback", (u32)-r); return false; }
    }
    usize size = 8 * MiB + 2 * VM_GRANULE;
    u8 *base = vm_reserve(size);
    if (!base) { warn("worker stack reservation failed"); return false; }
    if (!vm_commit(base + VM_GRANULE, size - VM_GRANULE)) {
        vm_release(base, size);
        warn("worker stack commit failed");
        return false;
    }
    u8 *block = base + VM_GRANULE + 8 * MiB;
    if (registration == 2) prepare_pthread(block, base, size, entry, arg);
    i64 r = darwin_call(D_THREAD_CREATE, (usize)entry, (usize)arg,
                       (usize)block, (usize)block, 0x01000000, 0);
    if (r >= 0) return true;
    vm_release(base, size);
    warn_os("bsdthread_create; executor width reduced", (u32)-r);
    return false;
}

__attribute__((noreturn, no_stack_protector, no_profile_instrument_function))
void runtime_entry(int argc, char **argv, char **env) {
    environment = env;
    i64 r = darwin_raw_call7(D_GETENTROPY, (usize)&__stack_chk_guard, sizeof __stack_chk_guard, 0, 0, 0, 0, 0);
    if (r < 0 || !__stack_chk_guard) {
        static const char message[] = "fatal: getentropy startup failure\n";
        darwin_call(D_WRITE, 2, (usize)message, sizeof message - 1, 0, 0, 0);
        process_exit(1);
    }
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(counter_hz));
    if (!counter_hz || counter_hz > 1000000000ull) die("unsupported hardware timer frequency");
    Ctx c = {0};
    diagnostics_init(env);
    i32 status=tool_main(&c, argc, argv);
    diagnostics_finish(status);
#ifdef RT_PGO_GENERATE
    if (!status) {
        extern void profile_dump(char **env);
        profile_dump(env);
    }
#endif
    process_exit(status);
}
