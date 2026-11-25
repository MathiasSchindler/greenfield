#include "io.h"
#include "windows.h"

enum {
    FILE_OPEN = 1, FILE_READ_DATA = 1, FILE_NON_DIRECTORY_FILE = 0x40,
    FILE_SHARE_ALL = 7, FILE_COMPLETION_INFORMATION = 30,
    OBJ_CASE_INSENSITIVE = 0x40, IO_COMPLETION_ACCESS = 3,
};

struct Io {
    void *port;
    u64 file;
    IoOp *pending;
    NtIoStatus result;
};

Io *io_create(Arena *arena, u32 depth) {
    if (depth != 1) die("Windows file I/O supports queue depth 1");
    Io *io = arena_alloc_array_zero(arena, 1, sizeof *io, _Alignof(Io));
    i32 status = NtCreateIoCompletion(&io->port, IO_COMPLETION_ACCESS, 0, 1);
    if (status < 0) die_os("NtCreateIoCompletion", (u32)status);
    return io;
}

i64 io_open_read(const char *path) {
    usize len = 0;
    while (path[len]) len++;
    // The IO layer accepts one UTF-8 path; conversion and the NT path live only through open.
    if (!len || len >= 32767) return (i32)0xc0000106u; // STATUS_NAME_TOO_LONG
    usize reserve;
    if (!round_size((len + 1) * sizeof(u16), VM_GRANULE, &reserve)) return (i32)0xc0000017u;
    u16 *wide = vm_reserve(reserve);
    if (!wide) return (i32)0xc0000017u; // STATUS_NO_MEMORY
    if (!vm_commit(wide, reserve)) {
        vm_release(wide, reserve);
        return (i32)0xc0000017u;
    }
    u32 bytes;
    NtString nt;
    i32 status = RtlUTF8ToUnicodeN(wide, (u32)(len * sizeof(u16)), &bytes, path, (u32)len);
    if (!status) {
        wide[bytes / sizeof(u16)] = 0;
        status = RtlDosPathNameToNtPathName_U_WithStatus(wide, &nt, 0, 0);
    } else if (status > 0) status = (i32)0xc000000du; // STATUS_INVALID_PARAMETER
    vm_release(wide, reserve);
    if (status < 0) return status;
    NtObject attributes = {.length = sizeof attributes, .name = &nt, .attributes = OBJ_CASE_INSENSITIVE};
    NtIoStatus io_status;
    void *file = 0;
    status = NtCreateFile(&file, FILE_READ_DATA, &attributes, &io_status, 0, 0, FILE_SHARE_ALL,
                          FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, 0);
    RtlFreeUnicodeString(&nt);
    return status < 0 ? status : (i64)(usize)file;
}

bool io_submit(Io *io, IoOp *op) {
    if (io->pending || (op->state != IO_IDLE && op->state != IO_DONE)) return false;
    if ((op->kind != IO_READ && op->kind != IO_CLOSE) || !io_send_layout_valid(op))
        die("Windows file I/O supports only read and close");
    if (io->file && io->file != op->handle) die("Windows file I/O supports one open handle per queue");
    void *file = (void *)(usize)op->handle;
    i32 status;
    op->state = IO_PENDING;
    io->pending = op;
    if (op->kind == IO_CLOSE) {
        status = NtClose(file);
        if (status == 0) io->file = 0;
    } else {
        if (!io->file) {
            struct { void *port, *key; } completion = {io->port, io};
            status = NtSetInformationFile(file, &io->result, &completion, sizeof completion,
                                          FILE_COMPLETION_INFORMATION);
            if (status == NT_PENDING) die("NtSetInformationFile did not complete synchronously");
            if (status != 0) goto post;
            io->file = op->handle;
        }
        if (op->offset > 0x7fffffffffffffffull) die("Windows file offset exceeds INT64_MAX");
        i64 offset = (i64)op->offset;
        status = NtReadFile(file, 0, 0, op, &io->result, op->buf, op->len, &offset, 0);
        if (status >= 0) return true; // Successful and pending reads both post to the port.
    }
post:
    status = NtSetIoCompletion(io->port, io, op, status, 0);
    if (status < 0) die_os("NtSetIoCompletion", (u32)status);
    return true;
}

static u32 complete(Io *io, IoOp **done, u32 max, const i64 *timeout) {
    if (!max || !io->pending) return 0;
    NtCompletion packet;
    u32 count;
    i32 status = NtRemoveIoCompletionEx(io->port, &packet, 1, &count, timeout, 0);
    if (status == NT_TIMEOUT) return 0;
    if (status < 0) die_os("NtRemoveIoCompletionEx", (u32)status);
    IoOp *op = io->pending;
    if (count != 1 || packet.key != io || packet.context != op) die("invalid Windows file completion");
    if (packet.io.status == NT_EOF && op->kind == IO_READ) {
        op->status = 0;
        op->result = 0;
    } else {
        op->status = packet.io.status == 0 ? 0 : IO_ERR_OTHER;
        op->result = op->status ? 0 : packet.io.information;
    }
    op->os[1] = (u32)packet.io.status;
    op->state = IO_DONE;
    io->pending = 0;
    *done = op;
    return 1;
}

u32 io_wait(Io *io, IoOp **done, u32 max) {
    return complete(io, done, max, 0);
}

u32 io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline) {
    u64 now = time_ns(), left = deadline > now ? deadline - now : 0;
    i64 timeout = -(i64)(left / 100 + (left % 100 != 0));
    return complete(io, done, max, &timeout);
}
