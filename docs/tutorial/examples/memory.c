#include "memory.h"

typedef struct Record { u64 value; } Record;
typedef struct Node { u64 value; } Node;

static Record *make_records(Ctx *c, Arena *dest, const u64 *input, usize count) {
    Scratch temp = scratch_begin(c, dest);
    u64 *staging = new_array(temp.arena, u64, count);
    for (usize i = 0; i < count; i++) staging[i] = input[i] * 2;
    Record *records = new_array(dest, Record, count);
    for (usize i = 0; i < count; i++) records[i].value = staging[i];
    scratch_end(temp);
    return records;
}

int tool_main(Ctx *c, int argc, char **argv) {
    (void)argv;
    if (argc != 1) die("usage: tutorial_memory");
    Arena *dest = arena_create(2 * MiB, MiB);
    if (!dest) die("tutorial memory: destination reservation failed");
    const u64 input[] = {5, 10, 15};
    Record *records = make_records(c, dest, input, 3);
    u64 sum = 0;
    for (usize i = 0; i < 3; i++) sum += records[i].value;
    if (sum != 60) die("tutorial memory: bad records");

    Pool nodes = {0};
    if (!pool_create(&nodes, sizeof(Node), _Alignof(Node), 4))
        die("tutorial memory: pool reservation failed");
    Handle old = pool_alloc(&nodes);
    Node *node = pool_get(&nodes, old);
    if (!node) die("tutorial memory: missing live node");
    node->value = sum;
    pool_free(&nodes, old);
    Handle current = pool_alloc(&nodes);
    if (pool_get(&nodes, old) || !pool_get(&nodes, current))
        die("tutorial memory: handle validation failed");
    pool_free(&nodes, current);
    pool_destroy(&nodes);

    Heap *heap = heap_create(32, MiB);
    if (!heap) die("tutorial memory: heap reservation failed");
    u8 *bytes = heap_alloc(heap, 24);
    bytes[0] = 42;
    bytes = heap_resize(heap, bytes, 24, 80);
    if (bytes[0] != 42) die("tutorial memory: resize lost data");
    heap_free(heap, bytes, 80);
    heap_destroy(heap);

    Out out = {0};
    out_text(&out, "memory: 3 records, sum = ");
    out_u64(&out, sum);
    out_char(&out, '\n');
    out_flush(&out, 1);
    arena_destroy(dest);
    return 0;
}
