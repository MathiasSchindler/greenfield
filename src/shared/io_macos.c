#include "io.h"
#include "darwin.h"

enum {
    O_RDWR = 2, O_NONBLOCK = 4, O_EXLOCK = 0x20, O_NOFOLLOW = 0x100,
    F_GETFL = 3, F_SETFL = 4, F_FULLFSYNC = 51, F_SETNOSIGPIPE = 73,
    AF_INET = 2, SOCK_STREAM = 1,
    ERR_INTR = 4, ERR_ACCESS = 13, ERR_PIPE = 32, ERR_NOSPC = 28,
    ERR_AGAIN = 35, ERR_NOTSUP = 45, ERR_RESET = 54, ERR_DQUOT = 69,
    EV_ADD = 1, EV_DELETE = 2, EV_ONESHOT = 0x10, EV_ERROR = 0x4000
};
enum { EVFILT_READ = -1, EVFILT_WRITE = -2 };

typedef struct Kevent {
    usize ident;
    short filter;
    u16 flags;
    u32 fflags;
    i64 data;
    IoOp *op;
} Kevent;
_Static_assert(sizeof(Kevent) == 32, "Darwin kevent layout");

typedef struct Address4 {
    u8 len, family, port[2], address[4], pad[8];
} Address4;
_Static_assert(sizeof(Address4) == 16, "Darwin sockaddr_in layout");

struct Io {
    u64 queue;
    u32 depth, used;
    IoOp **slots;
    IoOp *first, *last, *cancel;
};

static i64 fcntl_call(u64 fd, u32 cmd, u64 arg) {
    i64 r;
    do r = darwin_call(D_FCNTL, fd, cmd, arg, 0, 0, 0); while (r == -ERR_INTR);
    return r;
}

static i64 socket_setup(u64 fd) {
    i64 r = fcntl_call(fd, F_GETFL, 0);
    if (r >= 0) r = fcntl_call(fd, F_SETFL, (u64)r | O_NONBLOCK);
    if (r >= 0) r = fcntl_call(fd, F_SETNOSIGPIPE, 1);
    return r;
}

i64 io_listen_loopback(u16 *port) {
    Address4 addr = {16, AF_INET, {(u8)(*port >> 8), (u8)*port}, {127, 0, 0, 1}, {0}};
    u32 n = sizeof addr;
    i64 fd = darwin_call(D_SOCKET, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
    if (fd < 0) return fd;
    u64 s = (u64)fd;
    i64 r = socket_setup(s);
    if (r >= 0) r = darwin_call(D_BIND, s, (usize)&addr, n, 0, 0, 0);
    if (r >= 0) r = darwin_call(D_LISTEN, s, 8, 0, 0, 0, 0);
    if (r >= 0) r = darwin_call(D_GETSOCKNAME, s, (usize)&addr, (usize)&n, 0, 0, 0);
    if (r < 0) {
        darwin_call(D_CLOSE, s, 0, 0, 0, 0, 0);
        return r;
    }
    *port = (u16)((u32)addr.port[0] << 8 | addr.port[1]);
    return fd;
}

i64 io_open_log(const char *path) {
    i64 r;
    do r = darwin_call(D_OPEN, (usize)path, O_RDWR | O_NONBLOCK | O_EXLOCK | O_NOFOLLOW,
                       0, 0, 0, 0);
    while (r == -ERR_INTR);
    return r;
}

i64 io_open_read(const char *path) {
    i64 r;
    do r = darwin_call(D_OPEN, (usize)path, O_NONBLOCK | O_NOFOLLOW, 0, 0, 0, 0);
    while (r == -ERR_INTR);
    return r;
}

i64 io_resize_file(u64 handle, u64 size) {
    i64 r;
    do r = darwin_call(D_FTRUNCATE, handle, size, 0, 0, 0, 0); while (r == -ERR_INTR);
    return r;
}

Io *io_create(Arena *a, u32 depth) {
    if (!depth) die("io_create: depth must be positive");
    Io *io = new(a, Io);
    io->slots = new_array(a, IoOp *, depth);
    io->depth = depth;
    i64 r = darwin_call(D_KQUEUE, 0, 0, 0, 0, 0, 0);
    if (r < 0) die_os("kqueue", (u32)-r);
    io->queue = (u64)r;
    return io;
}

static i64 event(Io *io, Kevent *change, Kevent *ready, u64 deadline) {
    i64 r;
    do {
        struct { i64 sec, nsec; } timeout;
        if (deadline) {
            u64 now = time_ns();
            if (now >= deadline) return 0;
            u64 left = deadline - now;
            timeout.sec = (i64)(left / 1000000000);
            timeout.nsec = (i64)(left % 1000000000);
        }
        r = darwin_call(D_KEVENT, io->queue, (usize)change, change != 0,
                        (usize)ready, ready != 0, deadline ? (usize)&timeout : 0);
    } while (r == -ERR_INTR);
    return r;
}

static short filter(u32 kind) {
    return kind == IO_SEND ? EVFILT_WRITE : EVFILT_READ;
}

static bool is_socket(u32 kind) {
    return kind == IO_ACCEPT || kind == IO_RECV || kind == IO_SEND;
}

static i64 watch(Io *io, IoOp *op, u16 flags) {
    Kevent k = {op->handle, filter(op->kind), flags, 0, 0, op};
    return event(io, &k, 0, 0);
}

static i32 error_status(u32 code) {
    switch (code) {
        case ERR_PIPE: case ERR_RESET: return IO_ERR_CLOSED;
        case ERR_ACCESS: return IO_ERR_ACCESS;
        case ERR_NOSPC: case ERR_DQUOT: return IO_ERR_NO_SPACE;
        case ERR_NOTSUP: return IO_ERR_UNSUPPORTED;
        default: return IO_ERR_OTHER;
    }
}

static void finish(Io *io, IoOp *op, i64 r) {
    if (r < 0) {
        op->os[1] = (u64)-r;
        op->status = error_status((u32)-r);
    } else {
        op->result = (u64)r;
    }
    if (io->last) io->last->next = op;
    else io->first = op;
    io->last = op;
}

static i64 attempt(IoOp *op) {
    i64 r;
    do {
        switch (op->kind) {
        case IO_READ: case IO_WRITE:
            r = darwin_call(op->kind == IO_READ ? D_PREAD : D_PWRITE,
                            op->handle, (usize)op->buf, op->len, op->offset, 0, 0);
            break;
        case IO_SEND:
            if (op->send_tail_len) {
                IoVec iov[2] = {{op->buf, op->len - op->send_tail_len}, {op->send_tail, op->send_tail_len}};
                r = darwin_call(D_WRITEV, op->handle, (usize)iov, 2, 0, 0, 0);
                break;
            }
            __attribute__((fallthrough));
        case IO_RECV:
            r = darwin_call(op->kind == IO_RECV ? D_READ : D_WRITE,
                            op->handle, (usize)op->buf, op->len, 0, 0, 0);
            break;
        case IO_SYNC:
            return fcntl_call(op->handle, F_FULLFSYNC, 0);
        case IO_CLOSE:
            return darwin_call(D_CLOSE, op->handle, 0, 0, 0, 0, 0);
        case IO_ACCEPT:
            r = darwin_call(D_ACCEPT, op->handle, 0, 0, 0, 0, 0);
            if (r >= 0) {
                i64 setup = socket_setup((u64)r);
                if (setup < 0) {
                    darwin_call(D_CLOSE, (u64)r, 0, 0, 0, 0, 0);
                    return setup;
                }
            }
            break;
        default:
            die("io: invalid operation");
        }
    } while (r == -ERR_INTR);
    return r;
}

static void run(Io *io, IoOp *op) {
    i64 r = attempt(op);
    if (r == -ERR_AGAIN && is_socket(op->kind)) {
        r = watch(io, op, EV_ADD | EV_ONESHOT);
        if (r == 0) {
            op->os[0] = 1;
            return;
        }
    }
    finish(io, op, r);
}

static void begin(IoOp *op) {
    op->state = IO_PENDING;
    op->status = 0;
    op->result = 0;
    op->next = 0;
    op->os[0] = op->os[1] = 0;
}

bool io_submit(Io *io, IoOp *op) {
    if (op->state != IO_IDLE || op->kind > IO_CANCEL || !io_send_layout_valid(op))
        die("io_submit: invalid operation");
    if (op->kind == IO_CANCEL) {
        if (io->cancel) {
            if (io->cancel->buf == op->buf) die("io_submit: duplicate cancel");
            return false;
        }
        IoOp *target = op->buf;
        u32 i = 0;
        while (i < io->depth && io->slots[i] != target) i++;
        if (!target || i == io->depth) die("io_submit: invalid cancel target");
        io->cancel = op;
        begin(op);
        i64 r = 0;
        /* Only a registered socket operation is not already queued for delivery. */
        if (target->os[0]) {
            r = watch(io, target, EV_DELETE);
            if (r == 0) {
                target->os[0] = 0;
                target->status = IO_ERR_CANCELLED;
                finish(io, target, 0);
            }
        }
        finish(io, op, r);
        return true;
    }
    if (io->cancel && io->cancel->buf == op) die("io_submit: cancel still outstanding");
    if (io->used == io->depth) return false;
    u32 empty = io->depth;
    for (u32 i = 0; i < io->depth; i++) {
        IoOp *other = io->slots[i];
        if (!other) {
            empty = i;
        } else if (other->handle == op->handle &&
                   (op->kind == IO_CLOSE || other->kind == IO_CLOSE ||
                    (other->os[0] && is_socket(op->kind) &&
                     filter(op->kind) == filter(other->kind)))) {
            die("io_submit: conflicting operations on handle");
        }
    }
    io->slots[empty] = op;
    io->used++;
    begin(op);
    run(io, op);
    return true;
}

u32 io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline) {
    if (!max || (!deadline && !io->used && !io->cancel)) die("io_wait: nothing to deliver");
    while (!io->first) {
        Kevent k;
        i64 r = event(io, 0, &k, deadline);
        if (r < 0) die_os("kevent wait", (u32)-r);
        if (!r) {
            if (deadline) return 0;
            continue;
        }
        IoOp *op = k.op;
        op->os[0] = 0;
        if (k.flags & EV_ERROR) finish(io, op, -k.data);
        else run(io, op);
    }
    u32 count = 0;
    while (count < max && io->first) {
        IoOp *op = io->first;
        io->first = op->next;
        if (!io->first) io->last = 0;
        if (op == io->cancel) {
            io->cancel = 0;
        } else {
            u32 i = 0;
            while (i < io->depth && io->slots[i] != op) i++;
            if (i == io->depth) die("io_wait: unexpected completion");
            io->slots[i] = 0;
            io->used--;
        }
        op->next = 0;
        op->state = IO_DONE;
        done[count++] = op;
    }
    return count;
}

u32 io_wait(Io *io, IoOp **done, u32 max) {
    return io_wait_until(io, done, max, 0);
}
