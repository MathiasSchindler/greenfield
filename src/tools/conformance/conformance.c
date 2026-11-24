#include "io.h"

typedef struct Text { const char *p; usize n; } Text;
#define TEXT(s) ((Text){(s), sizeof(s) - 1})

static bool starts(Text s, Text prefix) {
    return s.n >= prefix.n && !memcmp(s.p, prefix.p, prefix.n);
}

static bool equal(Text a, Text b) { return a.n == b.n && starts(a, b); }

static Text drop(Text s, usize n) { return (Text){s.p + n, s.n - n}; }

static bool word_in(Text token, const char *words) {
    while (*words) {
        const char *start = words;
        while (*words && *words != ' ') words++;
        if (equal(token, (Text){start, (usize)(words - start)})) return true;
        if (*words) words++;
    }
    return false;
}

static bool space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
static bool digit(char c) { return c >= '0' && c <= '9'; }
static bool letter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static bool ident(char c) { return letter(c) || digit(c); }

static Text trim(Text s) {
    while (s.n && space(s.p[0])) s = drop(s, 1);
    while (s.n && space(s.p[s.n - 1])) s.n--;
    return s;
}

enum { HOST_ALLOC, HOST_THREAD, TLS, FORK, THREAD_START, RAW_VM, ALLOCA, RULES };
static const char *const rules[RULES] = {
    "M1 hosted allocator", "T1/T7 hosted thread or synchronization API", "T3 thread-local state",
    "T8 process fork", "T1 thread-start boundary", "M1/M6 raw VM boundary", "memory/stacks stack allocation",
};

typedef struct Exception { const char *path, *tokens; u32 rule; } Exception;
static const Exception exceptions[] = {
    {"src/shared/platform.h", "thread_start", THREAD_START}, // Runtime declaration.
    {"src/shared/threading.c", "thread_start", THREAD_START}, // Executor entry.
    {"src/tools/conformance/faults.c", "thread_start", THREAD_START}, // Test-only link substitute.
    {"src/shared/os_linux.c", "thread_start thread_clone", THREAD_START},
    {"src/shared/os_macos.c", "thread_start D_THREAD_REGISTER D_THREAD_CREATE", THREAD_START},
    {"src/shared/arch_aarch64.S", "thread_clone", THREAD_START},
    {"src/shared/arch_linux_x86_64.S", "thread_clone", THREAD_START},
    {"src/shared/darwin.h", "D_THREAD_REGISTER D_THREAD_CREATE", THREAD_START},
    {"src/tools/rtinspect.c", "D_THREAD_CREATE D_THREAD_REGISTER", THREAD_START}, // Decode events, not syscalls.
    {"src/shared/os_macos.c", "pthread_signature_token", HOST_THREAD}, // A local ABI value, not a function.
    {"src/shared/os_macos.c", "tpidrro_el0", TLS}, // Existing Darwin system registration.
    {"src/projects/kernel/entry.S", "%gs:", TLS}, // Kernel CPU-local state, not userspace TLS.
    {"src/projects/kernel/kernel.c", "%gs:", TLS},
    {"src/shared/memory.h", 0, RAW_VM}, // Declarations and allocator interface.
    {"src/shared/memory.c", 0, RAW_VM},
    {"src/shared/os_linux.c", 0, RAW_VM},
    {"src/shared/os_macos.c", 0, RAW_VM},
    {"src/system/greenfield/os_greenfield.c", 0, RAW_VM},
    {"src/shared/darwin.h", 0, RAW_VM}, // Syscall tables.
    {"src/shared/linux.h", 0, RAW_VM},
    {"src/tools/conformance/faults.c", "vm_reserve vm_commit vm_release", RAW_VM}, // Test-only link substitutes.
    {"src/tools/runtime_check.c", "vm_reserve vm_commit vm_decommit vm_release", RAW_VM},
    {"src/tools/rtinspect.c", "D_MMAP D_MPROTECT D_MUNMAP", RAW_VM}, // Decode diagnostics.
    {"src/shared/diagnostics_macos.c", "D_MMAP D_MPROTECT D_MUNMAP", RAW_VM}, // Trace buffer.
    {"src/shared/profile_macos.c", "vm_reserve vm_commit vm_release", RAW_VM}, // Profile export.
    {"src/system/greenfield/io_greenfield.c", "vm_reserve vm_commit vm_release", RAW_VM}, // Volatile journal.
    {"src/projects/gnd/reader.c", "D_MMAP SYS_MMAP vm_reserve vm_commit", RAW_VM}, // Snapshot loading.
    {"src/projects/gnd/snapshot.c", "vm_reserve vm_commit", RAW_VM}, // Importer vectors.
};

static bool exempt(Text file, Text token, u32 rule) {
    for (usize i = 0; i < sizeof exceptions / sizeof *exceptions; i++) {
        const Exception *e = &exceptions[i];
        if (rule == e->rule && word_in(file, e->path) && (!e->tokens || word_in(token, e->tokens))) return true;
    }
    return false;
}

static void report(Text file, u32 line, const char *rule, Text token) {
    write_all(2, file.p, file.n);
    Out out = {0};
    if (line) { out_char(&out, ':'); out_u64(&out, line); }
    out_text(&out, ": "); out_text(&out, rule); out_text(&out, ": ");
    out_flush(&out, 2);
    write_all(2, token.p, token.n);
    write_all(2, "\n", 1);
}

static u32 classify(Text token, bool call) {
    if (word_in(token, "malloc calloc realloc reallocarray aligned_alloc posix_memalign memalign valloc") ||
        (call && equal(token, TEXT("free"))))
        return HOST_ALLOC;
    if (starts(token, TEXT("pthread_")) || starts(token, TEXT("thrd_")) ||
        starts(token, TEXT("mtx_")) || starts(token, TEXT("cnd_")) || starts(token, TEXT("tss_")))
        return HOST_THREAD;
    if (word_in(token, "_Thread_local __thread thread_local __builtin_thread_pointer __builtin_set_thread_pointer"))
        return TLS;
    if (word_in(token, "fork vfork _Fork SYS_FORK SYS_VFORK D_FORK D_VFORK __NR_fork __NR_vfork"))
        return FORK;
    if (word_in(token, "thread_start thread_clone clone clone3 bsdthread_create D_THREAD_REGISTER D_THREAD_CREATE SYS_CLONE SYS_CLONE3 __NR_clone __NR_clone3"))
        return THREAD_START;
    if (word_in(token, "vm_reserve vm_commit vm_decommit vm_release mmap mprotect munmap SYS_MMAP SYS_MPROTECT SYS_MUNMAP D_MMAP D_MPROTECT D_MUNMAP"))
        return RAW_VM;
    if (word_in(token, "alloca __builtin_alloca __builtin_alloca_with_align __builtin_alloca_with_align_and_max"))
        return ALLOCA;
    return RULES;
}

static bool reject(Text file, u32 line, Text token, u32 rule, bool diagnostics) {
    if (rule == RULES || exempt(file, token, rule)) return false;
    if (diagnostics) report(file, line, rules[rule], token);
    return true;
}

static Text repo_path(Text path, Text root, char *out, usize capacity) {
    if (path.n && path.p[0] == '/') {
        if (!starts(path, root) || path.n <= root.n || path.p[root.n] != '/') return (Text){0};
        path = drop(path, root.n + 1);
    }
    usize n = 0;
    while (path.n) {
        usize end = 0;
        while (end < path.n && path.p[end] != '/') end++;
        Text part = {path.p, end};
        if (equal(part, TEXT(".."))) {
            if (!n) return (Text){0};
            while (n && out[n - 1] != '/') n--;
            if (n) n--;
        } else if (part.n && !equal(part, TEXT("."))) {
            if (n + part.n + 1 > capacity) die("conformance: source path too long");
            if (n) out[n++] = '/';
            memcpy(out + n, part.p, part.n);
            n += part.n;
        }
        path = drop(path, end + (end < path.n));
    }
    Text normalized = {out, n};
    return starts(normalized, TEXT("src/")) ? normalized : (Text){0};
}

static bool marker(Text row, Text *file, u32 *line) {
    if (!starts(row, TEXT("#"))) return false;
    row = trim(drop(row, 1));
    if (!row.n || !digit(row.p[0])) return false;
    u32 number = 0;
    while (row.n && digit(row.p[0])) {
        if (number > (0xffffffffu - 9) / 10) die("conformance: invalid line marker");
        number = number * 10 + (u32)(row.p[0] - '0');
        row = drop(row, 1);
    }
    row = trim(row);
    if (!row.n || row.p[0] != '"') return false;
    row = drop(row, 1);
    usize n = 0;
    while (n < row.n && row.p[n] != '"') n++;
    if (n == row.n) die("conformance: unterminated line marker");
    *file = (Text){row.p, n};
    *line = number;
    return true;
}

static u32 register_hits(Text text, Text file, u32 line, bool diagnostics) {
    u32 hits = 0;
    for (usize i = 0; i < text.n;) {
        Text rest = drop(text, i);
        if (starts(rest, TEXT("%fs:")) || starts(rest, TEXT("%gs:"))) {
            hits += reject(file, line, (Text){rest.p, 4}, TLS, diagnostics);
            i += 4;
        } else if (letter(text.p[i])) {
            usize begin = i++;
            while (i < text.n && ident(text.p[i])) i++;
            Text token = {text.p + begin, i - begin};
            if (word_in(token, "tpidr_el0 tpidrro_el0 tpidr2_el0 rdfsbase rdgsbase wrfsbase wrgsbase"))
                hits += reject(file, line, token, TLS, diagnostics);
        } else i++;
    }
    return hits;
}

static u32 scan(Text text, Text root, bool assembly, bool diagnostics) {
    Text file = {0};
    char path[4096];
    u32 line = 0, hits = 0, rows = 0;
    bool asm_body = false;
    for (usize start = 0; start < text.n;) {
        usize end = start;
        while (end < text.n && text.p[end] != '\n') end++;
        Text row = {text.p + start, end - start};
        if (marker(row, &file, &line)) {
            file = repo_path(file, root, path, sizeof path);
            asm_body = false;
        } else {
            if (file.n) {
                rows++;
                if (assembly) hits += register_hits(row, file, line, diagnostics);
                for (usize i = 0; i < row.n;) {
                    char c = row.p[i];
                    if (c == '"' || c == '\'') {
                        usize begin = ++i;
                        while (i < row.n && row.p[i] != c) {
                            i += (row.p[i] == '\\' && i + 1 < row.n) ? 2u : 1u;
                        }
                        if (asm_body && !assembly && c == '"')
                            hits += register_hits((Text){row.p + begin, i - begin}, file, line, diagnostics);
                        if (i < row.n) i++;
                    } else if (letter(c) && (!i || !ident(row.p[i - 1]))) {
                        usize begin = i++;
                        while (i < row.n && ident(row.p[i])) i++;
                        Text token = {row.p + begin, i - begin};
                        if (word_in(token, "asm __asm __asm__")) asm_body = true;
                        usize next = start + i;
                        while (next < text.n && space(text.p[next])) next++;
                        hits += reject(file, line, token, classify(token, next < text.n && text.p[next] == '('), diagnostics);
                    } else {
                        if (c == ';') asm_body = false;
                        i++;
                    }
                }
            }
            line++;
        }
        start = end + (end < text.n);
    }
    if (!rows) die("conformance: no repository source in preprocessor output");
    return hits;
}

typedef struct BinaryPolicy { const char *name, *required, *forbidden; } BinaryPolicy;
#define EXECUTOR "par_for par_stream executor_start executor_width executor_requested_width thread_start thread_clone"
#define POOL_HEAP "pool_create pool_alloc pool_get pool_free pool_destroy heap_create heap_alloc heap_free heap_resize heap_owns heap_destroy"
#define IO "io_create io_submit io_wait io_wait_until io_open_log io_open_read io_resize_file io_listen_loopback"
#define ARENA "arena_create arena_alloc arena_alloc_array arena_alloc_array_zero arena_extend arena_mark arena_rewind arena_reset arena_destroy scratch_begin scratch_end"
static const BinaryPolicy binaries[] = {
    {"docs", "tool_main arena_alloc io_create", EXECUTOR " " POOL_HEAP},
    {"gnd-server", "tool_main arena_alloc io_create par_for thread_start", "par_stream " POOL_HEAP},
    {"gnd-import", "tool_main vm_reserve vm_commit", EXECUTOR " " POOL_HEAP " " IO " " ARENA},
    {"guest-docs", "arena_alloc io_create", EXECUTOR " " POOL_HEAP},
    {"guest-echo", "_start", EXECUTOR " " POOL_HEAP " " IO " " ARENA},
};

static bool has_symbol(Text symbols, Text symbol) {
    for (usize start = 0; start < symbols.n;) {
        usize end = start;
        while (end < symbols.n && symbols.p[end] != '\n') end++;
        if (equal(trim((Text){symbols.p + start, end - start}), symbol)) return true;
        start = end + (end < symbols.n);
    }
    return false;
}

static u32 symbol_rules(Text symbols, Text binary, const BinaryPolicy *policy, bool diagnostics) {
    u32 hits = 0;
    for (u32 required = 0; required <= 1; required++) {
        const char *next = required ? policy->required : policy->forbidden;
        while (*next) {
            const char *word = next;
            while (*next && *next != ' ') next++;
            Text symbol = {word, (usize)(next - word)};
            if (has_symbol(symbols, symbol) != (required != 0)) {
                hits++;
                if (diagnostics) report(binary, 0, required ? "required symbol missing" : "forbidden symbol retained", symbol);
            }
            if (*next) next++;
        }
    }
    return hits;
}

static Text read_input(Arena *a, const char *path) {
    Io *io = io_create(a, 1);
    i64 fd = io_open_read(path);
    if (fd < 0) die_os("conformance: open input", (u32)-fd);
    enum { LIMIT = 16 * MiB };
    char *buffer = arena_alloc(a, LIMIT + 1, 1);
    usize used = 0;
    while (used <= LIMIT) {
        IoOp *done;
        IoOp op = {.kind = IO_READ, .handle = (u64)fd, .buf = buffer + used,
                   .len = (u32)min_size(LIMIT + 1 - used, 64 * KiB), .offset = used};
        if (!io_submit(io, &op) || io_wait(io, &done, 1) != 1 || done != &op || op.status || op.result > op.len)
            die("conformance: read failed");
        if (!op.result) return (Text){buffer, used};
        used += op.result;
    }
    die("conformance: input exceeds 16 MiB");
}

static void self_test(void) {
    const Text ok = TEXT("# 1 \"src/main.c\"\nchar *s = \"malloc(1); _Thread_local\";\n"
                         "struct { int free; } p;\n# 1 \"/tree/src/linker/../shared/threading.c\"\nthread_start(0, 0);\n"
                         "# 1 \"src/shared/os_macos.c\"\n__asm__(\"mrs %0, tpidrro_el0\");\n");
    const Text bad = TEXT("# 2 \"src/main.c\"\nvoid f(void) { malloc\n(1); fork(); }\n"
                          "_Thread_local int tls;\nint *p = vm_reserve;\n"
                          "__asm__(\"mrs %0, tpidrro_el0\");\n__builtin_alloca(8);\n"
                          "pthread_create(0, 0, 0, 0); thread_start(0, 0);\nvoid *alloc = &calloc;\n");
    if (scan(ok, TEXT("/tree"), false, false) || scan(bad, TEXT("/tree"), false, false) != 9 ||
        scan(TEXT("# 1 \"src/other.S\"\n mov %gs:0, %rax\n"), TEXT("/tree"), true, false) != 1)
        die("conformance: source self-test failed");
    const BinaryPolicy *policy = &binaries[0];
    const Text good = TEXT("tool_main\narena_alloc\nio_create\nnot_par_for\n");
    const Text bad_symbols = TEXT("tool_main\narena_alloc\npar_for\nheap_alloc\n");
    if (symbol_rules(good, TEXT("fixture"), policy, false) ||
        symbol_rules(bad_symbols, TEXT("fixture"), policy, false) != 3 ||
        symbol_rules(TEXT(""), TEXT("fixture"), policy, false) != 3)
        die("conformance: symbol self-test failed");
}

static Text argument(const char *value) {
    usize n = 0;
    while (value[n]) n++;
    return (Text){value, n};
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    if (argc == 2 && text_equal(argv[1], "self-test")) { self_test(); return 0; }
    bool source = argc == 5 && text_equal(argv[1], "source");
    if (!source && (argc != 4 || !text_equal(argv[1], "symbols")))
        die("usage: conformance self-test | source INPUT c|asm ROOT | symbols INPUT PROFILE");
    Arena *a = arena_create(32 * MiB, 0);
    if (!a) die("conformance: cannot reserve input arena");
    Text input = read_input(a, argv[2]);
    if (source) {
        if (!text_equal(argv[3], "c") && !text_equal(argv[3], "asm")) die("conformance: expected c or asm");
        return scan(input, argument(argv[4]), text_equal(argv[3], "asm"), true) != 0;
    }
    for (usize i = 0; i < sizeof binaries / sizeof *binaries; i++)
        if (text_equal(argv[3], binaries[i].name))
            return symbol_rules(input, argument(argv[3]), &binaries[i], true) != 0;
    die("conformance: unknown binary profile");
}
