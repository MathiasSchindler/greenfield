# 5. Ordered streams

[Previous](04-parallel-loops.md) | [Tutorial home](README.md) |
[Next: Build and tools](06-build-and-tools.md)

Use `par_stream` when input is produced incrementally, maps can run in
parallel, and output must be consumed in input order. The
[complete stream example](examples/stream.c) borrows integers, squares them
in item-owned memory and accumulates their values in an ordered sink.

```sh
WORKERS=4 build/macos/aarch64/release/tutorial_stream
WORKERS=4 build/macos/aarch64/release/tutorial_stream --stop
```

These print:

```text
stream: delivered 100 items, sum = 338350
stream: stopped after 5 items, sum = 55
```

## Three stages, three ownership rules

| Callback | Execution | Return values |
| --- | --- | --- |
| `source(arg, out, arena)` | Caller only | 1 item, 0 EOF, negative error |
| `map(arg, item, arena, ctx)` | Any executor thread | 0 success, negative error |
| `sink(arg, item)` | Caller, in input order | 0 continue, 1 stop, negative error |
| `cleanup(arg, item)` | Caller, before item reset | No result; release errors must be handled explicitly |

`source`, `sink` and `cleanup` never run concurrently with each other, but can
overlap maps of other items. Their mutable state is therefore not safe for a
mapper to access unsynchronized.

`map_arg` is shared among concurrent maps. The example points it at a mode
value that remains unchanged until the stream returns. The source cursor and
sink sum are separate caller-only objects.

The example configures:

```c
Stream stream = {
    .source = source, .map = map, .sink = sink,
    .source_arg = &src, .map_arg = &mode, .sink_arg = &dst,
    .window = 4, .item_reserve = MiB, .item_limit = VM_GRANULE,
    .cleanup = cleanup, .cleanup_arg = &src
};
i32 result = par_stream(c, &stream);
```

The callback definitions and state types are in the runnable source.
`Item.data`, `len` and `tag` are application-defined. Here `data` points at
a `Payload`, `len` is its descriptor size, and `tag` is a zero-based sequence.

## One arena per in-flight slot

`source` allocates a small descriptor from its supplied arena; `map` allocates
the square there. Maps never share an allocator for concurrent mutation.
After delivery or discard, cleanup runs and the runtime resets the arena
for reuse. Item-owned pointers must not escape that lifetime.

The sink reads the result and adds its value, rather than retaining a pointer
that will soon be invalid. Copy a result into a longer-lived destination if
you need it later. Taking ownership of an external resource does not make
an item-arena pointer persistent.

The window bounds outstanding items and applies backpressure to the source.
Zero chooses a runtime default; one maps inline. The requested window can be
reduced if reservations fail. Item limits include arena headers/padding and
do not bound scratch, source input, retained commit rounding or all executor
metadata. Do not interpret `window * item_limit` as total resident memory.

## Zero-copy input is a lifetime agreement

The source stores `&input[index]`, not a copy of the input payload.
The original array is on `tool_main`'s stack and stays alive and unchanged
until `par_stream` returns, including its drain after a stop/error.
This is safe borrowing across the call.

It would not be safe to return a pointer to the source callback's own local
buffer or repeatedly overwrite one source buffer while maps still read it.
Borrowing retains the original owner; it does not eliminate descriptor
allocations, output writes or input reads.

For larger inputs, batch records into each item. Cheap per-record maps can
otherwise be dominated by coordination. Slow source or sink work remains a
serial bottleneck. Measure rather than assuming a wider window always helps.

## Cleanup is not the sink's destructor

The runtime can map items that never reach the sink. Stopping at item 4
does not undo maps already started for later items. Cleanup must cover
delivered, failed and discarded items.

Every source invocation has one matching cleanup, including an EOF/error
attempt with a zeroed or partially built `Item`. In this memory-only example,
cleanup checks for `item->data`, counts each produced descriptor once and
clears the pointer. The program checks `cleaned == produced` after the drain.
The original borrowed input is not freed.

If a map/source opens an external resource, instead:

1. Allocate and initialize a resource record reachable from the `Item`.
2. Acquire the resource and record ownership before the next operation that
   can recover. Use an explicit owned flag or a genuinely invalid sentinel.
3. Release anything still owned in cleanup, even when no sink ran.
4. If the sink transfers external ownership, remove it from that record.

Cleanup cannot allocate, start parallel work or recover-jump. It may overlap
other maps and must not mutate their items. Do not hide a release failure
behind an earlier stream error.

## Ordered errors and bounded allocation failure

Try the intentional failures; each emits a diagnostic and exits with status 1:

```sh
WORKERS=4 build/macos/aarch64/release/tutorial_stream --fail
WORKERS=4 build/macos/aarch64/release/tutorial_stream --oom
```

Both fail at tag 4 and verify that the sink received exactly the first four
items, with sum 30. The former returns an application error; the latter
requests too much item memory and produces `STREAM_NO_MEMORY`.
Successful later maps are drained and cleaned, not delivered.

The runtime installs a recovery point on the executing mapper's thread for
the item arena and restores that thread's scratch. This does not recover
scratch exhaustion or arbitrary other allocators. Source allocation
exhaustion remains fatal: check oversized source input before allocating and
return an application error instead. Invalid callback statuses are errors,
not extra success values.

`par_stream` returns 0 for complete EOF delivery, 1 for sink stop, or the
first negative failure in input order. It is not a general rollback facility;
keep ordered external side effects in the sink where possible.

## Nested work inside a mapper

A mapper may call `par_for` using its supplied context, but helpers must not
allocate from or change the enclosing item arena or its recovery pointer.
Allocate disjoint result blocks before publishing nested work; helpers write
only those blocks and use their own contexts for scratch.
Alternatively use independent task-owned allocators with local recovery.
These rules apply even at width one. A recover jump must never bypass the
join of an active nested job.
