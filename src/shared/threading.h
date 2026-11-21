#ifndef GREENFIELD_THREADING_H
#define GREENFIELD_THREADING_H
#include "memory.h"

u32 executor_requested_width(void);
u32 executor_width(void);
void executor_start(void);

typedef bool ParFn(void *arg, usize begin, usize end, Ctx *c);
bool par_for(Ctx *c, usize count, usize grain, ParFn *fn, void *arg);

typedef struct Item { void *data; usize len; u64 tag; } Item;
typedef struct Stream {
    i32 (*source)(void *arg, Item *out, Arena *a);
    i32 (*map)(void *arg, Item *io, Arena *a, Ctx *c);
    i32 (*sink)(void *arg, Item *in);
    void *source_arg, *map_arg, *sink_arg;
    u32 window;
    usize item_reserve, item_limit;
    void (*cleanup)(void *arg, Item *item);
    void *cleanup_arg;
} Stream;
#define STREAM_NO_MEMORY (-2147483647 - 1)
i32 par_stream(Ctx *c, Stream *st);

#endif
