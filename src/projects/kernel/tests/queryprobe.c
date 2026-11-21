#include "kernel_boot.h"

enum { SIZE = 4 * VM_GRANULE };

static i64 submit(u64 offset, u64 length, u32 operation) {
    BootQuery query = {.offset = offset, .length = length, .argument = 0xa5, .operation = operation,
                       .input = {0x12, 0x34, 0x56}};
    return boot_call(BOOT_QUERY_SUBMIT, (usize)&query, sizeof query);
}

static BootQueryResult collect(i64 ticket) {
    BootQueryResult result;
    if (ticket <= 0 ||
        boot_call(BOOT_QUERY_WAIT, (usize)ticket, 0) ||
        boot_call(BOOT_QUERY_COLLECT, (usize)&result, (usize)ticket)) boot_exit(3);
    return result;
}

BOOT_MAIN void _start(const BootArgs *args) {
    bool large = args->count == 2 && args->word[1][0] == 'l';
    usize size = large ? 320u * 1024 * 1024 : SIZE;
    usize offset = size - SIZE;
    i64 base = boot_call(BOOT_VM_RESERVE, 0, size);
    if (base < 0 || boot_call(BOOT_VM_COMMIT, (usize)base, size)) boot_exit(1);
    volatile u8 *data = (volatile u8 *)((usize)base + offset);
    for (usize i = 0; i < SIZE; i += 2) data[i] = 0xa5;
    i64 workers = boot_call(BOOT_QUERY_OPEN, (usize)base, size);
    if (workers < 1 || workers > 3 || boot_call(BOOT_VM_RELEASE, (usize)base, size) != BOOT_NO_SPACE)
        boot_exit(2);
    if (args->count == 2 && !large) {
        if (submit(0, 1, 2) <= 0) boot_exit(3);
        *data = 0xff;
        boot_exit(11);
    }

    i64 tickets[3];
    for (i64 i = 0; i < workers; i++) tickets[i] = submit(offset, SIZE, 0);
    if (submit(offset, SIZE, 0) != BOOT_NO_SPACE || submit(size, 1, 0) != BOOT_INVALID) boot_exit(4);
    u32 seen = 0;
    for (i64 i = 0; i < workers; i++) {
        BootQueryResult r = collect(tickets[i]);
        if (r.status || r.size || r.value != SIZE / 2 || !r.cpu || r.cpu > 3 || seen & (1u << r.cpu))
            boot_exit(5);
        seen |= 1u << r.cpu;
    }
    if (workers > 1) BOOT_PRINT("queryprobe: search ran on distinct secondary CPUs\n");
    BootQueryResult fault = collect(submit(offset, 1, 1));
    if (fault.status != BOOT_FAULT_BASE + 14 || fault.size || *data != 0xa5) boot_exit(6);
    BootQueryResult timeout = collect(submit(0, 1, 2));
    if (timeout.status != BOOT_QUERY_TIMEOUT || timeout.size) boot_exit(7);
    u32 recovered = 0;
    for (i64 i = 0; i < workers; i++) {
        BootQueryResult r = collect(submit(offset, 1, 3));
        if (r.status || r.size != 3 || r.output[0] != 0x56 || r.output[1] != 0x34 ||
            r.output[2] != 0x12 || r.output[3] || !r.cpu || r.cpu > 3) boot_exit(8);
        recovered |= 1u << r.cpu;
    }
    if (recovered != seen) boot_exit(8);
    if (boot_call(BOOT_QUERY_CLOSE, 0, 0)) boot_exit(9);
    *data = 0x5a;
    if (boot_call(BOOT_VM_RELEASE, (usize)base, size)) boot_exit(10);
    BOOT_PRINT("queryprobe: immutable snapshot, isolated page fault, timeout, and worker replacement verified\n");
    boot_exit(0);
}
