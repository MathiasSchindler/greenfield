#include "convert.h"
#if defined(__APPLE__)
#include "darwin.h"
#define call darwin_call
enum { RF = D_READ, WF = D_WRITE, CLOSE = D_CLOSE, SYNC = D_FSYNC,
       PWRITE = D_PWRITE, CREATE = 0xa01 };
#else
#include "linux.h"
#define call sys6
#if defined(__x86_64__)
enum { RF = 0, UNLINKAT = 263, RENAMEAT = 264 };
#else
enum { RF = 63, UNLINKAT = 35, RENAMEAT = 38 };
#endif
enum { WF = SYS_WRITE, CLOSE = SYS_CLOSE, SYNC = SYS_FSYNC, PWRITE = SYS_PWRITE, CREATE = 0xc1 };
#define AT_CWD ((u64)-100)
#endif

static u8 input[256 * KiB], output[256 * KiB];
static char temporary[4096];
static usize in_pos, in_len, out_len, written;
static u32 in_file, out_file;
static bool staged;

usize str_len(const char *s) {
    usize n = 0;
    while (s[n]) n++;
    return n;
}

static i64 open_path(const char *path, u32 flags) {
#if defined(__APPLE__)
    return call(D_OPEN, (usize)path, flags, 0600, 0, 0, 0);
#else
    return call(SYS_OPENAT, AT_CWD, (usize)path, flags, 0600, 0, 0);
#endif
}

_Noreturn void conversion_error(const char *message) {
    if (staged) {
        (void)call(CLOSE, out_file, 0, 0, 0, 0, 0);
#if defined(__APPLE__)
        i64 result = call(D_UNLINK, (usize)temporary, 0, 0, 0, 0, 0);
#else
        i64 result = call(UNLINKAT, AT_CWD, (usize)temporary, 0, 0, 0, 0);
#endif
        if (result < 0) warn_os("remove staged GND snapshot", (u32)-result);
    }
    die(message);
}

int compressed_byte(void) {
    if (in_pos == in_len) {
        i64 n;
        do { n = call(RF, in_file, (usize)input, sizeof input, 0, 0, 0); } while (n == -4);
        if (n < 0) conversion_error("could not read gzip input");
        if (!n) return -1;
        in_pos = 0;
        in_len = (usize)n;
    }
    return input[in_pos++];
}

static void flush(void) {
    for (usize pos = 0; pos < out_len;) {
        i64 n = call(WF, out_file, (usize)(output + pos), out_len - pos, 0, 0, 0);
        if (n == -4) continue;
        if (n <= 0) conversion_error("could not write GND snapshot");
        pos += (usize)n;
    }
    written += out_len;
    out_len = 0;
}

void snapshot_write(const void *data, usize size) {
    const u8 *p = data;
    while (size) {
        usize n = min_size(size, sizeof output - out_len);
        memcpy(output + out_len, p, n);
        out_len += n;
        p += n;
        size -= n;
        if (out_len == sizeof output) flush();
    }
}

usize snapshot_offset(void) { return written + out_len; }

void snapshot_header(const void *data, usize size) {
    flush();
    const u8 *p = data;
    for (usize pos = 0; pos < size;) {
        i64 n = call(PWRITE, out_file, (usize)(p + pos), size - pos, pos, 0, 0);
        if (n == -4) continue;
        if (n <= 0) conversion_error("could not write GND header");
        pos += (usize)n;
    }
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    if (argc != 3 && argc != 4) die("usage: gnd-import DUMP.rdf.gz SNAPSHOT.gnd [DESCRIPTION_LIMIT]");
    usize limit = argc == 4 ? parse_size(argv[3], "invalid description limit") : 0;
    if (argc == 4 && !limit) die("description limit must be positive");
    usize length = str_len(argv[2]);
    if (length + sizeof ".tmp" > sizeof temporary) die("snapshot path too long");
    memcpy(temporary, argv[2], length);
    memcpy(temporary + length, ".tmp", sizeof ".tmp");
    i64 fd = open_path(argv[1], 0);
    if (fd < 0) die_os("open GND dump", (u32)-fd);
    in_file = (u32)fd;
    fd = open_path(temporary, CREATE);
    if (fd < 0) die_os("create exclusive GND staging file", (u32)-fd);
    out_file = (u32)fd;
    staged = true;
    gzip_begin();
    index_begin();
    rdf_read(limit);
    if (call(SYNC, out_file, 0, 0, 0, 0, 0) || call(CLOSE, out_file, 0, 0, 0, 0, 0))
        conversion_error("could not sync completed snapshot");
#if defined(__APPLE__)
    i64 result = call(D_RENAME, (usize)temporary, (usize)argv[2], 0, 0, 0, 0);
#else
    i64 result = call(RENAMEAT, AT_CWD, (usize)temporary, AT_CWD, (usize)argv[2], 0, 0);
#endif
    if (result < 0) conversion_error("could not publish snapshot");
    return 0;
}
