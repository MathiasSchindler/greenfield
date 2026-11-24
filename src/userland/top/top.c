#include "../process_commands.h"

static bool utilization(const BootProcessList *old, const BootProcessList *newest, const BootProcess *row, u64 *value) {
    if (row->cpu != 0 || !old->count || newest->now_ns <= old->now_ns) return false;
    for (u32 i = 0; i < old->count; i++) {
        const BootProcess *before = &old->rows[i];
        if (before->pid != row->pid) continue;
        if (row->run_ns < before->run_ns) return false;
        u64 span = newest->now_ns - old->now_ns, delta = min_size(row->run_ns - before->run_ns, span);
        if (span > ~(u64)0 / 1000) { span /= 1000; delta /= 1000; }
        *value = delta * 1000 / span;
        return true;
    }
    return false;
}

BOOT_MAIN void _start(const BootArgs *args) {
    u64 samples = 3, interval = 250;
    if (args->count > 3 || (args->count >= 2 && !proc_number(args->word[1], &samples)) ||
        (args->count == 3 && !proc_number(args->word[2], &interval)) ||
        !samples || samples > 20 || interval < 50 || interval > 5000) {
        BOOT_WARN("usage: top [SAMPLES (1..20) [INTERVAL_MS (50..5000)]]\n");
        boot_exit(2);
    }
    static BootProcessList lists[2];
    lists[1].count = 0;
    for (u32 i = 0; i < samples; i++) {
        BootProcessList *list = &lists[i % 2], *old = &lists[(i + 1) % 2];
        proc_snapshot(list);
        COMMAND_TEXT("top sample ");
        command_decimal(i + 1);
        COMMAND_TEXT("\n" PROC_COLUMNS " BSP%\n");
        u64 rates[BOOT_PROC_MAX];
        u32 order[BOOT_PROC_MAX];
        for (u32 j = 0; j < list->count; j++) {
            u64 percent;
            rates[j] = utilization(old, list, &list->rows[j], &percent) ? percent + 1 : 0;
            u32 at = j;
            while (at && rates[order[at - 1]] < rates[j]) {
                order[at] = order[at - 1];
                at--;
            }
            order[at] = j;
        }
        for (u32 j = 0; j < list->count; j++) {
            u32 index = order[j];
            proc_row(&list->rows[index]);
            if (rates[index]) {
                u64 percent = rates[index] - 1;
                COMMAND_TEXT(" ");
                command_decimal(percent / 10);
                COMMAND_TEXT(".");
                command_decimal(percent % 10);
                COMMAND_TEXT("\n");
            } else COMMAND_TEXT(" -\n");
        }
        proc_jobs(list);
        if (i + 1 < samples && boot_call(BOOT_SLEEP, interval, 0)) {
            BOOT_WARN("top: cannot wait for next sample\n");
            boot_exit(1);
        }
    }
    boot_exit(0);
}
