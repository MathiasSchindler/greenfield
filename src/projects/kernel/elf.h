#ifndef GREENFIELD_KERNEL_ELF_H
#define GREENFIELD_KERNEL_ELF_H

#include "base.h"

enum {
    PAGE = 4096, LARGE_PAGE = 2 * 1024 * 1024, USER_IMAGE = 1024 * 1024 * 1024,
    USER_PAGES = 256, USER_LIMIT = USER_IMAGE + USER_PAGES * PAGE,
    USER_STACK_PAGES = 16, USER_STACK = USER_LIMIT + PAGE,
    USER_STACK_TOP = USER_STACK + USER_STACK_PAGES * PAGE,
    USER_ARGS = USER_STACK_TOP + PAGE, ELF_SEGMENTS = 8
};

#define USER_HEAP (4ull << 40)
#define USER_HEAP_LIMIT (128ull << 40)
#define USER_THREAD_BASE (32ull << 30)
enum { USER_THREAD_STACK = 8 * MiB, USER_THREAD_STRIDE = USER_THREAD_STACK + LARGE_PAGE };
#define USER_THREAD_SLOTS BOOT_MAX_CPUS
#define USER_THREAD_END (USER_THREAD_BASE + (u64)USER_THREAD_SLOTS * USER_THREAD_STRIDE)

typedef struct ElfLoad {
    usize addr, off, filesz, memsz;
    bool write, exec;
} ElfLoad;

typedef struct ElfProgram {
    usize entry, count;
    ElfLoad load[ELF_SEGMENTS];
} ElfProgram;

bool elf_decode(const u8 *bytes, usize size, ElfProgram *program);

#endif
