#ifndef GREENFIELD_IO_H
#define GREENFIELD_IO_H
#include "memory.h"

typedef struct Io Io;
typedef struct IoOp IoOp;
enum {
    IO_READ, IO_WRITE, IO_RECV, IO_SEND, IO_ACCEPT, IO_CLOSE, IO_SYNC, IO_CANCEL
};
enum { IO_IDLE, IO_PENDING, IO_DONE };
enum {
    IO_ERR_CANCELLED = -1, IO_ERR_CLOSED = -2, IO_ERR_ACCESS = -3,
    IO_ERR_NO_SPACE = -4, IO_ERR_UNSUPPORTED = -5, IO_ERR_OTHER = -6
};

struct IoOp {
    u32 kind, state;
    i32 status;
    u32 len;
    u64 result, handle;
    void *buf;
    u64 offset;
    void *user;
    IoOp *next;
    u64 os[2];
    /* IO_SEND only: optional immutable suffix; len includes both spans. */
    const void *send_tail;
    u32 send_tail_len;
    bool send_loan; /* IO_SEND only: the backend may retain the spans until completion. */
};

typedef struct IoVec { const void *base; usize len; } IoVec;

static inline bool io_send_layout_valid(const IoOp *op) {
    if (op->kind != IO_SEND) return !op->send_tail_len && !op->send_loan;
    return !op->send_tail_len || (op->send_tail && op->send_tail_len < op->len);
}

/* Single owner. Pending operations and buffers belong to Io until delivered.
 * A cancel reserves its own slot; its target's IoOp lives until both arrive. */
Io *io_create(Arena *a, u32 depth);
bool io_submit(Io *io, IoOp *op);
u32 io_wait(Io *io, IoOp **done, u32 max);
/* Same delivery rules as io_wait; returns zero at a monotonic time_ns deadline. */
u32 io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline);

/* Startup helpers return a handle or negative OS error. A zero port asks the
 * kernel to select one. The log must be an existing regular file. */
i64 io_listen_loopback(u16 *port);
i64 io_open_log(const char *path);
i64 io_open_read(const char *path);
i64 io_resize_file(u64 handle, u64 size);

#endif
