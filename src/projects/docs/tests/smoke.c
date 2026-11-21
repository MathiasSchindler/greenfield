#include "io.h"

enum { HEADER = 2, MAX_RECORD = 256, MAX_LOG = 1024 * 1024 };

static u64 checked_handle(i64 handle, const char *what) {
    if (handle < 0) die_os(what, (u32)-handle);
    return (u64)handle;
}

static u64 complete(Io *io, IoOp op, const char *what) {
    IoOp *done;
    if (!io_submit(io, &op) || io_wait(io, &done, 1) != 1 || done != &op)
        die("docs smoke: unexpected completion");
    if (op.status) {
        if (op.os[1]) die_os(what, (u32)op.os[1]);
        die(what);
    }
    return op.result;
}

static bool read_frame_part(Io *io, u32 kind, u64 handle, u64 offset, u8 *buf, u32 len) {
    u32 used = 0;
    while (used < len) {
        u64 n = complete(io, (IoOp){.kind = kind, .handle = handle, .offset = offset + used,
                                   .buf = buf + used, .len = len - used}, "read record");
        if (!n) {
            if (used) die("docs smoke: incomplete record");
            return false;
        }
        used += (u32)n;
    }
    return true;
}

static void write_frame_part(Io *io, u32 kind, u64 handle, u64 offset, u8 *buf, u32 len) {
    u32 used = 0;
    while (used < len) {
        u64 n = complete(io, (IoOp){.kind = kind, .handle = handle, .offset = offset + used,
                                   .buf = buf + used, .len = len - used}, "write record");
        if (!n) die("docs smoke: write made no progress");
        used += (u32)n;
    }
}

static u32 record_size(const u8 *buf) {
    u32 len = (u32)buf[0] << 8 | buf[1];
    if (!len || len > MAX_RECORD) die("docs smoke: invalid record length");
    return len;
}

static u64 replay(Io *io, u64 log, u8 *frame, u64 *count) {
    u64 offset = 0;
    while (read_frame_part(io, IO_READ, log, offset, frame, HEADER)) {
        u32 len = record_size(frame);
        if (offset + HEADER + len > MAX_LOG) die("docs smoke: log size limit");
        offset += HEADER;
        if (!read_frame_part(io, IO_READ, log, offset, frame + HEADER, len))
            die("docs smoke: incomplete record");
        offset += len;
        (*count)++;
    }
    return offset;
}

static void check_cancel(Io *io, u64 listener, u8 *frame) {
    u64 client = complete(io, (IoOp){.kind = IO_ACCEPT, .handle = listener}, "accept idle client");
    IoOp recv = {.kind = IO_RECV, .handle = client, .buf = frame, .len = 1};
    IoOp extra = {.kind = IO_ACCEPT, .handle = listener};
    IoOp cancel = {.kind = IO_CANCEL, .buf = &recv};
    if (!io_submit(io, &recv) || io_submit(io, &extra) || !io_submit(io, &cancel))
        die("docs smoke: unexpected I/O capacity");
    bool cancelled = false, acknowledged = false;
    for (u32 i = 0; i < 2; i++) {
        IoOp *done;
        if (io_wait(io, &done, 1) != 1) die("docs smoke: missing completion");
        if (done == &recv && done->status == IO_ERR_CANCELLED) cancelled = true;
        else if (done == &cancel && !done->status) acknowledged = true;
        else die("docs smoke: expected idle client and successful cancel");
    }
    if (!cancelled || !acknowledged) die("docs smoke: incomplete cancellation");
    complete(io, (IoOp){.kind = IO_CLOSE, .handle = client}, "close idle client");
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    if (argc != 2) die("usage: docs_smoke EXISTING_LOG");
    Arena *a = arena_create(VM_GRANULE, VM_GRANULE);
    if (!a) die("docs smoke: cannot reserve arena");
    Io *io = io_create(a, 1);
    u8 *frame = new_array(a, u8, HEADER + MAX_RECORD);
    u64 log = checked_handle(io_open_log(argv[1]), "open existing log");
    u64 count = 0;
    u64 offset = replay(io, log, frame, &count);
    u16 port = 0;
    u64 listener = checked_handle(io_listen_loopback(&port), "listen on loopback");
    Out out = {0};
    out_text(&out, "ready ");
    out_u64(&out, port);
    out_char(&out, ' ');
    out_u64(&out, count);
    out_char(&out, '\n');
    out_flush(&out, 1);

    check_cancel(io, listener, frame);
    u64 client = complete(io, (IoOp){.kind = IO_ACCEPT, .handle = listener}, "accept writer");
    if (!read_frame_part(io, IO_RECV, client, 0, frame, HEADER)) die("docs smoke: empty request");
    u32 len = record_size(frame);
    if (offset + HEADER + len > MAX_LOG) die("docs smoke: log size limit");
    if (!read_frame_part(io, IO_RECV, client, 0, frame + HEADER, len))
        die("docs smoke: incomplete record");
    write_frame_part(io, IO_WRITE, log, offset, frame, HEADER + len);
    complete(io, (IoOp){.kind = IO_SYNC, .handle = log}, "durably sync log");
    write_frame_part(io, IO_SEND, client, 0, frame, HEADER + len);
    complete(io, (IoOp){.kind = IO_CLOSE, .handle = client}, "close writer");
    return 0;
}
