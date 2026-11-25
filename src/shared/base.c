#include "base.h"

bool text_equal(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

usize parse_size(const char *text, const char *error) {
    usize n = 0;
    if (!*text) die(error);
    for (; *text; text++) {
        if (*text < '0' || *text > '9' ||
            __builtin_mul_overflow(n, (usize)10, &n) ||
            __builtin_add_overflow(n, (usize)(*text - '0'), &n))
            die(error);
    }
    return n;
}

void out_char(Out *o, char c) {
    if (o->used == sizeof o->data) die("output line too long");
    o->data[o->used++] = c;
}

void out_text(Out *o, const char *text) {
    while (*text) out_char(o, *text++);
}

void out_u64(Out *o, u64 value) {
    char digits[20];
    usize n = 0;
    do { digits[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (n) out_char(o, digits[--n]);
}

void out_flush(Out *o, u32 fd) {
    write_all(fd, o->data, o->used);
    o->used = 0;
}

_Noreturn void die(const char *message) {
    usize n = 0;
    while (message[n]) n++;
    write_all(2, "fatal: ", 7);
    write_all(2, message, n);
    write_all(2, "\n", 1);
    process_exit(1);
}

static void report_os(const char *prefix, const char *operation, u32 error) {
    Out o = {0};
    out_text(&o, prefix);
    out_text(&o, operation);
#ifdef _WIN32
    out_text(&o, " (NTSTATUS 0x");
    for (u32 shift = 32; shift; shift -= 4)
        out_char(&o, "0123456789abcdef"[(error >> (shift - 4)) & 15]);
#else
    out_text(&o, " (errno ");
    out_u64(&o, error);
#endif
    out_text(&o, ")\n");
    out_flush(&o, 2);
}

_Noreturn void die_os(const char *operation, u32 error) {
    report_os("fatal: ", operation, error);
    process_exit(1);
}

void warn_os(const char *operation, u32 error) {
    report_os("warning: ", operation, error);
}

void warn(const char *message) {
    Out o = {0};
    out_text(&o, "warning: ");
    out_text(&o, message);
    out_char(&o, '\n');
    out_flush(&o, 2);
}

_Noreturn void __stack_chk_fail(void) { die("stack canary mismatch"); }

_Noreturn void recover_shadow_unsupported(void) {
    die("this prototype does not support recovery with hardware shadow stacks");
}
