#include "io.h"
#include "kernel_boot.h"
#include "tcp_greenfield.h"

enum { LISTENER = 100, JOURNAL = 101, JOURNAL_CAP = 16 * 1024 * 1024 };

typedef struct Pending {
    IoOp *op;
    bool ready, cancelled;
    u64 loaned, prefix_sent;
#ifdef GREENFIELD_TCP_DIRECT_RX
    usize direct_rx;
    bool read_posted;
#endif
} Pending;

struct Io {
    Pending *slots;
    u32 depth, cursor;
};

static u8 *journal;
static usize journal_len;

#ifdef GREENFIELD_DOCS_TLS
enum { TLS_CHAIN = 102, TLS_KEY = 103, TLS_HEADER = 16, TLS_CHAIN_LIMIT = 12288, TLS_KEY_LIMIT = 4096 };
static u32 tls_chain_size, tls_key_size;

static i64 block_read(u64 offset, void *dst, usize size) {
    BootBlockRead req = {.offset = offset, .buffer = dst, .size = size};
    return boot_call(BOOT_BLOCK_READ, (usize)&req, sizeof req);
}

static u32 disk_u32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static i64 tls_open(const char *path) {
    u64 handle = text_equal(path, "docs.chain.der") ? TLS_CHAIN :
                 text_equal(path, "docs.key.der") ? TLS_KEY : 0;
    if (!handle) return -2;
    if (!tls_chain_size) {
        i64 capacity = boot_call(BOOT_BLOCK_SIZE, 0, 0);
        if (capacity < TLS_HEADER) return -19;
        u8 header[TLS_HEADER];
        if (block_read(0, header, sizeof header) != sizeof header) return -5;
        if (memcmp(header, "GFDOCST1", 8)) return -22;
        u32 chain = disk_u32(header + 8), key = disk_u32(header + 12);
        if (!chain || chain > TLS_CHAIN_LIMIT || !key || key > TLS_KEY_LIMIT ||
            (u64)capacity != (TLS_HEADER + chain + key + 511u) / 512u * 512u) return -22;
        tls_chain_size = chain;
        tls_key_size = key;
    }
    return (i64)handle;
}
#endif

i64 io_open_log(const char *path) {
    if (journal || !text_equal(path, "docs.log")) return -22;
    journal = vm_reserve(JOURNAL_CAP);
    if (!journal) return -12;
    if (!vm_commit(journal, JOURNAL_CAP)) {
        vm_release(journal, JOURNAL_CAP);
        journal = 0;
        return -12;
    }
    return JOURNAL;
}

i64 io_open_read(const char *path) {
#ifdef GREENFIELD_DOCS_TLS
    return tls_open(path);
#else
    (void)path;
    return -95;
#endif
}

i64 io_resize_file(u64 handle, u64 size) {
    if (handle != JOURNAL || !journal || size > JOURNAL_CAP) return -22;
    usize n = (usize)size;
    if (n > journal_len) memset(journal + journal_len, 0, n - journal_len);
    journal_len = n;
    return 0;
}

i64 io_listen_loopback(unsigned short *port) {
    /* This backend is reachable only through the guest NIC's loopback-only host forward. */
    if (!*port) *port = 18443;
    return tcp_listen_requests(*port) ? LISTENER : -19;
}

Io *io_create(Arena *arena, u32 depth) {
    if (!depth || depth > 64) die("invalid guest I/O depth");
    Io *io = new(arena, Io);
    io->slots = new_array(arena, Pending, depth + 1);
    io->depth = depth;
    return io;
}

static void file_op(IoOp *op) {
#ifdef GREENFIELD_DOCS_TLS
    if (op->kind == IO_READ && tls_chain_size && (op->handle == TLS_CHAIN || op->handle == TLS_KEY)) {
        u32 size = op->handle == TLS_CHAIN ? tls_chain_size : tls_key_size;
        if (op->offset >= size || !op->len) return;
        u64 base = TLS_HEADER + (op->handle == TLS_CHAIN ? 0u : tls_chain_size);
        usize len = min_size(op->len, size - op->offset);
        i64 n = block_read(base + op->offset, op->buf, len);
        if (n != (i64)len) {
            op->status = IO_ERR_ACCESS;
            op->os[1] = 5;
        } else op->result = len;
        return;
    }
#endif
    if (op->handle != JOURNAL || !journal) {
        op->status = IO_ERR_ACCESS;
        op->os[1] = 9;
        return;
    }
    if (op->kind == IO_SYNC) return; /* Ordering boundary only: the journal is volatile. */
    if (op->kind == IO_READ) {
        if (op->offset >= journal_len) return;
        usize n = min_size(journal_len - (usize)op->offset, op->len);
        if (n) memcpy(op->buf, journal + (usize)op->offset, n);
        op->result = n;
        return;
    }
    if (op->offset > JOURNAL_CAP || op->len > JOURNAL_CAP - op->offset) {
        op->status = IO_ERR_NO_SPACE;
        op->os[1] = 28;
        return;
    }
    if (!op->len) return;
    usize at = (usize)op->offset;
    if (at > journal_len) memset(journal + journal_len, 0, at - journal_len);
    memcpy(journal + at, op->buf, op->len);
    journal_len = max_size(journal_len, at + op->len);
    op->result = op->len;
}

static bool advance(Pending *pending) {
    IoOp *op = pending->op;
    i64 result;
    switch (op->kind) {
    case IO_READ:
    case IO_WRITE:
    case IO_SYNC:
        file_op(op);
        return true;
    case IO_ACCEPT:
        if (op->handle != LISTENER) die("invalid guest listener");
        result = tcp_accept();
        break;
    case IO_RECV: result = op->len ? tcp_recv(op->handle, op->buf, op->len) : 0; break;
    case IO_SEND: {
        if (pending->loaned) {
            result = pending->cancelled ? TCP_CLOSED : tcp_loan_done(op->handle);
            if (result == TCP_AGAIN) break;
            const void *body = op->send_tail_len ? op->send_tail : op->buf;
            i64 busy = boot_call(BOOT_NET_TX_PENDING, (usize)body, pending->loaned);
            if (busy < 0) tcp_transport_error(busy);
            if (busy) return false; /* Do not recycle buffers while their DMA status is unknown. */
            if (pending->cancelled) {
                op->status = IO_ERR_CANCELLED;
                return true;
            }
            if (!result) result = (i64)(pending->prefix_sent + pending->loaned);
            break;
        }
        if (op->send_tail_len) {
            u32 prefix = op->len - op->send_tail_len;
            result = tcp_send(op->handle, op->buf, prefix);
            if (result != (i64)prefix) break;
            pending->prefix_sent = (u64)result;
        }
        const void *body = op->send_tail_len ? op->send_tail : op->buf;
        u32 len = op->send_tail_len ? op->send_tail_len : op->len;
        if ((op->send_loan || op->send_tail_len) && len >= 4096) {
            result = tcp_send_loan(op->handle, body, len);
            if (result > 0) { pending->loaned = (u64)result; return false; }
        } else {
            result = len ? tcp_send(op->handle, body, len) : 0;
        }
        if (pending->prefix_sent && result == TCP_AGAIN) result = 0;
        if (result >= 0) result += (i64)pending->prefix_sent;
        break;
    }
    case IO_CLOSE:
#ifdef GREENFIELD_DOCS_TLS
        if (op->handle == TLS_CHAIN || op->handle == TLS_KEY) return true;
#endif
        if (op->handle == JOURNAL && journal) {
            vm_release(journal, JOURNAL_CAP);
            journal = 0;
            journal_len = 0;
        } else tcp_close(op->handle);
        return true;
    default: die("unsupported guest I/O operation");
    }
    if (result == TCP_AGAIN) return false;
    if (result == TCP_CLOSED) op->status = IO_ERR_CLOSED;
    else op->result = (u64)result;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    if (op->kind == IO_RECV && result > 0) op->os[0] = time_ns();
#endif
    return true;
}

bool io_submit(Io *io, IoOp *op) {
    if (op->state == IO_PENDING || op->kind > IO_CANCEL || !io_send_layout_valid(op))
        die("invalid guest I/O submission");
    const bool cancel = op->kind == IO_CANCEL;
    u32 i = cancel ? io->depth : 0;
    if (!cancel) while (i < io->depth && io->slots[i].op) i++;
    if (io->slots[i].op || (!cancel && i == io->depth)) return false;
    op->state = IO_PENDING;
    op->status = 0;
    op->result = 0;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
    op->os[0] = 0;
#endif
    op->os[1] = 0;
    if (cancel) {
        Pending *target = 0;
        for (u32 j = 0; j < io->depth; j++) {
            if (io->slots[j].op == op->buf && io->slots[j].op) {
                target = &io->slots[j];
                break;
            }
        }
        if (!target) die("invalid guest I/O cancel target");
        if (!target->ready) {
            if (target->loaned) {
                tcp_abort_loan(target->op->handle);
                target->cancelled = true;
            } else {
                target->op->status = IO_ERR_CANCELLED;
                target->ready = true;
            }
        }
    }
    Pending *pending = &io->slots[i];
    *pending = (Pending){.op = op};
    pending->ready = cancel || advance(pending);
    return true;
}

u32 io_wait_until(Io *io, IoOp **done, u32 max, u64 deadline) {
    if (!max) return 0;
    u32 count = 0, slots = io->depth + 1;
    for (;;) {
#ifdef GREENFIELD_TCP_DIRECT_RX
        for (u32 i = 0; i < io->depth; i++) {
            Pending *p = &io->slots[i];
            if (p->op && !p->ready && p->op->kind == IO_RECV)
                p->read_posted = tcp_post_read(p->op->handle, p->op->buf, p->op->len, &p->direct_rx);
        }
#endif
        tcp_pump();
#ifdef GREENFIELD_TCP_DIRECT_RX
        for (u32 i = 0; i < io->depth; i++) {
            Pending *p = &io->slots[i];
            if (!p->read_posted) continue;
            tcp_end_read(p->op->handle);
            p->read_posted = false;
            if (!p->direct_rx) continue;
            p->op->result = p->direct_rx;
            p->ready = true;
#ifdef GREENFIELD_DOCS_BENCH_TRACE
            p->op->os[0] = time_ns();
#endif
        }
#endif
        for (u32 n = 0; n < slots && count < max; n++) {
            u32 i = (io->cursor + n) % slots;
            Pending *p = &io->slots[i];
            if (p->op && (p->ready || advance(p))) {
                p->op->state = IO_DONE;
                done[count++] = p->op;
                p->op = 0;
            }
        }
        io->cursor = (io->cursor + 1) % slots;
        u64 now = time_ns();
        if (count || (deadline && now >= deadline)) return count;
        u64 at = tcp_deadline();
        if (!at || (deadline && deadline < at)) at = deadline;
        u64 delay = at ? (at > now ? at - now : 1000) : BOOT_NET_NO_DEADLINE;
        if (!tcp_available()) {
            sleep_ns(min_size(delay, 250000000));
            continue;
        }
        i64 slept = boot_call(BOOT_NET_IDLE, (usize)delay, 0);
        if (slept) tcp_transport_error(slept);
    }
}

u32 io_wait(Io *io, IoOp **done, u32 max) {
    return io_wait_until(io, done, max, 0);
}
