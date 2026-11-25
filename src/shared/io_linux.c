#include "io.h"
#include "linux.h"

enum {
    AF_INET = 2, SOCK_STREAM = 1, NONBLOCK = 0x800, CLOEXEC = 0x80000,
    IPPROTO_TCP = 6, TCP_NODELAY = 1,
    NOFOLLOW = 0x20000, RDWR = 2, LOCK_EX_NB = 6, MSG_NOSIGNAL = 0x4000,
    EP_ADD = 1, EP_DEL = 2, EP_MOD = 3, EP_IN = 1, EP_OUT = 4, EP_ERR = 8, EP_HUP = 16,
    ERR_INTR = 4, ERR_AGAIN = 11, ERR_ACCESS = 13, ERR_PIPE = 32, ERR_NOSPC = 28,
    ERR_ABORTED = 103, ERR_RESET = 104, ERR_NOTSUP = 95, ERR_DQUOT = 122
};

typedef struct Watch { u64 fd; IoOp *read, *write; } Watch;
#if defined(__x86_64__)
#define EPOLL_PACKED __attribute__((packed))
#else
#define EPOLL_PACKED
#endif
typedef struct EPOLL_PACKED EpollEvent {
    u32 events;
    u64 data;
} EpollEvent;
_Static_assert(sizeof(EpollEvent) == (
#if defined(__x86_64__)
    12
#else
    16
#endif
), "Linux epoll_event layout");

typedef struct Address4 { u16 family; u8 port[2], address[4], pad[8]; } Address4;
_Static_assert(sizeof(Address4) == 16, "Linux sockaddr_in layout");

struct Io {
    u64 queue;
    u32 depth, used;
    IoOp **slots;
    Watch *watches;
    IoOp *first, *last, *cancel;
};

static i64 close_fd(u64 fd) { return sys6(SYS_CLOSE, fd, 0, 0, 0, 0, 0); }

i64 io_listen_loopback(u16 *port) {
    Address4 addr = {AF_INET, {(u8)(*port >> 8), (u8)*port}, {127, 0, 0, 1}, {0}};
    u32 size = sizeof addr;
    i64 fd = sys6(SYS_SOCKET, AF_INET, SOCK_STREAM | NONBLOCK | CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    u64 s = (u64)fd;
    i32 enabled = 1;
    // Linux inherits TCP_NODELAY on accepted sockets.
    i64 r = sys6(SYS_SETSOCKOPT, s, IPPROTO_TCP, TCP_NODELAY, (usize)&enabled, sizeof enabled, 0);
    if (r >= 0) r = sys6(SYS_BIND, s, (usize)&addr, size, 0, 0, 0);
    if (r >= 0) r = sys6(SYS_LISTEN, s, 8, 0, 0, 0, 0);
    if (r >= 0) r = sys6(SYS_GETSOCKNAME, s, (usize)&addr, (usize)&size, 0, 0, 0);
    if (r < 0) { close_fd(s); return r; }
    *port = (u16)((u32)addr.port[0] << 8 | addr.port[1]);
    return fd;
}

static i64 open_file(const char *path, u32 mode) {
    i64 r;
    do r = sys6(SYS_OPENAT, (u64)-100, (usize)path, mode | NONBLOCK | NOFOLLOW | CLOEXEC, 0, 0, 0);
    while (r == -ERR_INTR);
    return r;
}

i64 io_open_read(const char *path) { return open_file(path, 0); }

i64 io_open_log(const char *path) {
    i64 fd = open_file(path, RDWR);
    if (fd < 0) return fd;
    i64 r;
    do r = sys6(SYS_FLOCK, (u64)fd, LOCK_EX_NB, 0, 0, 0, 0); while (r == -ERR_INTR);
    if (r < 0) { close_fd((u64)fd); return r; }
    return fd;
}

i64 io_resize_file(u64 fd, u64 size) {
    i64 r;
    do r = sys6(SYS_FTRUNCATE, fd, size, 0, 0, 0, 0); while (r == -ERR_INTR);
    return r;
}

Io *io_create(Arena *a, u32 depth) {
    if (!depth) die("io_create: depth must be positive");
    Io *io = new(a, Io);
    io->slots = new_array(a, IoOp *, depth);
    io->watches = new_array(a, Watch, depth);
    io->depth = depth;
    i64 r = sys6(SYS_EPOLL_CREATE1, CLOEXEC, 0, 0, 0, 0, 0);
    if (r < 0) die_os("epoll_create1", (u32)-r);
    io->queue = (u64)r;
    return io;
}

static i64 attempt(IoOp *op) {
    i64 r;
    do {
        u64 fd = op->handle;
        switch (op->kind) {
        case IO_READ: case IO_WRITE:
            r = sys6(op->kind == IO_READ ? SYS_PREAD : SYS_PWRITE,
                     fd, (usize)op->buf, op->len, op->offset, 0, 0);
            break;
        case IO_SEND:
            if (op->send_tail_len) {
                IoVec iov[2] = {{op->buf, op->len - op->send_tail_len}, {op->send_tail, op->send_tail_len}};
                struct {
                    void *name;
                    u32 name_len, pad;
                    IoVec *iov;
                    usize iov_len;
                    void *control;
                    usize control_len;
                    u32 flags, pad_end;
                } message = {.iov = iov, .iov_len = 2};
                r = sys6(SYS_SENDMSG, fd, (usize)&message, MSG_NOSIGNAL, 0, 0, 0);
                break;
            }
            /* Fall through for a contiguous send. */
            __attribute__((fallthrough));
        case IO_RECV:
            r = sys6(op->kind == IO_RECV ? SYS_RECVFROM : SYS_SENDTO,
                     fd, (usize)op->buf, op->len, op->kind == IO_SEND ? MSG_NOSIGNAL : 0, 0, 0);
            break;
        case IO_SYNC: r = sys6(SYS_FSYNC, fd, 0, 0, 0, 0, 0); break;
        case IO_CLOSE: return close_fd(fd);
        case IO_ACCEPT:
            r = sys6(SYS_ACCEPT4, fd, 0, 0, NONBLOCK | CLOEXEC, 0, 0);
            if (r == -ERR_ABORTED) r = -ERR_INTR;
            break;
        default: die("io: invalid operation");
        }
    } while (r == -ERR_INTR);
    return r;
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

static void finish(Io *io, IoOp *op, i64 result) {
    if (result < 0) {
        op->os[1] = (u64)-result;
        op->status = error_status((u32)-result);
    } else op->result = (u64)result;
    if (io->last) io->last->next = op;
    else io->first = op;
    io->last = op;
}

static void begin(IoOp *op) {
    op->state = IO_PENDING;
    op->status = 0;
    op->result = 0;
    op->next = 0;
    op->os[0] = op->os[1] = 0;
}

static bool socket_kind(u32 kind) { return kind == IO_RECV || kind == IO_SEND || kind == IO_ACCEPT; }

static i64 interest(Io *io, Watch *w, u32 cmd) {
    EpollEvent event = { .events = (w->read ? EP_IN : 0u) | (w->write ? EP_OUT : 0u), .data = (usize)w };
    return sys6(SYS_EPOLL_CTL, io->queue, cmd, w->fd, (usize)&event, 0, 0);
}

static i64 arm(Io *io, IoOp *op) {
    Watch *w = 0, *free = 0;
    for (u32 i = 0; i < io->depth; i++) {
        Watch *entry = io->watches + i;
        if (!entry->read && !entry->write) free = entry;
        else if (entry->fd == op->handle) { w = entry; break; }
    }
    u32 cmd = w ? EP_MOD : EP_ADD;
    if (!w) w = free;
    if (!w) die("io_submit: no free watch");
    IoOp **slot = op->kind == IO_SEND ? &w->write : &w->read;
    if (*slot) die("io_submit: conflicting socket operations");
    w->fd = op->handle;
    *slot = op;
    i64 r = interest(io, w, cmd);
    if (r < 0) *slot = 0;
    else op->os[0] = (usize)w;
    return r;
}

static i64 disarm(Io *io, IoOp *op) {
    Watch *w = (Watch *)(usize)op->os[0];
    IoOp **slot = op->kind == IO_SEND ? &w->write : &w->read;
    *slot = 0;
    i64 r = interest(io, w, w->read || w->write ? EP_MOD : EP_DEL);
    if (r < 0) *slot = op;
    else op->os[0] = 0;
    return r;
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
        bool armed = target->os[0] != 0;
        i64 r = armed ? disarm(io, target) : 0;
        if (armed && !r) {
            target->status = IO_ERR_CANCELLED;
            finish(io, target, 0);
        }
        finish(io, op, r);
        return true;
    }
    if (io->cancel && io->cancel->buf == op) die("io_submit: cancel still outstanding");
    if (io->used == io->depth) return false;
    u32 empty = io->depth;
    for (u32 i = 0; i < io->depth; i++) {
        IoOp *other = io->slots[i];
        if (!other) empty = i;
        else if (other->handle == op->handle &&
                 (op->kind == IO_CLOSE || other->kind == IO_CLOSE ||
                  (other->os[0] && socket_kind(op->kind) &&
                   (op->kind == IO_SEND) == (other->kind == IO_SEND))))
            die("io_submit: conflicting operations on handle");
    }
    io->slots[empty] = op;
    io->used++;
    begin(op);
    i64 r = attempt(op);
    if (r == -ERR_AGAIN && socket_kind(op->kind)) {
        r = arm(io, op);
        if (!r) return true;
    }
    finish(io, op, r);
    return true;
}

static void retry(Io *io, IoOp *op) {
    i64 r = attempt(op);
    if (r == -ERR_AGAIN) return;
    i64 err = disarm(io, op);
    if (err < 0) die_os("epoll_ctl remove completed operation", (u32)-err);
    finish(io, op, r);
}

u32 io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline) {
    if (!max || (!deadline && !io->used && !io->cancel)) die("io_wait: nothing to deliver");
    while (!io->first) {
        i64 timeout = -1;
        if (deadline) {
            u64 now = time_ns();
            if (now >= deadline) return 0;
            u64 left = deadline - now;
            timeout = (i64)min_size(left / 1000000 + (left % 1000000 != 0), 2147483647);
        }
        EpollEvent event;
        i64 n = sys6(SYS_EPOLL_PWAIT, io->queue, (usize)&event, 1, (u64)timeout, 0, 0);
        if (n == -ERR_INTR || !n) continue;
        if (n < 0) die_os("epoll_pwait", (u32)-n);
        Watch *w = (Watch *)(usize)event.data;
        if (w->read && (event.events & (EP_IN | EP_ERR | EP_HUP))) retry(io, w->read);
        if (w->write && (event.events & (EP_OUT | EP_ERR | EP_HUP))) retry(io, w->write);
    }
    u32 count = 0;
    while (count < max && io->first) {
        IoOp *op = io->first;
        io->first = op->next;
        if (!io->first) io->last = 0;
        if (op == io->cancel) io->cancel = 0;
        else {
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

u32 io_wait(Io *io, IoOp **done, u32 max) { return io_wait_until(io, done, max, 0); }
