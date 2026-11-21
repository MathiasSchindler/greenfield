# 4. Parallel loops

[Previous](03-recovery.md) | [Tutorial home](README.md) |
[Next: Ordered streams](05-ordered-streams.md)

Include [threading.h](../../src/shared/threading.h). You do not create pthreads
or install thread-local variables. The executor supplies a `Ctx` to every
callback and retains its workers for the process lifetime.

The complete [parallel example](examples/parallel.c) squares 10000 integers,
then reduces the result after the parallel call.

```sh
WORKERS=1 build/macos/aarch64/release/tutorial_parallel
WORKERS=4 build/macos/aarch64/release/tutorial_parallel
```

Both print `parallel: sum = 333383335000`.
This deliberately simple workload teaches ownership, not a claim that four
workers are faster for 10000 multiplications.

## Make the job describe data, not a thread

The callback is:

```c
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
```

The caller allocates both arrays and initializes the input before publishing:

```c
SquareJob job = {.input = input, .output = output};
if (!par_for(c, count, 256, square_range, &job))
    die("tutorial parallel: square job failed");
```

The job descriptor is safe on the caller's stack because `par_for` is
synchronous: it returns after callbacks have finished. The destination arena
must remain alive until then, including when a callback reports failure.

## Why this has no data race

Input is immutable while the job runs. The job descriptor is also read-only.
Each callback receives an exclusive half-open range `[begin, end)` and writes
only its corresponding output elements.

There is no shared `sum += value` in the callback. That would be a data race
without synchronization, even when it happens to produce the right result.
The example reduces after the join. For a larger reduction, use separately
owned chunk outputs and a later merge; consider false sharing as well as races.

`Ctx *c` is the context of the thread **executing that invocation**.
If a body needs scratch, call `scratch_begin(c, destination)` using that
context, and pair it on every normal/error return. Do not capture the main
thread's `Ctx` in the job. General `par_for` callbacks do not automatically
restore scratch or install allocation recovery.

## Grain controls claim overhead

`grain` is the maximum items per range, not a number of threads:

- `count == 0` succeeds without calling the body.
- `grain == 0` selects the runtime's default heuristic.
- `count <= grain` or an effective width of one runs inline.
- Otherwise workers and the caller claim ranges from a shared counter.
  A full board or failed helper startup can also fall back to serial work.

A body may be called many times; there is no one-call-per-worker promise,
fixed ordering or fixed CPU placement. `c->worker` is an executor identity,
not a hardware core number.

Grain 1 can spend more time on contended claims than useful computation.
Batch cheap items, test several widths/grains and compare with a good serial
loop. The [design guidance](../workzone/design-notes.md) is a starting point,
not a universal threshold for every machine or workload.

## Failure and nesting

Return `false` to stop further claiming. Other ranges may already be running;
their writes and external side effects are not rolled back. Consume a result
only according to your application's success/partial-result contract.

Nested `par_for` is supported: pass the invoking body's own `Ctx`.
Avoid allocation through a shared outer arena. Preallocate disjoint outputs,
or give each task exclusive storage and a local recovery boundary.
Return errors through the callback result; never take a recover jump over
an active nested job.
