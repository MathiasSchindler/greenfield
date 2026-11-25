#ifndef GREENFIELD_BASE_H
#define GREENFIELD_BASE_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;
typedef long long i64;
typedef __SIZE_TYPE__ usize;
typedef _Bool bool;
#define true ((_Bool)1)
#define false ((_Bool)0)

#define KiB ((usize)1024)
#define MiB (1024 * KiB)
#define GiB (1024 * MiB)
#define VM_GRANULE (64 * KiB)
#define USIZE_MAX ((usize)-1)
#define WORKERS_MAX 256u

#if defined(__x86_64__) || defined(__wasm64__)
#define CACHE_LINE 64
#elif defined(__aarch64__)
#define CACHE_LINE 128
#else
#error Unsupported architecture
#endif

#define load(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define load_relaxed(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define store(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define fetch_add(p, v) __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define fetch_sub(p, v) __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define cas(p, e, v) __atomic_compare_exchange_n((p), (e), (v), 0, \
                                               __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

_Static_assert(sizeof(usize) == 8 && sizeof(u64) == 8, "64-bit targets only");
#if !defined(__wasm64__)
_Static_assert(__atomic_always_lock_free(4, 0), "inline word atomics required");
_Static_assert(__atomic_always_lock_free(8, 0), "inline pointer atomics required");
#endif

typedef struct Arena Arena;
typedef struct Ctx {
    u32 worker;
    Arena *scratch[2];
} Ctx;

static inline void cpu_relax(void) {
#if defined(__x86_64__)
    __asm__ volatile("pause");
#elif defined(__aarch64__)
    __asm__ volatile("isb");
#endif
}

static inline usize min_size(usize a, usize b) { return a < b ? a : b; }
static inline usize max_size(usize a, usize b) { return a > b ? a : b; }
static inline bool power_of_two(usize n) { return n && !(n & (n - 1)); }
static inline bool round_size(usize n, usize align, usize *out) {
    usize sum;
    if (__builtin_add_overflow(n, align - 1, &sum)) return false;
    *out = sum & ~(align - 1);
    return true;
}

void *memcpy(void *restrict dst, const void *restrict src, usize n);
void *memmove(void *dst, const void *src, usize n);
void *memset(void *dst, int value, usize n);
int memcmp(const void *a, const void *b, usize n);

#if defined(__APPLE__)
extern u64 __stack_chk_guard __attribute__((visibility("hidden")));
#endif

_Noreturn void process_exit(i32 status);
_Noreturn void die(const char *message);
_Noreturn void die_os(const char *operation, u32 error);
void warn(const char *message);
void warn_os(const char *operation, u32 error);
void write_all(u32 fd, const void *data, usize size);
u64 time_ns(void);
void sleep_ns(u64 ns);
bool text_equal(const char *a, const char *b);
usize parse_size(const char *text, const char *error);

typedef struct Out {
    char data[512];
    usize used;
} Out;
void out_text(Out *o, const char *text);
void out_u64(Out *o, u64 value);
void out_char(Out *o, char c);
void out_flush(Out *o, u32 fd);

/* Keep application frames separate from unprotected canary initialization. */
__attribute__((noinline)) int tool_main(Ctx *c, int argc, char **argv);

#endif
