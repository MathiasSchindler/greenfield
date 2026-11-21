#include "threading.h"

typedef struct SquareJob {
    const u64 *input;
    u64 *output;
} SquareJob;

static bool square_range(void *arg, usize begin, usize end, Ctx *c) {
    (void)c;
    const SquareJob *job = arg;
    for (usize i = begin; i < end; i++)
        job->output[i] = job->input[i] * job->input[i];
    return true;
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)argv;
    if (argc != 1) die("usage: tutorial_parallel");
    Arena *data = arena_create(2 * MiB, MiB);
    if (!data) die("tutorial parallel: reservation failed");
    usize count = 10000;
    u64 *input = new_array(data, u64, count);
    u64 *output = new_array(data, u64, count);
    for (usize i = 0; i < count; i++) input[i] = i + 1;
    SquareJob job = {.input = input, .output = output};
    if (!par_for(c, count, 256, square_range, &job))
        die("tutorial parallel: square job failed");
    u64 sum = 0;
    for (usize i = 0; i < count; i++) sum += output[i];
    if (sum != 333383335000ull) die("tutorial parallel: incorrect sum");
    Out out = {0};
    out_text(&out, "parallel: sum = ");
    out_u64(&out, sum);
    out_char(&out, '\n');
    out_flush(&out, 1);
    arena_destroy(data);
    return 0;
}
