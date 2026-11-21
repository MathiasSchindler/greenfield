# 3. Recovering a failed request

[Previous](02-memory.md) | [Tutorial home](README.md) |
[Next: Parallel loops](04-parallel-loops.md)

An arena allocation can exceed its limit, overflow a calculation or fail to
commit pages. It calls `arena_fail`, not `return 0`. With no recovery boundary,
that is a fatal error.

A request boundary can turn this into an ordinary application result.
The complete [recovery example](examples/recovery.c) deliberately exceeds a
64-KiB arena limit, restores lazily created scratch, then successfully handles
a small request.

```sh
build/macos/aarch64/release/tutorial_recovery
```

Expected output: `recovery: limit caught; next request succeeded`.

## Put recovery in a small owning function

The helper in the example is:

```c
static __attribute__((noinline)) bool try_request(Ctx *c, usize count) {
    Recover recover;
    volatile ScratchMarks saved = scratch_marks(c);
    Arena *volatile req = arena_create(MiB, VM_GRANULE);
    volatile bool ok = false;
    if (!req) die("tutorial recovery: request reservation failed");
    req->recover = &recover;
    if (recover_save(&recover) == 0) {
        Scratch temp = scratch_begin(c, req);
        u64 *staging = new_array(temp.arena, u64, 16);
        staging[0] = count;
        u64 *values = new_array(req, u64, count);
        if (count) values[0] = staging[0];
        scratch_end(temp);
        ok = true;
    }
    scratch_restore(c, saved);
    req->recover = 0;
    arena_destroy(req);
    return ok;
}
```

`recover_save` initially returns zero. Failure of an allocation from `req`
resumes it with a nonzero result, bypassing ordinary C returns from the
interrupted code. The function then restores scratch, clears the recovery
pointer and destroys the whole request arena. No partial result escapes.

The constructor's resource failure is handled separately, before the boundary
is installed. The example chooses a fatal diagnostic for it; an application
could return a distinct busy/unavailable status instead.

## The rules are part of the mechanism

This is not a general exception system. Follow all
[recovery rules R1-R7](../memory.md#the-recover-point):

- The saving frame remains active and is on the **same thread**.
  Mark the small saving function `noinline`.
- Locals whose values are read on resumption are `volatile`; unmodified
  parameters are exempt. Notice the volatile pointer itself in
  `Arena *volatile req`, not a pointer to a volatile arena.
  Do not depend on values of ordinary locals changed after the save.
- Save scratch positions before the recover point and restore them on
  resumption. A jump can skip `scratch_end`, including when scratch was first
  created inside the interrupted call. The example restores on both paths.
- Track non-arena resources in boundary-owned state **before** an operation
  that can jump. Release them on every exit. Arena reset does not close
  files, release other allocators or undo external side effects.
- Hold no lock across an allocation that can jump.
- Never jump across a parallel call or back into another worker's frame.
  A callback needing recovery uses a local boundary on an exclusively owned
  allocator, cleans up, and returns failure normally.

Only the allocator carrying this recovery pointer is covered. Scratch and
other arenas/heaps retain their own failure policies. This does not catch
guard faults, invalid frees, arbitrary signals or a call to `die`.

## Ownership is simpler than rollback

This example owns a fresh arena and destroys it after either outcome.
If you retain an existing arena, you must also define which allocations and
mutations survive failure; saving a CPU recovery frame does not rewind memory.
Keep earlier results below a saved arena mark and explicitly roll back the
request-owned portion, without invalidating older live objects.

Do not install one boundary in `tool_main` and then hand its arena to workers.
It can seem to work at `WORKERS=1` and fail catastrophically in parallel.
The stream API later supplies a correctly thread-local boundary for each
mapper's item arena.
