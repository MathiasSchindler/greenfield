#include "threading.h"

enum { MAP_REJECTED = -7, BAD_ITEM = -8 };
typedef enum MapMode { NORMAL, REJECT, EXHAUST } MapMode;

typedef struct Payload {
    const u64 *input;
    u64 *square;
} Payload;

typedef struct Source {
    const u64 *input;
    usize count, next, produced, cleaned;
} Source;

typedef struct Sink {
    usize seen, stop_after;
    u64 sum;
} Sink;

static i32 source(void *arg, Item *out, Arena *a) {
    Source *s = arg;
    if (s->next == s->count) return 0;
    Payload *payload = new(a, Payload);
    payload->input = &s->input[s->next];
    *out = (Item){.data = payload, .len = sizeof *payload, .tag = s->next};
    s->next++;
    s->produced++;
    return 1;
}

static i32 map(void *arg, Item *item, Arena *a, Ctx *c) {
    (void)c;
    const MapMode *mode = arg;
    if (item->tag == 4 && *mode == REJECT) return MAP_REJECTED;
    if (item->tag == 4 && *mode == EXHAUST)
        (void)arena_alloc(a, a->limit, 1);
    Payload *payload = item->data;
    payload->square = new(a, u64);
    u64 value = *payload->input;
    *payload->square = value * value;
    return 0;
}

static i32 sink(void *arg, Item *item) {
    Sink *s = arg;
    Payload *payload = item->data;
    if (item->tag != s->seen || item->len != sizeof *payload ||
        !payload || !payload->square) return BAD_ITEM;
    s->sum += *payload->square;
    s->seen++;
    return s->stop_after && s->seen == s->stop_after ? 1 : 0;
}

static void cleanup(void *arg, Item *item) {
    Source *s = arg;
    if (!item->data) return;
    s->cleaned++;
    item->data = 0;
}

int tool_main(Ctx *c, int argc, char **argv) {
    MapMode mode = NORMAL;
    bool stop = false;
    if (argc == 2 && text_equal(argv[1], "--stop")) stop = true;
    else if (argc == 2 && text_equal(argv[1], "--fail")) mode = REJECT;
    else if (argc == 2 && text_equal(argv[1], "--oom")) mode = EXHAUST;
    else if (argc != 1) die("usage: tutorial_stream [--stop|--fail|--oom]");

    u64 input[100];
    for (usize i = 0; i < 100; i++) input[i] = i + 1;
    Source src = {.input = input, .count = 100};
    Sink dst = {.stop_after = stop ? 5u : 0u};
    Stream stream = {
        .source = source, .map = map, .sink = sink,
        .source_arg = &src, .map_arg = &mode, .sink_arg = &dst,
        .window = 4, .item_reserve = MiB, .item_limit = VM_GRANULE,
        .cleanup = cleanup, .cleanup_arg = &src
    };
    i32 result = par_stream(c, &stream);
    if (src.cleaned != src.produced) die("tutorial stream: cleanup mismatch");
    if (result < 0) {
        if (dst.seen != 4 || dst.sum != 30)
            die("tutorial stream: incorrect error prefix");
        if (result == MAP_REJECTED && mode == REJECT)
            warn("stream: mapper rejected item 4");
        else if (result == STREAM_NO_MEMORY && mode == EXHAUST)
            warn("stream: item arena exhausted");
        else die("tutorial stream: unexpected stream error");
        return 1;
    }
    if (result != (stop ? 1 : 0) || dst.seen != (stop ? 5u : 100u) ||
        dst.sum != (stop ? 55u : 338350u))
        die("tutorial stream: incorrect result");
    Out out = {0};
    out_text(&out, stop ? "stream: stopped after " : "stream: delivered ");
    out_u64(&out, dst.seen);
    out_text(&out, " items, sum = ");
    out_u64(&out, dst.sum);
    out_char(&out, '\n');
    out_flush(&out, 1);
    return 0;
}
