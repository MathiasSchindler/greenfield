#ifndef GREENFIELD_LINUX_H
#define GREENFIELD_LINUX_H
#include "base.h"

#if defined(__x86_64__)
enum {
    SYS_READ = 0, SYS_WRITE = 1, SYS_CLOSE = 3, SYS_MMAP = 9, SYS_MPROTECT = 10, SYS_MUNMAP = 11,
    SYS_PREAD = 17, SYS_PWRITE = 18, SYS_MADVISE = 28, SYS_NANOSLEEP = 35,
    SYS_SOCKET = 41, SYS_CONNECT = 42, SYS_SENDTO = 44, SYS_RECVFROM = 45, SYS_SENDMSG = 46, SYS_BIND = 49,
    SYS_LISTEN = 50, SYS_GETSOCKNAME = 51, SYS_SETSOCKOPT = 54, SYS_FLOCK = 73, SYS_FSYNC = 74,
    SYS_FTRUNCATE = 77, SYS_GETTID = 186, SYS_FUTEX = 202, SYS_AFFINITY = 204,
    SYS_CLOCK = 228, SYS_EXIT_GROUP = 231, SYS_EPOLL_CTL = 233, SYS_OPENAT = 257, SYS_PPOLL = 271,
    SYS_EPOLL_PWAIT = 281, SYS_ACCEPT4 = 288, SYS_EPOLL_CREATE1 = 291, SYS_GETRANDOM = 318
};
static inline i64 sys6(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    register u64 r10 __asm__("r10") = d;
    register u64 r8 __asm__("r8") = e;
    register u64 r9 __asm__("r9") = f;
    u64 result;
    __asm__ volatile("syscall" : "=a"(result) :
                     "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) :
                     "rcx", "r11", "memory", "cc");
    return (i64)result;
}
#else
enum {
    SYS_EPOLL_CREATE1 = 20, SYS_EPOLL_CTL = 21, SYS_EPOLL_PWAIT = 22, SYS_FLOCK = 32,
    SYS_FTRUNCATE = 46, SYS_OPENAT = 56, SYS_CLOSE = 57, SYS_READ = 63, SYS_WRITE = 64,
    SYS_PREAD = 67, SYS_PWRITE = 68, SYS_PPOLL = 73, SYS_FSYNC = 82, SYS_EXIT_GROUP = 94,
    SYS_FUTEX = 98, SYS_NANOSLEEP = 101, SYS_CLOCK = 113, SYS_AFFINITY = 123,
    SYS_GETTID = 178, SYS_SOCKET = 198, SYS_BIND = 200, SYS_LISTEN = 201, SYS_CONNECT = 203,
    SYS_GETSOCKNAME = 204, SYS_SENDTO = 206, SYS_RECVFROM = 207, SYS_SETSOCKOPT = 208, SYS_SENDMSG = 211,
    SYS_MUNMAP = 215, SYS_MMAP = 222, SYS_MPROTECT = 226, SYS_MADVISE = 233,
    SYS_ACCEPT4 = 242, SYS_GETRANDOM = 278
};
static inline i64 sys6(u64 n, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    register u64 x0 __asm__("x0") = a;
    register u64 x1 __asm__("x1") = b;
    register u64 x2 __asm__("x2") = c;
    register u64 x3 __asm__("x3") = d;
    register u64 x4 __asm__("x4") = e;
    register u64 x5 __asm__("x5") = f;
    register u64 x8 __asm__("x8") = n;
    __asm__ volatile("svc #0" : "+r"(x0) :
                     "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) :
                     "memory", "cc");
    return (i64)x0;
}
#endif

#endif
