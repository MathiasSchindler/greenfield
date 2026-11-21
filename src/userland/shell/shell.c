#include "kernel_boot.h"

static void write_bytes(const void *p, usize len) {
    if (boot_call(BOOT_WRITE, (usize)p, len) != (i64)len) boot_exit(1);
}

static bool same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void skip_space(const char *line, usize len, usize *at) {
    while (*at < len && line[*at] == ' ') (*at)++;
}

static bool read_word(const char *line, usize len, usize *at, char word[BOOT_WORD]) {
    usize n = 0;
    char quote = 0;
    while (*at < len) {
        char ch = line[*at];
        if (!quote && (ch == ' ' || ch == '>' || ch == '&')) break;
        (*at)++;
        if (ch == quote) quote = 0;
        else if (!quote && (ch == '\'' || ch == '"')) quote = ch;
        else word[n++] = ch;
    }
    word[n] = 0;
    return !quote;
}

static bool parse(const char *line, usize len, BootArgs *args, bool *background) {
    usize at = 0;
    args->count = 0;
    args->output[0] = 0;
    *background = false;
    skip_space(line, len, &at);
    while (at < len && line[at] != '>' && line[at] != '&') {
        if (args->count == BOOT_ARG_MAX || !read_word(line, len, &at, args->word[args->count]))
            return false;
        args->count++;
        skip_space(line, len, &at);
    }
    if (args->count && !args->word[0][0]) return false;
    if (at < len && line[at] == '>') {
        at++;
        skip_space(line, len, &at);
        if (!args->count || !read_word(line, len, &at, args->output) || !args->output[0]) return false;
        skip_space(line, len, &at);
    }
    if (at < len && line[at] == '&') {
        if (!args->count || args->output[0]) return false;
        *background = true;
        at++;
        skip_space(line, len, &at);
    }
    return at == len;
}

static void write_u32(u32 number) {
    char digits[10];
    usize at = sizeof digits;
    do {
        digits[--at] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    write_bytes(digits + at, sizeof digits - at);
}

static void show_status(u32 status) {
    BOOT_PRINT("exit status ");
    write_u32(status);
    BOOT_PRINT("\n");
}

static bool job_id(const char *text, u32 *id) {
    u32 value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return false;
        u32 digit = (u32)(*text - '0');
        if (value > ((u32)-1 - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *id = value;
    return value != 0;
}

static void list_jobs(void) {
    u32 id = 0;
    for (;;) {
        i64 next = boot_call(BOOT_JOB, BOOT_JOB_NEXT, id);
        if (next == BOOT_NOT_FOUND) {
            if (!id) BOOT_PRINT("no background job\n");
            return;
        }
        if (next < 0) { BOOT_WARN("cannot query background job\n"); return; }
        id = (u32)next;
        i64 status = boot_call(BOOT_JOB, BOOT_JOB_STATUS, id);
        if (status < 0) { BOOT_WARN("cannot query background job\n"); return; }
        BOOT_PRINT("job ");
        write_u32(id);
        BOOT_PRINT(": ");
        if (status == BOOT_JOB_RUNNING) BOOT_PRINT("running\n");
        else {
            show_status((u32)status);
            if (boot_call(BOOT_JOB, BOOT_JOB_PREEMPTIONS, id) > 0)
                BOOT_PRINT("background job was time-sliced\n");
        }
    }
}

BOOT_MAIN void _start(void) {
    char line[BOOT_WORD - 1];
    BootArgs args;
    bool skip_lf = false;
    for (;;) {
        usize len = 0;
        bool overflow = false;
        BOOT_PRINT("greenfield> ");
        for (;;) {
            i64 input = boot_call(BOOT_READ, 0, 0);
            if (input < 0) {
                BOOT_PRINT("\nconsole read failed\n");
                boot_exit(1);
            }
            char byte = (char)input;
            if (skip_lf && byte == '\n') { skip_lf = false; continue; }
            skip_lf = byte == '\r';
            if (byte == '\n' || byte == '\r') { BOOT_PRINT("\n"); break; }
            if (byte == 4 && !len) { BOOT_PRINT("\n"); boot_exit(0); }
            if (byte == '\b' || byte == 127) {
                if (!overflow && len) { len--; BOOT_PRINT("\b \b"); }
            } else if (byte >= ' ' && byte <= '~' && !overflow) {
                if (len == sizeof line) overflow = true;
                else {
                    line[len++] = byte;
                    write_bytes(&byte, 1);
                }
            }
        }
        if (overflow) { BOOT_PRINT("command too long\n"); continue; }
        bool background;
        if (!parse(line, len, &args, &background)) { BOOT_WARN("invalid command syntax\n"); continue; }
        if (!args.count) continue;
        const char *name = args.word[0];
        bool leave = same(name, "exit");
        bool wait = same(name, "wait"), jobs = same(name, "jobs");
        if (leave || wait || jobs || same(name, "help")) {
            if (args.count > (wait ? 2u : 1u) || args.output[0] || background) {
                BOOT_WARN("builtin takes no arguments, redirection or background operator\n");
                continue;
            }
            if (leave) boot_exit(0);
            if (jobs) { list_jobs(); continue; }
            if (wait) {
                u32 id = 0;
                if (args.count == 2 && !job_id(args.word[1], &id)) {
                    BOOT_WARN("usage: wait [JOB_ID]\n");
                    continue;
                }
                i64 status = boot_call(BOOT_JOB, BOOT_JOB_WAIT, id);
                if (status == BOOT_NOT_FOUND) BOOT_PRINT("no background job\n");
                else if (status < 0) BOOT_WARN("cannot query background job\n");
                else show_status((u32)status);
                continue;
            }
            BOOT_PRINT("commands: help, ls, echo, cat, touch, rm, probe, shutdown, exit\n");
            BOOT_PRINT("hardware: lspci, lsusb, meminfo, cpuinfo\n");
            BOOT_PRINT("network: dhcp, dig, ping, traceroute, netcat\n");
            BOOT_PRINT("scheduler: cpuburn [ms] &, docs &, jobs, wait [JOB_ID]\n");
            continue;
        }
        i64 status = boot_call(background ? BOOT_START : BOOT_RUN, (usize)&args, sizeof args);
        if (status == BOOT_NO_MEMORY) BOOT_WARN("cannot run command: out of physical memory\n");
        else if (background && status == BOOT_NO_SPACE) BOOT_WARN("background job table full; run wait\n");
        else if (background && status < 0) BOOT_WARN("command cannot run in background\n");
        else if (background) {
            BOOT_PRINT("background job ");
            write_u32((u32)status);
            BOOT_PRINT(" started\n");
        }
        else if (status == BOOT_NO_SPACE) BOOT_WARN("cannot redirect: RAM filesystem full\n");
        else if (status < 0) BOOT_WARN("cannot run command\n");
        else if (status) show_status((u32)status);
    }
}
