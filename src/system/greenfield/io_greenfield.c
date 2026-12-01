#include "io_greenfield.h"
#include "kernel_boot.h"
#ifdef GREENFIELD_DOCS_NVME
#include "crypto/sha256.h"
#endif

enum { LISTENER = 100, JOURNAL = 101, JOURNAL_CAP = 16 * 1024 * 1024 };

typedef struct Pending {
    IoOp *op;
    bool ready, cancelled;
    u64 loaned, prefix_sent;
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
    u64 block_token;
#endif
#ifdef GREENFIELD_TCP_DIRECT_RX
    usize direct_rx;
    bool read_posted;
#endif
} Pending;

struct Io {
    Pending *slots;
    TcpLoop *tcp;
    u32 depth, cursor;
};

static u8 *journal;
static usize journal_len;

#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
static bool listening;

static i64 block_read(u64 offset, void *dst, usize size) {
    BootBlockRead req = {.offset = offset, .buffer = dst, .size = size};
    return boot_call(BOOT_BLOCK_READ, (usize)&req, sizeof req);
}

static i64 block_step(Pending *pending, u32 kind, u64 offset, void *buf, u32 bytes) {
    if (!pending->block_token) {
        BootBlockSubmit req = {.kind = kind, .offset = offset, .size = bytes,
            .buffer = kind == BOOT_BLOCK_OUT ? buf : 0};
        i64 rc = boot_call(BOOT_BLOCK_SUBMIT, (usize)&req, sizeof req);
        if (rc <= 0) return rc;
        pending->block_token = (u64)rc;
        return BOOT_BLOCK_BUSY;
    }
    BootBlockCollect req = {.token = pending->block_token};
    if (kind == BOOT_BLOCK_IN && !pending->cancelled) {
        req.buffer = buf;
        req.size = bytes;
    }
    i64 rc = boot_call(BOOT_BLOCK_COLLECT, (usize)&req, sizeof req);
    if (rc != BOOT_BLOCK_BUSY) pending->block_token = 0;
    return rc;
}

static bool block_error(IoOp *op) {
    op->status = IO_ERR_ACCESS;
    op->os[1] = 5;
    return true;
}
#endif

#ifdef GREENFIELD_DOCS_TLS
enum { TLS_CHAIN = 102, TLS_KEY = 103, TLS_HEADER = 16, TLS_CHAIN_LIMIT = 12288, TLS_KEY_LIMIT = 4096 };
static u32 tls_chain_size, tls_key_size;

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

static bool tls_block_read(Pending *pending) {
    IoOp *op = pending->op;
    u32 size = op->handle == TLS_CHAIN ? tls_chain_size : tls_key_size;
    if (op->offset >= size || !op->len) return true;
    u32 len = (u32)min_size(op->len, size - op->offset);
    u64 base = TLS_HEADER + (op->handle == TLS_CHAIN ? 0u : tls_chain_size);
    i64 rc = block_step(pending, BOOT_BLOCK_IN, base + op->offset, op->buf, len);
    if (rc == BOOT_BLOCK_BUSY) return false;
    if (rc != len) return block_error(op);
    if (pending->cancelled) op->status = IO_ERR_CANCELLED;
    else op->result = len;
    return true;
}
#endif

#ifdef GREENFIELD_DOCS_NVME
enum { DISK_PAGE = 4096, BANK_SIZE = DISK_PAGE + JOURNAL_CAP, DISK_SIZE = DISK_PAGE + 2 * BANK_SIZE };
#define JOURNAL_MAGIC 0x31304b4e41424647ull /* GFBANK01 */
typedef struct JournalHeader {
    u64 magic, generation, size;
    u8 hash[CRYPTO_SHA256_DIGEST_SIZE];
} JournalHeader;
static u64 generation;
static u32 bank, sync_at, sync_phase;
static usize bank_prefix[2];
static bool dirty, write_failed;
static Pending *sync_owner;
static _Alignas(DISK_PAGE) u8 journal_header[DISK_PAGE];

static u64 bank_offset(u32 index) { return DISK_PAGE + (u64)index * BANK_SIZE; }

static void journal_changed(usize offset) {
    dirty = true;
    for (u32 i = 0; i < 2; i++) bank_prefix[i] = min_size(bank_prefix[i], offset);
}

static void journal_hash(const JournalHeader *header, u8 hash[CRYPTO_SHA256_DIGEST_SIZE]) {
    CryptoSha256Context ctx;
    crypto_sha256_init(&ctx);
    crypto_sha256_update(&ctx, (const u8 *)header, __builtin_offsetof(JournalHeader, hash));
    crypto_sha256_update(&ctx, journal, (usize)header->size);
    crypto_sha256_final(&ctx, hash);
}

static i64 journal_open_disk(void) {
    if (boot_call(BOOT_BLOCK_CLAIM, 0, 0)) return -16;
    u8 magic[8];
    if (boot_call(BOOT_BLOCK_SIZE, 0, 0) != DISK_SIZE ||
        block_read(0, magic, sizeof magic) != sizeof magic || memcmp(magic, "GFDOCSJ1", sizeof magic))
        return -22;
    JournalHeader headers[2];
    for (u32 i = 0; i < 2; i++)
        if (block_read(bank_offset(i), &headers[i], sizeof headers[i]) != sizeof headers[i]) return -5;
    u32 start = headers[0].generation >= headers[1].generation ? 0 : 1;
    for (u32 n = 0; n < 2; n++) {
        u32 index = start ^ n;
        const JournalHeader *header = &headers[index];
        if (header->magic != JOURNAL_MAGIC || !header->generation || header->size > JOURNAL_CAP) continue;
        for (usize off = 0; off < header->size;) {
            usize len = min_size(BOOT_BLOCK_MAX, header->size - off);
            if (block_read(bank_offset(index) + DISK_PAGE + off, journal + off, len) != (i64)len) return -5;
            off += len;
        }
        u8 hash[CRYPTO_SHA256_DIGEST_SIZE];
        journal_hash(header, hash);
        if (memcmp(hash, header->hash, sizeof hash)) continue;
        if (n) warn("docs: newer NVMe journal bank invalid; recovered previous commit");
        journal_len = (usize)header->size;
        generation = header->generation;
        bank = index;
        bank_prefix[index] = journal_len;
        return JOURNAL;
    }
    return -5;
}

static bool journal_sync(Pending *pending) {
    if (write_failed || generation == (u64)-1) return block_error(pending->op);
    if (sync_owner && sync_owner != pending) return false;
    if (!dirty) return true;
    if (!sync_owner) {
        sync_owner = pending;
        sync_at = (u32)bank_prefix[bank ^ 1] & ~(u32)(DISK_PAGE - 1);
        sync_phase = 0;
        usize end = (journal_len + DISK_PAGE - 1) & ~(usize)(DISK_PAGE - 1);
        memset(journal + journal_len, 0, end - journal_len);
        memset(journal_header, 0, sizeof journal_header);
        JournalHeader header = {.magic = JOURNAL_MAGIC, .generation = generation + 1, .size = journal_len};
        journal_hash(&header, header.hash);
        memcpy(journal_header, &header, sizeof header);
    }
    // Keep the old bank intact until the new data and its commit record have both been flushed.
    u64 base = bank_offset(bank ^ 1);
    u32 limit = ((u32)journal_len + DISK_PAGE - 1) & ~(u32)(DISK_PAGE - 1);
    if (!sync_phase && sync_at == limit) sync_phase = 1;
    u32 bytes = 0;
    i64 rc;
    if (!sync_phase) {
        bytes = (u32)min_size(DISK_PAGE, limit - sync_at);
        rc = block_step(pending, BOOT_BLOCK_OUT, base + DISK_PAGE + sync_at, journal + sync_at, bytes);
    } else if (sync_phase == 2) {
        bytes = DISK_PAGE;
        rc = block_step(pending, BOOT_BLOCK_OUT, base, journal_header, bytes);
    } else rc = block_step(pending, BOOT_BLOCK_FLUSH, 0, 0, 0);
    if (rc == BOOT_BLOCK_BUSY) return false;
    if (rc != bytes) {
        sync_owner = 0;
        write_failed = true;
        warn("docs: NVMe journal commit failed");
        return block_error(pending->op);
    }
    if (!sync_phase) { sync_at += bytes; return false; }
    if (++sync_phase < 4) return false;
    bank ^= 1;
    bank_prefix[bank] = journal_len;
    generation++;
    dirty = false;
    sync_owner = 0;
    if (pending->cancelled) pending->op->status = IO_ERR_CANCELLED;
    return true;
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
#ifdef GREENFIELD_DOCS_NVME
    i64 result = journal_open_disk();
    if (result < 0) {
        vm_release(journal, JOURNAL_CAP);
        journal = 0;
    }
    return result;
#else
    return JOURNAL;
#endif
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
#ifdef GREENFIELD_DOCS_NVME
    if (write_failed || sync_owner) return -5;
    if (size != journal_len) journal_changed(min_size((usize)size, journal_len));
#endif
    usize n = (usize)size;
    if (n > journal_len) memset(journal + journal_len, 0, n - journal_len);
    journal_len = n;
    return 0;
}

i64 io_listen_loopback(unsigned short *port) {
    /* This backend is reachable only through the guest NIC's loopback-only host forward. */
    if (!*port) *port = 18443;
    if (!tcp_listen_requests(*port)) return -19;
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
    listening = true;
#endif
    return LISTENER;
}

Io *io_create(Arena *arena, u32 depth) {
    return io_create_with_tcp(arena, depth, tcp_default_loop());
}

Io *io_create_with_tcp(Arena *arena, u32 depth, TcpLoop *loop) {
    if (!depth || depth > 64) die("invalid guest I/O depth");
    Io *io = new(arena, Io);
    io->slots = new_array(arena, Pending, depth + 1);
    io->depth = depth;
    io->tcp = loop;
    return io;
}

i64 io_listen_shared(Io *io, u16 port, u32 cpu_mask) {
    return tcp_loop_listen_shared(io->tcp, port, cpu_mask) ? LISTENER : -19;
}

static void file_op(IoOp *op) {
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
#ifdef GREENFIELD_DOCS_NVME
    journal_changed(min_size(at, journal_len));
#endif
    if (at > journal_len) memset(journal + journal_len, 0, at - journal_len);
    memcpy(journal + at, op->buf, op->len);
    journal_len = max_size(journal_len, at + op->len);
    op->result = op->len;
}

static bool advance(Io *io, Pending *pending) {
    IoOp *op = pending->op;
    i64 result;
    switch (op->kind) {
    case IO_READ:
#ifdef GREENFIELD_DOCS_TLS
        if (tls_chain_size && (op->handle == TLS_CHAIN || op->handle == TLS_KEY))
            return tls_block_read(pending);
#endif
        file_op(op);
        return true;
    case IO_WRITE:
#ifdef GREENFIELD_DOCS_NVME
        if (op->handle == JOURNAL) {
            if (write_failed) return block_error(op);
            if (sync_owner) return false;
        }
#endif
        file_op(op);
        return true;
    case IO_SYNC:
#ifdef GREENFIELD_DOCS_NVME
        if (op->handle == JOURNAL && journal) return journal_sync(pending);
#endif
        file_op(op);
        return true;
    case IO_ACCEPT:
        if (op->handle != LISTENER) die("invalid guest listener");
        result = tcp_loop_accept(io->tcp);
        break;
    case IO_RECV: result = op->len ? tcp_loop_recv(io->tcp, op->handle, op->buf, op->len) : 0; break;
    case IO_SEND: {
        if (pending->loaned) {
            result = pending->cancelled ? TCP_CLOSED : tcp_loop_loan_done(io->tcp, op->handle);
            if (result == TCP_AGAIN) break;
            const void *body = op->send_tail_len ? op->send_tail : op->buf;
            i64 busy = boot_call(BOOT_NET_TX_PENDING, (usize)body, pending->loaned);
            if (busy < 0) tcp_loop_transport_error(io->tcp, busy);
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
            result = tcp_loop_send(io->tcp, op->handle, op->buf, prefix);
            if (result != (i64)prefix) break;
            pending->prefix_sent = (u64)result;
        }
        const void *body = op->send_tail_len ? op->send_tail : op->buf;
        u32 len = op->send_tail_len ? op->send_tail_len : op->len;
        if ((op->send_loan || op->send_tail_len) && len >= 4096) {
            result = tcp_loop_send_loan(io->tcp, op->handle, body, len);
            if (result > 0) { pending->loaned = (u64)result; return false; }
        } else {
            result = len ? tcp_loop_send(io->tcp, op->handle, body, len) : 0;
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
#ifdef GREENFIELD_DOCS_NVME
            if (sync_owner) return false;
#endif
            vm_release(journal, JOURNAL_CAP);
            journal = 0;
            journal_len = 0;
        } else tcp_loop_close(io->tcp, op->handle);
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
                tcp_loop_abort_loan(io->tcp, target->op->handle);
                target->cancelled = true;
#ifdef GREENFIELD_DOCS_NVME
            } else if (sync_owner == target) {
                target->cancelled = true;
#endif
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
            } else if (target->block_token) {
                target->cancelled = true;
#endif
            } else {
                target->op->status = IO_ERR_CANCELLED;
                target->ready = true;
            }
        }
    }
    Pending *pending = &io->slots[i];
    *pending = (Pending){.op = op};
    pending->ready = cancel || advance(io, pending);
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
                p->read_posted = tcp_loop_post_read(io->tcp, p->op->handle, p->op->buf, p->op->len, &p->direct_rx);
        }
#endif
        tcp_loop_pump(io->tcp);
#ifdef GREENFIELD_TCP_DIRECT_RX
        for (u32 i = 0; i < io->depth; i++) {
            Pending *p = &io->slots[i];
            if (!p->read_posted) continue;
            tcp_loop_end_read(io->tcp, p->op->handle);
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
            if (p->op && (p->ready || advance(io, p))) {
                p->op->state = IO_DONE;
                done[count++] = p->op;
                p->op = 0;
            }
        }
        io->cursor = (io->cursor + 1) % slots;
        u64 now = time_ns();
        if (count || (deadline && now >= deadline)) return count;
        u64 at = tcp_loop_deadline(io->tcp);
        if (!at || (deadline && deadline < at)) at = deadline;
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
        for (u32 i = 0; i < io->depth; i++) {
            const Pending *p = &io->slots[i];
            if (!p->op || p->ready) continue;
#ifdef GREENFIELD_DOCS_TLS
            bool disk_io = p->op->kind == IO_READ && (p->op->handle == TLS_CHAIN || p->op->handle == TLS_KEY);
#else
            bool disk_io = p->op->kind == IO_SYNC && p->op->handle == JOURNAL;
#endif
            if (disk_io) {
                u64 poll = now + 1000000;
                if (!at || poll < at) at = poll;
                break;
            }
        }
#endif
        u64 delay = at ? (at > now ? at - now : 1000) : BOOT_NET_NO_DEADLINE;
#if defined(GREENFIELD_DOCS_TLS) || defined(GREENFIELD_DOCS_NVME)
        if (!listening && at) {
            sleep_ns((usize)delay);
            continue;
        }
#endif
        if (!tcp_loop_available(io->tcp)) {
            if (io->tcp != tcp_default_loop()) die("guest shared listener: network transport unavailable");
            sleep_ns(min_size(delay, 250000000));
            continue;
        }
        i64 slept = boot_call(BOOT_NET_IDLE, (usize)delay, 0);
        if (slept) tcp_loop_transport_error(io->tcp, slept);
    }
}

u32 io_wait(Io *io, IoOp **done, u32 max) {
    return io_wait_until(io, done, max, 0);
}
