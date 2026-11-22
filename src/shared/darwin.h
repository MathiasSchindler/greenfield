#ifndef GREENFIELD_DARWIN_H
#define GREENFIELD_DARWIN_H
#include "base.h"

/* Darwin's private ABI, isolated here; errors are normalized to -errno. */
static inline i64 darwin_raw_call7(u64 number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    register u64 x0 __asm__("x0") = a, x1 __asm__("x1") = b;
    register u64 x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    register u64 x4 __asm__("x4") = e, x5 __asm__("x5") = f;
    register u64 x6 __asm__("x6") = g;
    register u64 x16 __asm__("x16") = number;
    __asm__ volatile("svc #0x80\n\tcneg x0, x0, cs"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x16)
        : : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
            "x17", "memory", "cc");
    return (i64)x0;
}
#ifdef RT_DIAGNOSTICS
i64 diagnostics_call7(u64 number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g);
#define darwin_call7 diagnostics_call7
#else
#define darwin_call7 darwin_raw_call7
#endif
static inline i64 darwin_call(u64 number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    return darwin_call7(number,a,b,c,d,e,f,0);
}

enum {
    D_EXIT = 1, D_READ = 3, D_WRITE = 4, D_OPEN = 5, D_CLOSE = 6, D_UNLINK = 10,
    D_ACCEPT = 30, D_GETSOCKNAME = 32,
    D_MUNMAP = 73, D_MPROTECT = 74, D_FCNTL = 92, D_FSYNC = 95,
    D_SOCKET = 97, D_CONNECT = 98, D_BIND = 104, D_LISTEN = 106, D_GETTIMEOFDAY = 116, D_WRITEV = 121, D_RENAME = 128,
    D_PREAD = 153, D_PWRITE = 154,
    D_MMAP = 197, D_LSEEK = 199, D_FTRUNCATE = 201, D_SYSCTL = 202, D_SYSCTLBYNAME = 274,
    D_THREAD_CREATE = 360, D_KQUEUE = 362, D_KEVENT = 363,
    D_THREAD_REGISTER = 366, D_THREAD_ID = 372,
    D_GETENTROPY = 500, D_ULOCK_WAIT = 515, D_ULOCK_WAKE = 516,
    D_FCHMOD = 124, D_GETPID = 20, D_SELECT = 93
};

#endif
