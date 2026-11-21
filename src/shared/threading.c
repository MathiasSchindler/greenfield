#include "threading.h"
#include "platform.h"
#include "diagnostics.h"

#define BOARD_SLOTS 64u
typedef struct Job Job;
struct Job { bool (*help)(Job *j, Ctx *c, usize max); };
#define JOB_DRAIN ((Job *)1)
typedef struct Slot {
    _Alignas(CACHE_LINE) Job *job;
    _Alignas(CACHE_LINE) u32 refs;
} Slot;

_Static_assert(sizeof(Slot) == 2 * CACHE_LINE, "two board cache lines");
_Static_assert(__builtin_offsetof(Slot, refs) == CACHE_LINE, "independent refs");

static Slot board[BOARD_SLOTS];
static _Alignas(CACHE_LINE) u32 epoch;
static _Alignas(CACHE_LINE) u32 sleepers;
static Ctx contexts[WORKERS_MAX];
static u32 requested, width;
static bool started;

#ifdef RT_STRESS
typedef struct Delay { _Alignas(CACHE_LINE) u32 seed; } Delay;
static Delay delay[WORKERS_MAX];
static void step(Ctx *c) {
    u32 s = delay[c->worker].seed * 1664525u + 1013904223u;
    delay[c->worker].seed = s;
    for (u32 n = s >> 28; n; n--) cpu_relax();
}
#else
static void step(Ctx *c) { (void)c; }
#endif

u32 executor_requested_width(void) {
    if (!requested) width = requested = platform_width();
    return requested;
}

u32 executor_width(void) {
    (void)executor_requested_width();
    return width;
}

static bool board_help(Ctx *c) {
    DIAG_COUNT(DC_BOARD_SCAN, c, BOARD_SLOTS);
    bool did = false;
    for (u32 i = 0; i < BOARD_SLOTS; i++) {
        if ((usize)load_relaxed(&board[i].job) <= 1) continue;
        fetch_add(&board[i].refs, 1);
        step(c);
        Job *j = load(&board[i].job);
        if ((usize)j > 1) did |= j->help(j, c, USIZE_MAX);
        bool last = fetch_sub(&board[i].refs, 1) == 1;
        step(c);
        if (last && load(&board[i].job) == JOB_DRAIN) wake_all(&board[i].refs);
    }
    return did;
}

static _Noreturn void worker_main(void *arg) {
    Ctx *c = arg;
    diagnostics_worker(c->worker);
    for (;;) {
        u32 e = load(&epoch);
        step(c);
        if (board_help(c)) continue;
        bool changed = false;
        for (u32 spin = 1; spin <= 64 && !changed; spin <<= 1) {
            for (u32 k = 0; k < spin; k++) cpu_relax();
            changed = load(&epoch) != e;
        }
        if (changed) continue;
        fetch_add(&sleepers, 1);
        step(c);
        wait32(&epoch, e);
        fetch_sub(&sleepers, 1);
    }
}

void executor_start(void) {
    (void)executor_requested_width();
    if (started) return;
    started = true;
    for (u32 i = 0; i < requested; i++) contexts[i].worker = i;
    for (u32 i = 1; i < requested; i++)
        if (!thread_start(worker_main, &contexts[i])) { width = i; break; }
}

static int board_publish(Job *j, Ctx *c) {
    for (u32 i = 0; i < BOARD_SLOTS; i++) {
        Job *expect = 0;
        if (!load_relaxed(&board[i].job) && cas(&board[i].job, &expect, j)) {
            fetch_add(&epoch, 1);
            step(c);
            return (int)i;
        }
    }
    return -1;
}

static void board_wake(usize want, Ctx *c) {
    step(c);
    u32 s = load(&sleepers);
    if (!s || !want) return;
    if (want >= s) wake_all(&epoch);
    else while (want--) wake_one(&epoch);
}

static void board_retire(int i, Ctx *c) {
    DIAG_BEGIN(timing, DS_BOARD_RETIRE, c->worker, 1, 0);
    store(&board[i].job, JOB_DRAIN);
    step(c);
    u32 r;
    while ((r = load(&board[i].refs))) wait32(&board[i].refs, r);
    store(&board[i].job, (Job *)0);
    DIAG_END(timing, 0);
}

typedef struct ParJob {
    Job job;
    ParFn *fn;
    void *arg;
    usize count, grain;
    _Alignas(CACHE_LINE) usize next;
    _Alignas(CACHE_LINE) u32 stop;
} ParJob;
_Static_assert(__builtin_offsetof(ParJob, stop) - __builtin_offsetof(ParJob, next)
               >= CACHE_LINE, "independent claims and stop");

static bool par_help(Job *j, Ctx *c, usize max) {
    ParJob *p = (ParJob *)j;
    bool did = false;
    while (max--) {
        if (load_relaxed(&p->next) >= p->count) break;
        usize b = fetch_add(&p->next, p->grain);
        if (b >= p->count) { DIAG_COUNT(DC_CLAIM_MISS, c, 0); break; }
        usize e = b + min_size(p->grain, p->count - b);
        DIAG_COUNT(DC_PAR_CLAIM, c, e - b);
        DIAG_BEGIN(timing, DS_PAR_BODY, c->worker, e - b, DIAG_CALLBACK(p->fn));
        bool ok = p->fn(p->arg, b, e, c);
        DIAG_END(timing, ok);
        if (!ok) {
            store(&p->stop, 1);
            store(&p->next, p->count);
        }
        did = true;
    }
    return did;
}

static bool par_serial(Ctx *c, usize count, usize grain, ParFn *fn, void *arg) {
    for (usize b = 0; b < count;) {
        usize e = b + min_size(grain, count - b);
        DIAG_BEGIN(timing, DS_PAR_BODY, c->worker, e - b, DIAG_CALLBACK(fn));
        bool ok = fn(arg, b, e, c);
        DIAG_END(timing, ok);
        if (!ok) return false;
        b = e;
    }
    return true;
}

bool par_for(Ctx *c, usize count, usize grain, ParFn *fn, void *arg) {
    if (!fn || c->worker >= WORKERS_MAX) die("par_for: invalid callback or context");
    DIAG_BEGIN(timing, DS_PAR_FOR, c->worker, count, grain);
    if (!count) { DIAG_END(timing, true); return true; }
    u32 w = executor_width();
    if (!grain) grain = max_size(count / (8 * w), 1);
    if (count <= grain || w == 1) {
        bool ok = par_serial(c, count, grain, fn, arg);
        DIAG_END(timing, ok);
        return ok;
    }
    usize extra;
    if (__builtin_mul_overflow(grain, (usize)w, &extra) || count > USIZE_MAX - extra)
        die("par_for: count + width * grain overflows");
    executor_start();
    if (executor_width() == 1) {
        bool ok = par_serial(c, count, grain, fn, arg);
        DIAG_END(timing, ok);
        return ok;
    }
    ParJob p = {.job = {par_help}, .fn = fn, .arg = arg, .count = count, .grain = grain};
    int slot = board_publish(&p.job, c);
    if (slot < 0) {
        bool ok = par_serial(c, count, grain, fn, arg);
        DIAG_END(timing, ok);
        return ok;
    }
    board_wake(count / grain + (count % grain != 0) - 1, c);
    par_help(&p.job, c, USIZE_MAX);
    board_retire(slot, c);
    DIAG_END(timing, !p.stop);
    return !p.stop;
}

typedef struct StreamSlot {
    _Alignas(CACHE_LINE) Item item;
    Arena *arena;
    u32 done;
    i32 status;
} StreamSlot;
typedef struct StreamJob {
    Job job;
    Stream *st;
    StreamSlot *ring;
    u32 window;
    _Alignas(CACHE_LINE) usize claim;
    _Alignas(CACHE_LINE) usize filled;
    _Alignas(CACHE_LINE) u32 signal;
} StreamJob;
_Static_assert(__builtin_offsetof(StreamJob, filled) - __builtin_offsetof(StreamJob, claim)
               >= CACHE_LINE, "independent stream claims");
_Static_assert(__builtin_offsetof(StreamJob, signal) - __builtin_offsetof(StreamJob, filled)
               >= CACHE_LINE, "independent stream publication");

static __attribute__((noinline)) i32 stream_run_map(Stream *st, StreamSlot *sl, Ctx *c) {
    Recover r;
    volatile ScratchMarks scratch = scratch_marks(c);
    i32 status;
    sl->arena->recover = &r;
    if (recover_save(&r) == 0) status = st->map(st->map_arg, &sl->item, sl->arena, c);
    else status = STREAM_NO_MEMORY;
    scratch_restore(c, scratch);
    sl->arena->recover = 0;
    if (status > 0) die("stream map returned a positive status");
    return status;
}

static bool stream_help(Job *j, Ctx *c, usize max) {
    StreamJob *s = (StreamJob *)j;
    bool did = false;
    while (max) {
        usize k = load(&s->claim);
        if (k >= load(&s->filled)) break;
        if (!cas(&s->claim, &k, k + 1)) {
            DIAG_COUNT(DC_STREAM_CAS_MISS, c, 0);
            continue;
        }
        StreamSlot *sl = &s->ring[k % s->window];
        DIAG_BEGIN(timing, DS_MAP, c->worker, 1, DIAG_CALLBACK(s->st->map));
        sl->status = stream_run_map(s->st, sl, c);
        DIAG_END(timing, sl->status);
        step(c);
        store_release(&sl->done, 1);
        u32 previous = fetch_add(&s->signal, 2);
        step(c);
        if (previous & 1) {
            u32 expected = previous + 2;
            if (cas(&s->signal, &expected, expected & ~1u)) wake_one(&s->signal);
        }
        did = true;
        max--;
    }
    return did;
}

static void stream_cleanup(Stream *st, StreamSlot *sl) {
    if (st->cleanup) st->cleanup(st->cleanup_arg, &sl->item);
    arena_reset(sl->arena);
}

i32 par_stream(Ctx *c, Stream *st) {
    if (!st->source || !st->map || !st->sink)
        die("par_stream: missing callback");
    DIAG_BEGIN(timing, DS_STREAM, c->worker, 1, st->window);
    executor_start();
    u32 w = st->window ? st->window : 4 * executor_width();
    if (w > 1024) w = 1024;
    Scratch temp = scratch_begin(c, 0);
    StreamSlot *ring = arena_alloc_array_zero(temp.arena, w, sizeof *ring, _Alignof(StreamSlot));
    u32 made = 0;
    for (; made < w; made++) {
        ring[made].arena = arena_create(st->item_reserve, st->item_limit);
        if (!ring[made].arena) break;
    }
    if (!made) die("stream item reservation failed (check RLIMIT_AS)");
    if (made < w) warn("stream window reduced after item reservation failure");
    w = made;
    StreamJob s = {.job = {stream_help}, .st = st, .ring = ring, .window = w};
    int slot = w > 1 && executor_width() > 1 ? board_publish(&s.job, c) : -1;
    i32 result = 0, src = 1;
    usize head = 0, filled = 0;
    for (;;) {
        u32 sig = load(&s.signal);
        bool progress = false;
        while (head < filled && load_acquire(&ring[head % w].done)) {
            StreamSlot *sl = &ring[head % w];
            if (!result) {
                if (sl->status < 0) result = sl->status;
                else {
                    DIAG_BEGIN(sink_timing, DS_SINK, c->worker, 1, DIAG_CALLBACK(st->sink));
                    result = st->sink(st->sink_arg, &sl->item);
                    DIAG_END(sink_timing, result);
                    if (result > 1) die("stream sink returned an invalid status");
                }
            }
            stream_cleanup(st, sl);
            head++;
            progress = true;
        }
        usize batch_begin = filled;
        while (src == 1 && !result && filled - head < w) {
            if (filled == USIZE_MAX) die("stream item counter exhausted");
            StreamSlot *sl = &ring[filled % w];
            sl->done = 0;
            sl->item = (Item){0};
            DIAG_BEGIN(source_timing, DS_SOURCE, c->worker, 1, DIAG_CALLBACK(st->source));
            src = st->source(st->source_arg, &sl->item, sl->arena);
            DIAG_END(source_timing, src);
            if (src > 1) die("stream source returned an invalid status");
            if (src != 1) { stream_cleanup(st, sl); break; }
            filled++;
            progress = true;
        }
        if (filled != batch_begin) {
            store(&s.filled, filled);
            if (slot >= 0) {
                fetch_add(&epoch, 1);
                step(c);
                usize queued = filled - load(&s.claim);
                usize helpers = executor_width() - 1;
                usize awake = helpers - min_size(load(&sleepers), helpers);
                if (queued > awake + 1) board_wake(queued - awake - 1, c);
            }
        }
        if ((src != 1 || result) && head == filled) break;
        if (progress) continue;
        if (stream_help(&s.job, c, 1)) continue;
        step(c);
        if (cas(&s.signal, &sig, sig | 1u)) {
            step(c);
            wait32(&s.signal, sig | 1u);
        }
    }
    if (slot >= 0) board_retire(slot, c);
    for (u32 i = 0; i < w; i++) arena_destroy(ring[i].arena);
    scratch_end(temp);
    DIAG_END(timing, result ? result : (src < 0 ? src : 0));
    return result ? result : (src < 0 ? src : 0);
}
