#include "../process_commands.h"

BOOT_MAIN void _start(const BootArgs *args) {
    u64 pid = 0;
    if (args->count != 1 && (args->count != 2 || !proc_number(args->word[1], &pid) || !pid)) {
        BOOT_WARN("usage: ps [PID]\n");
        boot_exit(2);
    }
    BootProcessList list;
    proc_snapshot(&list);
    COMMAND_TEXT(PROC_COLUMNS "\n");
    bool found = !pid;
    for (u32 i = 0; i < list.count; i++) {
        if (pid && pid != list.rows[i].pid) continue;
        proc_row(&list.rows[i]);
        COMMAND_TEXT("\n");
        found = true;
    }
    if (!pid) proc_jobs(&list);
    if (!found) BOOT_WARN("ps: process not found\n");
    boot_exit(found ? 0 : 1);
}
