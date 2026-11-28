#include "windows.h"
#include "memory.h"
#include "platform.h"

enum { MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000 };
enum { PAGE_NOACCESS = 1, PAGE_READWRITE = 4 };

typedef struct ProcessParameters {
    u32 capacity, size, flags, debug;
    void *console;
    u32 console_flags;
    void *standard[3];
    u8 before_command_line[56];
    NtString command_line;
} ProcessParameters;
_Static_assert(__builtin_offsetof(ProcessParameters, standard) == 0x20 &&
               __builtin_offsetof(ProcessParameters, command_line) == 0x70, "Windows process parameters");

static void *standard[3];
static u64 ticks_per_second;

#define DEFAULT_COOKIE 0x00002b992ddfa232ull
u64 __security_cookie = DEFAULT_COOKIE;
u64 __stack_chk_guard;
#ifdef WINDOWS_TEST_UNSET_COOKIE
static u64 test_cookie = DEFAULT_COOKIE;
#define LOADER_COOKIE test_cookie
#else
#define LOADER_COOKIE __security_cookie
#endif
// ARM64 Windows 11 expects the modern PE load-config layout, even without CFG tables.
const struct {
    u32 size;
    u8 before_cookie[84];
    const u64 *cookie;
    u8 reserved[0x140 - 96];
} _load_config_used = {.size = sizeof _load_config_used, .cookie = &LOADER_COOKIE};
_Static_assert(__builtin_offsetof(__typeof__(_load_config_used), cookie) == 88, "PE security cookie");

_Noreturn void process_exit(i32 status) {
    NtTerminateProcess(NT_SELF, status);
    __builtin_trap();
}

static void check_range(void *base, usize size) {
    if (!base || (usize)base % VM_GRANULE || !size || size % VM_GRANULE || (usize)base > USIZE_MAX - size)
        die("VM: invalid range");
}

void *vm_reserve(usize size) {
    if (!size || size % VM_GRANULE) die("vm_reserve: invalid size");
    void *base = 0;
    i32 status = NtAllocateVirtualMemory(NT_SELF, &base, 0, &size, MEM_RESERVE, PAGE_NOACCESS);
    return status < 0 ? 0 : base;
}

bool vm_commit(void *base, usize size) {
    check_range(base, size);
    void *address = base;
    usize bytes = size;
    i32 status = NtAllocateVirtualMemory(NT_SELF, &address, 0, &bytes, MEM_COMMIT, PAGE_READWRITE);
    if (status < 0) return false;
    if (address != base || bytes != size) die("NtAllocateVirtualMemory changed the commit range");
    return true;
}

void vm_decommit(void *base, usize size) {
    check_range(base, size);
    i32 status = NtFreeVirtualMemory(NT_SELF, &base, &size, MEM_DECOMMIT);
    if (status < 0) die_os("NtFreeVirtualMemory decommit", (u32)status);
}

void vm_release(void *base, usize size) {
    check_range(base, size);
    usize whole = 0;
    i32 status = NtFreeVirtualMemory(NT_SELF, &base, &whole, MEM_RELEASE);
    if (status < 0) die_os("NtFreeVirtualMemory release", (u32)status);
}

void vm_advise_huge(void *base, usize size) { check_range(base, size); }

u64 time_ns(void) {
    i64 ticks;
    i32 status = NtQueryPerformanceCounter(&ticks, 0);
    if (status < 0) die_os("NtQueryPerformanceCounter", (u32)status);
    if (ticks < 0) die("NtQueryPerformanceCounter returned a negative counter");
    u64 t = (u64)ticks;
    return (t / ticks_per_second) * 1000000000ull +
           (t % ticks_per_second) * 1000000000ull / ticks_per_second;
}

u64 platform_unix_seconds(void) {
    i64 time;
    i32 status = NtQuerySystemTime(&time);
    if (status < 0) die_os("NtQuerySystemTime", (u32)status);
    if (time < 116444736000000000ll) die("host clock predates the Unix epoch");
    return (u64)(time - 116444736000000000ll) / 10000000;
}

typedef i32 (*ProcessPrng)(u8 *, usize);

static ProcessPrng load_process_prng(void) {
    static const u16 suffix[] = u"\\System32\\bcryptprimitives.dll";
    static const char name[] = "ProcessPrng";
    const u16 *root = RtlGetNtSystemRoot();
    if (!root) return 0;
    u16 path[512];
    usize n = 0;
    while (n < sizeof path / sizeof *path - sizeof suffix / sizeof *suffix && root[n]) {
        path[n] = root[n];
        n++;
    }
    if (!n || root[n]) return 0;
    for (usize i = 0; i < sizeof suffix / sizeof *suffix; i++) path[n + i] = suffix[i];
    u16 length = (u16)(n * sizeof *path + sizeof suffix - sizeof *suffix);
    NtString dll = {length, (u16)(length + sizeof *path), path};
    NtAnsiString entry = {sizeof name - 1, sizeof name, name};
    void *module = 0, *proc = 0;
    if (LdrLoadDll(0, 0, &dll, &module) < 0) return 0;
    if (LdrGetProcedureAddress(module, &entry, 0, &proc) < 0) {
        (void)LdrUnloadDll(module);
        return 0;
    }
    return (ProcessPrng)proc;
}

int platform_random_bytes(u8 *out, usize len) {
    if (!len) return 0;
    static ProcessPrng prng;
    static bool loading;
    ProcessPrng generate = load_acquire(&prng);
    if (!generate) {
        while (__atomic_test_and_set(&loading, __ATOMIC_ACQUIRE)) cpu_relax();
        generate = load_relaxed(&prng);
        if (!generate) {
            generate = load_process_prng();
            store_release(&prng, generate);
        }
        __atomic_clear(&loading, __ATOMIC_RELEASE);
    }
    return generate && generate(out, len) ? 0 : -1;
}

void sleep_ns(u64 ns) {
    i64 interval = -(i64)(ns / 100 + (ns % 100 != 0));
    if (!interval) return;
    i32 status = NtDelayExecution(0, &interval);
    if (status < 0) die_os("NtDelayExecution", (u32)status);
}

static usize write_native(void *handle, const void *data, u32 bytes) {
    if (!handle) return 0;
    NtIoStatus io = {0};
    i32 status = NtWriteFile(handle, 0, 0, 0, &io, data, bytes, 0, 0);
    if (status == NT_PENDING) {
        status = NtWaitForSingleObject(handle, 0, 0);
        if (status == 0) status = io.status;
    }
    return status == 0 && io.information <= bytes ? io.information : 0;
}

static bool pipe_eof(i32 status) {
    return status == NT_EOF || status == (i32)0xc000014bu || // STATUS_PIPE_BROKEN
           status == (i32)0xc00000b0u || status == (i32)0xc00000b1u; // disconnected or closing
}

static i32 pipe_info(bool *ready) {
    enum { FILE_PIPE_LOCAL_INFORMATION = 24, BYTE_STREAM_PIPE = 0, PIPE_CONNECTED = 3 };
    struct {
        u32 type, configuration, instances_max, instances, quota_in;
        u32 available, quota_out, remaining, state, end;
    } info;
    NtIoStatus io = {0};
    i32 status = NtQueryInformationFile(standard[0], &io, &info, sizeof info, FILE_PIPE_LOCAL_INFORMATION);
    if (status == NT_PENDING) {
        status = NtWaitForSingleObject(standard[0], 0, 0);
        if (status != 0) die_os("wait for Windows stdin pipe information", (u32)status);
        status = io.status;
    }
    if (pipe_eof(status)) {
        *ready = true;
        return 0;
    }
    if (status != 0) return status;
    if (io.information != sizeof info) die("short Windows stdin pipe information");
    if (info.type != BYTE_STREAM_PIPE) die("Windows --stdin requires a byte-stream pipe");
    *ready = info.available || info.state != PIPE_CONNECTED;
    return 0;
}

void platform_require_pipe_stdin(void) {
    bool ready;
    i32 status = pipe_info(&ready);
    if (status != 0)
        die_os("Windows --stdin requires a redirected pipe; use --serial-input for a console", (u32)status);
}

bool platform_stdin_ready(void) {
    bool ready;
    i32 status = pipe_info(&ready);
    if (status != 0) die_os("query Windows stdin pipe", (u32)status);
    return ready;
}

i64 platform_read_stdin(void *buf, usize size) {
    if (!size) return 0;
    u32 bytes = (u32)min_size(size, 0x7fffffffu);
    NtIoStatus io = {0};
    i32 status = NtReadFile(standard[0], 0, 0, 0, &io, buf, bytes, 0, 0);
    if (status == NT_PENDING) {
        status = NtWaitForSingleObject(standard[0], 0, 0);
        if (status != 0) die_os("wait for Windows stdin pipe", (u32)status);
        status = io.status;
    }
    if (pipe_eof(status)) return 0;
    if (status < 0) return status;
    if (status != 0 || io.information > bytes) die("invalid Windows stdin pipe completion");
    return (i64)io.information;
}

void write_all(u32 fd, const void *data, usize size) {
    const u8 *p = data;
    if (!fd || fd > 2) die("Windows: invalid output descriptor");
    while (size) {
        usize written = write_native(standard[fd], p, (u32)min_size(size, 0x7fffffffu));
        if (!written) {
            static const char message[] = "fatal: Windows output write failed; try redirecting stdout and stderr\n";
            if (fd != 2) (void)write_native(standard[2], message, sizeof message - 1);
            process_exit(74);
        }
        p += written;
        size -= written;
    }
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

static int split_args(char *text, char **args) {
    char *scan = text, *out = text;
    int count = 0;
    bool quoted = false;
    args[count++] = out;
    while (*scan && (quoted || !blank(*scan))) {
        if (*scan == '"') quoted = !quoted;
        else *out++ = *scan;
        scan++;
    }
    while (blank(*scan)) scan++;
    *out++ = 0;
    while (*scan) {
        args[count++] = out;
        quoted = false;
        while (*scan && (quoted || !blank(*scan))) {
            usize slashes = 0;
            while (*scan == '\\') { slashes++; scan++; }
            if (*scan == '"') {
                for (usize i = 0; i < slashes / 2; i++) *out++ = '\\';
                scan++;
                if (slashes % 2) *out++ = '"';
                else if (quoted && *scan == '"') *out++ = *scan++;
                else quoted = !quoted;
            } else {
                while (slashes) { *out++ = '\\'; slashes--; }
                if (*scan && (quoted || !blank(*scan))) *out++ = *scan++;
            }
        }
        while (blank(*scan)) scan++;
        *out++ = 0;
    }
    args[count] = 0;
    return count;
}

__attribute__((noinline, noreturn))
static void start(void) {
    struct {
        u32 size, major, minor, build, platform;
        u16 service_pack[128];
    } version = {.size = sizeof version};
    if (RtlGetVersion(&version) < 0 || version.major != 10 || version.build < 22000)
        process_exit(125);
    const u8 *peb = RtlGetCurrentPeb();
    const ProcessParameters *params = *(const ProcessParameters *const *)(peb + 0x20);
    if (!params || params->size < sizeof *params || !(params->flags & 1)) process_exit(125);
    for (u32 i = 0; i < 3; i++) standard[i] = params->standard[i];

    i64 ticks, hz;
    i32 status = NtQueryPerformanceCounter(&ticks, &hz);
    if (status < 0) die_os("NtQueryPerformanceCounter", (u32)status);
    if (hz <= 0 || (u64)hz > USIZE_MAX / 1000000000ull) die("unsupported Windows counter frequency");
    ticks_per_second = (u64)hz;

    NtString line = params->command_line;
    if (!line.text || !line.length || line.length % 2 || line.length > line.capacity)
        die("invalid Windows command line");
    Arena *startup = arena_create(MiB, 0);
    if (!startup) die("cannot reserve Windows startup arena");
    u32 cap = (u32)line.length * 3 / 2, bytes;
    char *command = arena_alloc(startup, cap + 1, 1);
    status = RtlUnicodeToUTF8N(command, cap, &bytes, line.text, line.length);
    if (status != 0 || bytes > cap) die_os("convert Windows command line to UTF-8", (u32)status);
    command[bytes] = 0;
    char **argv = arena_alloc_array(startup, (usize)line.length / 4 + 3, sizeof *argv, _Alignof(char *));
    int argc = split_args(command, argv);
    Ctx ctx = {0};
    process_exit(tool_main(&ctx, argc, argv));
}

__attribute__((no_stack_protector, noreturn))
void windows_entry(void) {
    if (!__security_cookie || __security_cookie == DEFAULT_COOKIE) process_exit(126);
    __stack_chk_guard = __security_cookie;
    start();
}
