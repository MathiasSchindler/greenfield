#include "../commands.h"

static bool number(const char *s, u32 *out) {
    if (!*s) return false;
    u64 n = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        n = n * 10 + (u32)(*s - '0');
        if (n > (u32)-1) return false;
    }
    *out = (u32)n;
    return true;
}

static void row(const char *label, const u64 *fields, usize n) {
    command_write(label, command_length(label));
    for (usize i = 0; i < n; i++) {
        COMMAND_TEXT(" ");
        command_decimal(fields[i]);
    }
    COMMAND_TEXT("\n");
}

BOOT_MAIN void _start(const BootArgs *args) {
    u32 iterations, seed;
    if (args->count == 3 && command_is(args->word[1], "result") &&
        number(args->word[2], &seed) && seed) {
        BootSchedResult result = {.id = seed};
        if (boot_call(BOOT_SCHED_SAMPLE, (usize)&result, sizeof result)) {
            BOOT_WARN("schedbench: no completed sample for job\n");
            boot_exit(1);
        }
        const u64 fields[] = {result.id, result.cpu, result.promoted, result.queued, result.assigned,
                              result.sample.start, result.sample.end, result.sample.checksum};
        row("schedbench: result", fields, sizeof fields / sizeof fields[0]);
        boot_exit(0);
    }
    bool part = command_is(args->word[1], "part"), foreground = command_is(args->word[1], "fg");
    if (args->count != 4 || !(part || foreground) || !number(args->word[2], &iterations) ||
        !iterations || iterations > 100000000 || !number(args->word[3], &seed)) {
        BOOT_WARN("usage: schedbench part ITER SEED & | schedbench fg ITER SEED | schedbench result JOB\n");
        boot_exit(2);
    }
    BootSchedSample sample = {.start = boot_tsc()};
    for (u32 i = 0; i < iterations; i++) {
        seed = seed * 1664525u + 1013904223u;
        // Keep the compiler from composing several steps into one affine transform.
        __asm__ volatile("" : "+r"(seed));
    }
    sample.end = boot_tsc();
    sample.checksum = seed;
    if (part) {
        boot_call(BOOT_SCHED_SAMPLE, (usize)&sample, sizeof sample);
        BOOT_WARN("schedbench: part must run as a background job\n");
        boot_exit(1);
    }
    const u64 fields[] = {sample.start, sample.end, sample.checksum};
    row("schedbench: fg", fields, sizeof fields / sizeof fields[0]);
    boot_exit(0);
}
