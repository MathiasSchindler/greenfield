#ifndef GREENFIELD_USERLAND_COMMANDS_H
#define GREENFIELD_USERLAND_COMMANDS_H

#include "kernel_boot.h"

static inline void command_write(const void *p, usize len) {
    while (len) {
        usize n = min_size(len, 256);
        if (boot_call(BOOT_WRITE, (usize)p, n) != (i64)n) {
            BOOT_WARN("cannot write output\n");
            boot_exit(1);
        }
        p = (const u8 *)p + n;
        len -= n;
    }
}

static inline void command_decimal(u64 value) {
    char digits[20];
    usize n = sizeof digits;
    do { digits[--n] = (char)('0' + value % 10); } while (value /= 10);
    command_write(digits + n, sizeof digits - n);
}

static inline void command_hex(u32 value, u32 width) {
    static const char hex[] = "0123456789abcdef";
    char digits[8];
    for (u32 i = width; i;) {
        digits[--i] = hex[value & 15];
        value >>= 4;
    }
    command_write(digits, width);
}

#define COMMAND_TEXT(text) command_write(text, sizeof(text) - 1)

static inline usize command_length(const char *s) {
    usize len = 0;
    while (s[len]) len++;
    return len;
}

static inline bool command_is(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static inline int command_read(void) {
    i64 byte = boot_call(BOOT_READ, 0, 0);
    if (byte < 0) {
        BOOT_WARN("console read failed\n");
        boot_exit(1);
    }
    return (int)byte;
}

static inline void command_file_name(BootFile *file, const char *name) {
    usize i = 0;
    while ((file->name[i] = name[i])) i++;
}

static inline void command_file_error(i64 status) {
    if (status == BOOT_NOT_FOUND) BOOT_WARN("file not found\n");
    else if (status == BOOT_NO_SPACE) BOOT_WARN("RAM filesystem full\n");
    else BOOT_WARN("invalid file name\n");
}

static inline _Noreturn void command_files(const BootArgs *args, usize operation) {
    bool failed = false;
    for (u32 i = 1; i < args->count; i++) {
        i64 status = boot_call(operation, (usize)args->word[i], BOOT_WORD);
        if (status < 0) {
            command_file_error(status);
            failed = true;
        }
    }
    boot_exit(failed ? 1 : 0);
}

#endif
