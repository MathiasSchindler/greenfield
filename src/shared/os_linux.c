#include "memory.h"
#include "platform.h"
#include "linux.h"

#if !defined(__linux__)
#error This backend requires a Linux target
#endif

static bool failed(i64 r) { return (u64)r >= (u64)-4095; }

int platform_random_bytes(u8 *out, usize len) {
    while (len) {
        i64 n = sys6(SYS_GETRANDOM, (usize)out, min_size(len, 256), 0, 0, 0, 0);
        if (n == -4) continue;
        if (n <= 0) return -1;
        out += (usize)n;
        len -= (usize)n;
    }
    return 0;
}

u64 platform_thread_id(void) {
    i64 r = sys6(SYS_GETTID, 0, 0, 0, 0, 0, 0);
    if (failed(r)) die_os("gettid", (u32)-r);
    return (u64)r;
}

_Noreturn void process_exit(i32 status) {
    sys6(SYS_EXIT_GROUP, (u32)status, 0, 0, 0, 0, 0);
    __builtin_trap();
}

i64 platform_read_stdin(void *buf, usize size) {
    i64 r;
    do r = sys6(SYS_READ, 0, (usize)buf, size, 0, 0, 0); while (r == -4);
    return r;
}

void write_all(u32 fd, const void *data, usize size) {
    const u8 *p = data;
    while (size) {
        i64 n = sys6(SYS_WRITE, fd, (usize)p, size, 0, 0, 0);
        if (n == -4) continue;
        if (n <= 0) {
            if (fd != 2) {
                static const char message[] = "fatal: output write failed\n";
                sys6(SYS_WRITE, 2, (usize)message, sizeof message - 1, 0, 0, 0);
            }
            process_exit(74);
        }
        p += (usize)n;
        size -= (usize)n;
    }
}

static void unmap_raw(void *p, usize size) {
    i64 r = sys6(SYS_MUNMAP, (usize)p, size, 0, 0, 0, 0);
    if (failed(r)) die_os("munmap", (u32)-r);
}

static void check_range(void *p, usize size) {
    if (!p || ((usize)p & (VM_GRANULE - 1)) ||
        size == 0 || (size & (VM_GRANULE - 1)) ||
        (usize)p > USIZE_MAX - size)
        die("VM: invalid range");
}

void *vm_reserve(usize size) {
    if (!size || (size & (VM_GRANULE - 1))) die("vm_reserve: invalid size");
    usize align = size >= 2 * MiB ? 2 * MiB : VM_GRANULE;
    usize total;
    if (__builtin_add_overflow(size, align, &total)) return 0;
    i64 r = sys6(SYS_MMAP, 0, total, 0, 0x4022, (u64)-1, 0);
    if (failed(r)) return 0;
    usize raw = (usize)r, base = (raw + align - 1) & ~(align - 1);
    if (base != raw) unmap_raw((void *)raw, base - raw);
    if (raw + total != base + size)
        unmap_raw((void *)(base + size), raw + total - base - size);
    return (void *)base;
}

void vm_decommit(void *p, usize size) {
    check_range(p, size);
    i64 r = sys6(SYS_MMAP, (usize)p, size, 0, 0x4032, (u64)-1, 0);
    if (failed(r)) die_os("decommit mmap", (u32)-r);
    if ((usize)r != (usize)p) die("decommit mmap returned a different address");
}

bool vm_commit(void *p, usize size) {
    check_range(p, size);
    i64 r = sys6(SYS_MPROTECT, (usize)p, size, 3, 0, 0, 0);
    if (!failed(r)) return true;
    vm_decommit(p, size);
    return false;
}

void vm_release(void *p, usize size) {
    check_range(p, size);
    unmap_raw(p, size);
}

void vm_advise_huge(void *p, usize size) {
    check_range(p, size);
    /* Advice is optional; failure does not alter accessibility or ownership. */
    (void)sys6(SYS_MADVISE, (usize)p, size, 14, 0, 0, 0);
}

typedef struct Timespec { i64 sec, nsec; } Timespec;

bool platform_stdin_ready(void) {
    for (;;) {
        struct { i32 fd; short events, returned; } input = {0, 1, 0};
        Timespec timeout = {0};
        i64 r = sys6(SYS_PPOLL, (usize)&input, 1, (usize)&timeout, 0, 0, 0);
        if (r == -4) continue;
        if (failed(r)) die_os("poll stdin", (u32)-r);
        if (input.returned & 32) die("poll stdin: invalid descriptor");
        return r != 0;
    }
}

u64 platform_unix_seconds(void) {
    Timespec t = {-1, -1};
    i64 r = sys6(SYS_CLOCK, 0, (usize)&t, 0, 0, 0, 0);
    if (failed(r)) die_os("clock_gettime realtime", (u32)-r);
    if (r || t.sec < 0) die("invalid host wall clock");
    return (u64)t.sec;
}

u64 time_ns(void) {
    Timespec t = {-1, -1};
    i64 r = sys6(SYS_CLOCK, 4, (usize)&t, 0, 0, 0, 0);
    if (failed(r)) die_os("clock_gettime", (u32)-r);
    if (r || t.sec < 0 || t.nsec < 0 || t.nsec >= 1000000000)
        die("clock_gettime returned invalid output");
    return (u64)t.sec * 1000000000ull + (u64)t.nsec;
}

void sleep_ns(u64 ns) {
    Timespec t = {(i64)(ns / 1000000000ull), (i64)(ns % 1000000000ull)};
    for (;;) {
        Timespec left = {-1, -1};
        i64 r = sys6(SYS_NANOSLEEP, (usize)&t, (usize)&left, 0, 0, 0, 0);
        if (!failed(r)) return;
        if (r != -4) die_os("nanosleep", (u32)-r);
        if (left.sec < 0 || left.nsec < 0 || left.nsec >= 1000000000)
            die("nanosleep returned invalid remaining time");
        t = left;
    }
}

void wait32(u32 *addr, u32 expected) {
    i64 r = sys6(SYS_FUTEX, (usize)addr, 128, expected, 0, 0, 0);
    if (failed(r) && r != -4 && r != -11) die_os("futex wait", (u32)-r);
}

static void wake(u32 *addr, u32 count) {
    i64 r = sys6(SYS_FUTEX, (usize)addr, 129, count, 0, 0, 0);
    if (failed(r)) die_os("futex wake", (u32)-r);
}
void wake_one(u32 *addr) { wake(addr, 1); }
void wake_all(u32 *addr) { wake(addr, 0x7fffffffu); }

typedef struct CloneArgs {
    u64 flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
} CloneArgs;
extern i64 thread_clone(CloneArgs *args, usize size);

bool thread_start(void (*entry)(void *), void *arg) {
    usize size = VM_GRANULE + 8 * MiB;
    u8 *base = vm_reserve(size);
    if (!base) { warn("worker stack reservation failed (check RLIMIT_AS)"); return false; }
    if (!vm_commit(base + VM_GRANULE, 8 * MiB)) {
        vm_release(base, size);
        warn("worker stack commit failed");
        return false;
    }
    u64 *top = (u64 *)(base + size);
    top[-2] = (usize)entry;
    top[-1] = (usize)arg;
    CloneArgs args = {0};
    args.flags = 0x50f00;
    args.stack = (usize)(base + VM_GRANULE);
    args.stack_size = 8 * MiB - 16;
    i64 r = thread_clone(&args, sizeof args);
    if (r > 0) return true;
    vm_release(base, size);
    warn_os("clone3; executor width reduced", (u32)-r);
    return false;
}

static char **environment;
u64 __stack_chk_guard;

typedef struct Dynamic { u64 tag, value; } Dynamic;
typedef struct Rela { u64 offset, info; i64 addend; } Rela;
typedef struct ElfHeader {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ElfHeader;
typedef struct ProgramHeader {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
} ProgramHeader;
extern u8 __ehdr_start[] __attribute__((visibility("hidden")));
extern u8 _end[] __attribute__((visibility("hidden")));
extern Dynamic _DYNAMIC[] __attribute__((visibility("hidden")));
_Static_assert(sizeof(ElfHeader) == 64 && sizeof(ProgramHeader) == 56, "ELF64 layout");

__attribute__((noinline, no_stack_protector))
bool runtime_relocate(void) {
    usize base = (usize)__ehdr_start, end = (usize)_end;
    usize offset = 0, bytes = 0, stride = sizeof(Rela);
    for (Dynamic *d = _DYNAMIC; d->tag; d++) {
        if (d->tag == 7) offset = d->value;
        if (d->tag == 8) bytes = d->value;
        if (d->tag == 9) stride = d->value;
        if (d->tag == 1 || d->tag == 17 || d->tag == 23 || d->tag == 36) return false;
    }
    if (stride != sizeof(Rela) || bytes % sizeof(Rela) ||
        offset > end - base || bytes > end - base - offset) return false;
    const Rela *records = (const Rela *)(base + offset);
    for (usize i = 0; i < bytes / sizeof(Rela); i++) {
        const Rela *r = records + i;
#if defined(__x86_64__)
        if (r->info != 8) return false;
#else
        if (r->info != 1027) return false;
#endif
        if (r->offset > end - base - sizeof(usize) || (r->offset & 7)) return false;
        *(usize *)(base + r->offset) = base + (usize)r->addend;
    }
    return true;
}

__attribute__((noreturn, no_stack_protector))
void runtime_bootstrap_failure(void) {
    static const char message[] = "fatal: unsupported static PIE relocations\n";
    sys6(SYS_WRITE, 2, (usize)message, sizeof message - 1, 0, 0, 0);
    process_exit(1);
}

static void seal_relro(usize page_size) {
    if (!power_of_two(page_size) || page_size < 4096 || page_size > VM_GRANULE)
        die("unsupported ELF page size");
    const ElfHeader *header = (const ElfHeader *)__ehdr_start;
    if (header->phentsize != sizeof(ProgramHeader)) die("invalid ELF program headers");
    const ProgramHeader *ph = (const ProgramHeader *)(__ehdr_start + header->phoff);
    for (u32 i = 0; i < header->phnum; i++) {
        if (ph[i].type != 0x6474e552 || !ph[i].memsz) continue;
        usize lo = (usize)__ehdr_start + ph[i].vaddr, hi;
        if (!round_size(lo + ph[i].memsz, page_size, &hi)) die("invalid ELF RELRO range");
        lo &= ~(page_size - 1);
        i64 r = sys6(SYS_MPROTECT, lo, hi - lo, 1, 0, 0, 0);
        if (failed(r)) die_os("ELF RELRO mprotect", (u32)-r);
    }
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
    u64 mask[1024] = {0};
    i64 r = sys6(SYS_AFFINITY, 0, sizeof mask, (usize)mask, 0, 0, 0);
    if (failed(r)) die_os("sched_getaffinity", (u32)-r);
    u32 count = 0;
    for (usize i = 0; i < (usize)r / sizeof *mask; i++)
        count += (u32)__builtin_popcountll(mask[i]);
    if (!count) die("sched_getaffinity returned an empty mask");
    return count < WORKERS_MAX ? count : WORKERS_MAX;
}

__attribute__((no_stack_protector, noreturn))
void runtime_entry(usize *stack) {
    usize argc = *stack;
    char **argv = (char **)(stack + 1);
    environment = argv + argc + 1;
    char **end = environment;
    while (*end) end++;
    usize *aux = (usize *)(end + 1);
    usize page_size = 0;
    for (; aux[0]; aux += 2) {
        if (aux[0] == 6) page_size = aux[1];
        if (aux[0] == 25) {
            const u8 *random = (const u8 *)aux[1];
            u64 guard = 0;
            for (u32 i = 0; i < 8; i++) guard |= (u64)random[i] << (8 * i);
            __stack_chk_guard = guard;
        }
    }
    if (!__stack_chk_guard || argc > 0x7fffffffu) {
        static const char message[] = "fatal: invalid startup stack or AT_RANDOM\n";
        sys6(SYS_WRITE, 2, (usize)message, sizeof message - 1, 0, 0, 0);
        process_exit(1);
    }
    seal_relro(page_size);
    Ctx main_ctx = {0};
    process_exit(tool_main(&main_ctx, (int)argc, argv));
}
