#include "kernel_boot.h"

BOOT_MAIN void _start(const BootQuery *query) {
    const volatile u8 *bytes = (const volatile u8 *)(usize)BOOT_QUERY_SNAPSHOT;
    if (query->operation == 1) {
        /* Verify that the worker cannot change the owner's snapshot. */
        *(volatile u8 *)(usize)(BOOT_QUERY_SNAPSHOT + query->offset) = 0xff;
        boot_exit(2);
    }
    if (query->operation == 2) for (;;) cpu_relax();
    if (query->operation == 3) {
        u8 reply[] = {query->input[2], query->input[1], query->input[0]};
        if (boot_call(BOOT_QUERY_DONE, 1, sizeof reply) != BOOT_INVALID ||
            boot_call(BOOT_QUERY_DONE, (usize)reply, BOOT_QUERY_OUTPUT_MAX + 1) != BOOT_INVALID)
            boot_exit(2);
        boot_call(BOOT_QUERY_DONE, (usize)reply, sizeof reply);
        boot_exit(1);
    }
    if (query->operation || query->length > 16 * 1024 * 1024 || query->argument > 255) boot_exit(2);
    u64 matches = 0;
    for (u64 i = 0; i < query->length; i++)
        matches += bytes[query->offset + i] == query->argument;
    boot_call(BOOT_QUERY_DONE, (usize)matches, 0);
    boot_exit(1);
}
