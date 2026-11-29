#include "../commands.h"
#include "../shell_args.h"
#include "../../projects/kernel/boot_image.h"

#define PROMPT "greenfield> "
static const struct { const char *name, *usage; } commands[] = {
    {"help", "help [COMMAND] (list commands or show usage)"}, {"exit", "exit (leave the shell)"},
    {"jobs", "jobs (list background jobs)"}, {"wait", "wait [JOB_ID] (wait for a background job)"},
    {"history", "history (show recent commands; Ctrl+R searches)"}, {"clear", "clear (clear the screen)"},
    {"dmesg", "dmesg (read recent kernel messages)"}, {"uptime", "uptime (time since kernel entry)"},
    {"time", "time COMMAND [ARG ...] (measure a foreground program)\nExample: time cpuburn 250"},
#define PROGRAM(name, kind, flags, usage) \
    {(flags) & (IMAGE_INITIAL | IMAGE_INIT_CHILD | IMAGE_QUERY_WORKER) ? 0 : #name, usage},
#include "../../projects/kernel/programs.inc"
#undef PROGRAM
};

enum { LINE_MAX = BOOT_WORD - 1, HISTORY_MAX = 32 };
enum { KEY_IGNORE = 256, KEY_UP, KEY_DOWN, KEY_RIGHT, KEY_LEFT, KEY_HOME, KEY_END, KEY_DELETE };

typedef struct Line {
    char text[LINE_MAX];
    usize len;
} Line;

typedef struct History {
    Line entries[HISTORY_MAX];
    usize first, count;
} History;

typedef struct Editor {
    Line line, draft;
    usize cursor, recall;
} Editor;

static void write_bytes(const void *p, usize len) {
    if (boot_call(BOOT_WRITE, (usize)p, len) != (i64)len) boot_exit(1);
}

static void write_repeat(char byte, usize count) {
    char bytes[LINE_MAX];
    for (usize i = 0; i < count; i++) bytes[i] = byte;
    if (count) write_bytes(bytes, count);
}

static void move_cursor(Editor *edit, usize to) {
    if (to < edit->cursor) write_repeat('\b', edit->cursor - to);
    else if (to > edit->cursor) write_bytes(edit->line.text + edit->cursor, to - edit->cursor);
    edit->cursor = to;
}

static void replace(Editor *edit, usize start, usize remove, const char *text, usize len) {
    Line *line = &edit->line;
    usize old_len = line->len, tail = old_len - start - remove;
    char *at = line->text + start;
    move_cursor(edit, start);
    if (len > remove) {
        for (usize i = tail; i; i--) at[len + i - 1] = at[remove + i - 1];
    } else if (len < remove) {
        for (usize i = 0; i < tail; i++) at[len + i] = at[remove + i];
    }
    for (usize i = 0; i < len; i++) at[i] = text[i];
    line->len = start + len + tail;
    if (len + tail) write_bytes(at, len + tail);
    usize erased = old_len > line->len ? old_len - line->len : 0;
    write_repeat(' ', erased);
    write_repeat('\b', tail + erased);
    edit->cursor = start + len;
}

static const Line *history_at(const History *history, usize index) {
    return &history->entries[(history->first + index) % HISTORY_MAX];
}

static void copy_line(Line *to, const Line *from) {
    to->len = from->len;
    for (usize i = 0; i < from->len; i++) to->text[i] = from->text[i];
}

static void remember(History *history, const Line *line) {
    usize first = 0;
    skip_space(line->text, line->len, &first);
    if (first == line->len) return;
    if (history->count) {
        const Line *last = history_at(history, history->count - 1);
        if (last->len == line->len) {
            usize i = 0;
            while (i < line->len && last->text[i] == line->text[i]) i++;
            if (i == line->len) return;
        }
    }
    copy_line(&history->entries[(history->first + history->count) % HISTORY_MAX], line);
    if (history->count == HISTORY_MAX) history->first = (history->first + 1) % HISTORY_MAX;
    else history->count++;
}

static void recall(Editor *edit, const History *history, bool older) {
    if (older) {
        if (!edit->recall) return;
        if (edit->recall == history->count) copy_line(&edit->draft, &edit->line);
        edit->recall--;
    } else {
        if (edit->recall == history->count) return;
        edit->recall++;
    }
    const Line *line = edit->recall == history->count ? &edit->draft : history_at(history, edit->recall);
    replace(edit, 0, edit->line.len, line->text, line->len);
}

static int read_key(void) {
    int byte = command_read();
    if (byte != 27) return byte;
    byte = command_read();
    if (byte != '[' && byte != 'O') return byte;
    bool csi = byte == '[';
    int parameter = -1;
    while ((byte = command_read()) >= ' ' && byte < '@') {
        if (parameter == -1 && csi && byte >= '0' && byte <= '9') parameter = byte;
        else parameter = -2;
    }
    if (byte < ' ') return byte;
    if (parameter == -1) {
        switch (byte) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        }
    } else if (byte == '~') {
        if (parameter == '1' || parameter == '7') return KEY_HOME;
        if (parameter == '4' || parameter == '8') return KEY_END;
        if (parameter == '3') return KEY_DELETE;
    }
    return KEY_IGNORE;
}

static bool word_char(char byte) {
    return byte != ' ' && byte != '>' && byte != '&' && byte != '\'' && byte != '"';
}

static bool prefix_matches(const char *name, const char *prefix, usize len) {
    for (usize i = 0; i < len; i++)
        if (!name[i] || name[i] != prefix[i]) return false;
    return true;
}

static bool word_is(const char *name, const char *word, usize len) {
    return prefix_matches(name, word, len) && !name[len];
}

static const Line *find_history(const History *history, const Line *query, usize *before) {
    for (usize i = *before; i;) {
        const Line *line = history_at(history, --i);
        for (usize at = 0; at + query->len <= line->len; at++) {
            usize n = 0;
            while (n < query->len && line->text[at + n] == query->text[n]) n++;
            if (n == query->len) { *before = i; return line; }
        }
    }
    return 0;
}

static void redraw(const Editor *edit) {
    BOOT_PRINT(PROMPT);
    if (edit->line.len) write_bytes(edit->line.text, edit->line.len);
    write_repeat('\b', edit->line.len - edit->cursor);
}

static bool reverse_search(Editor *edit, const History *history) {
    Line query = {.len = 0};
    usize before = history->count, previous = 0;
    const Line *match = find_history(history, &query, &before);
    BOOT_PRINT("\n");
    for (;;) {
        BOOT_PRINT("\rreverse search: ");
        usize query_visible = min_size(query.len, LINE_MAX / 2);
        if (query_visible) write_bytes(query.text + query.len - query_visible, query_visible);
        BOOT_PRINT(" | ");
        usize match_visible = match ? min_size(match->len, LINE_MAX - 4 - query_visible)
                                    : sizeof("no match") - 1;
        if (match && match_visible) write_bytes(match->text, match_visible);
        else BOOT_PRINT("no match");
        usize width = query_visible + match_visible;
        if (width < previous) write_repeat(' ', previous - width);
        previous = width;
        int key = read_key();
        if (key == 3 || key == 7 || key == '\n' || key == KEY_RIGHT) {
            if (match && (key == '\n' || key == KEY_RIGHT)) {
                copy_line(&edit->line, match);
                edit->cursor = edit->line.len;
                edit->recall = history->count;
            }
            BOOT_PRINT("\n");
            redraw(edit);
            if (match && key == '\n') { BOOT_PRINT("\n"); return true; }
            return false;
        }
        if (key == 18) {
            const Line *older = find_history(history, &query, &before);
            if (older) match = older;
            continue;
        }
        if (key == '\b' || key == 127) {
            if (query.len) query.len--;
        } else if (key >= ' ' && key <= '~' && query.len < LINE_MAX)
            query.text[query.len++] = (char)key;
        else continue;
        before = history->count;
        match = find_history(history, &query, &before);
    }
}

static void complete(Editor *edit) {
    const char *line = edit->line.text;
    usize end = edit->cursor, at = 0;
    if (end < edit->line.len && word_char(line[end])) return;
    skip_space(line, end, &at);
    usize start = at;
    while (at < end && word_char(line[at])) at++;
    bool files = at != end;
    if (files) {
        if (at == start) return;
        bool file_command = word_is("cat", line + start, at - start) ||
                            word_is("touch", line + start, at - start) ||
                            word_is("rm", line + start, at - start) ||
                            word_is("cp", line + start, at - start) ||
                            word_is("edit", line + start, at - start);
        bool redirect = false, quoted_word = false;
        char quote = 0;
        for (; at < end; at++) {
            char byte = line[at];
            if (quote) {
                if (byte == quote) quote = 0;
            } else if (byte == '\'' || byte == '"') {
                quote = byte;
                quoted_word = true;
            } else if (byte == ' ') {
                if (redirect && at > start) return;
                start = at + 1;
                quoted_word = false;
            } else if (byte == '>' && !redirect) {
                redirect = true;
                if (at + 1 < end && line[at + 1] == '>') at++;
                start = at + 1;
                quoted_word = false;
            } else if (!word_char(byte)) return;
        }
        if (quoted_word || (!file_command && !redirect)) return;
    }

    char names[BOOT_FILE_SLOTS][BOOT_WORD];
    const char *matches[sizeof commands / sizeof *commands + BOOT_FILE_SLOTS];
    usize count = 0, common = 0, prefix = end - start;
    usize candidates = files ? BOOT_FILE_SLOTS : sizeof commands / sizeof *commands;
    for (usize i = 0; i < candidates; i++) {
        const char *name;
        if (files) {
            i64 size = boot_call(BOOT_FILE_LIST, (usize)names[i], i);
            if (size < 0) {
                BOOT_WARN("\ncannot list files for completion\n");
                redraw(edit);
                return;
            }
            if (!size) continue;
            name = names[i];
        } else name = commands[i].name;
        if (!name || !prefix_matches(name, line + start, prefix)) continue;
        if (!count) {
            while (name[common]) common++;
        } else {
            usize next = prefix;
            while (next < common && matches[0][next] == name[next]) next++;
            common = next;
        }
        matches[count++] = name;
    }
    if (!count) return;
    usize extra = common - prefix;
    if (extra > LINE_MAX - edit->line.len) return;
    if (count == 1 || extra) {
        char suffix[LINE_MAX];
        for (usize i = 0; i < extra; i++) suffix[i] = matches[0][prefix + i];
        if (count == 1 && end == edit->line.len && extra < LINE_MAX - edit->line.len)
            suffix[extra++] = ' ';
        if (extra) replace(edit, end, 0, suffix, extra);
        return;
    }
    BOOT_PRINT("\n");
    for (usize i = 0; i < count; i++) {
        usize len = 0;
        while (matches[i][len]) len++;
        if (i) BOOT_PRINT("  ");
        write_bytes(matches[i], len);
    }
    BOOT_PRINT("\n");
    redraw(edit);
}

static bool read_line(Editor *edit, const History *history) {
    bool overflow = false;
    for (;;) {
        int key = read_key();
        if (key == '\n' || key == 3) {
            if (key == 3) BOOT_PRINT("^C");
            BOOT_PRINT("\n");
            if (key == 3) return false;
            if (overflow) BOOT_WARN("command too long\n");
            return !overflow;
        }
        if (key == 4 && !edit->line.len) { BOOT_PRINT("\n"); boot_exit(0); }
        if (overflow) continue;
        usize cursor = edit->cursor;
        switch (key) {
        case KEY_UP: recall(edit, history, true); break;
        case KEY_DOWN: recall(edit, history, false); break;
        case KEY_LEFT: if (cursor) move_cursor(edit, cursor - 1); break;
        case KEY_RIGHT: if (cursor < edit->line.len) move_cursor(edit, cursor + 1); break;
        case KEY_HOME: case 1: move_cursor(edit, 0); break;
        case KEY_END: case 5: move_cursor(edit, edit->line.len); break;
        case '\b': case 127: if (cursor) replace(edit, cursor - 1, 1, 0, 0); break;
        case KEY_DELETE: case 4: if (cursor < edit->line.len) replace(edit, cursor, 1, 0, 0); break;
        case 11: replace(edit, cursor, edit->line.len - cursor, 0, 0); break;
        case 21: replace(edit, 0, cursor, 0, 0); break;
        case 18: if (reverse_search(edit, history)) return true; break;
        case '\t': complete(edit); break;
        default:
            if (key >= ' ' && key <= '~') {
                if (edit->line.len == LINE_MAX) overflow = true;
                else {
                    char byte = (char)key;
                    replace(edit, cursor, 0, &byte, 1);
                }
            }
            break;
        }
    }
}

static void show_help(const char *name) {
    if (name) {
        for (usize i = 0; i < sizeof commands / sizeof *commands; i++) {
            if (!commands[i].name || !command_is(name, commands[i].name)) continue;
            command_write(commands[i].usage, command_length(commands[i].usage));
            COMMAND_TEXT("\n");
            return;
        }
        BOOT_WARN("help: unknown command\n");
        return;
    }
    BOOT_PRINT("commands: help, ls, echo, cat, touch, rm, cp, edit, probe, shutdown, reboot, exit\n");
    BOOT_PRINT("hardware: lspci, rtl8168, lsusb, meminfo, cpuinfo, dmesg, uptime\n");
    BOOT_PRINT("network: netinfo, dhcp, dig, ping, traceroute, netcat\n");
#ifdef GREENFIELD_GND
    BOOT_PRINT("scheduler: ps, top, cpuburn [ms] &, gnd PORT &, jobs, wait [JOB_ID], time COMMAND\n");
#else
    BOOT_PRINT("scheduler: ps, top, cpuburn [ms] &, docs &, jobs, wait [JOB_ID], time COMMAND\n");
#endif
    BOOT_PRINT("editing: clear the screen with clear; Tab completes; Up/Down recall; Ctrl+R searches\n");
}

static void show_log(void) {
    BootLog line;
    for (usize i = 0;; i++) {
        i64 status = boot_call(BOOT_LOG_READ, (usize)&line, i);
        if (!status) return;
        if (status < 0) { BOOT_WARN("dmesg: cannot read kernel log\n"); return; }
        if (line.micros == (u64)-1) COMMAND_TEXT("[clock unavailable] ");
        else {
            u64 fraction = line.micros % 1000;
            const char digits[] = {'.', (char)('0' + fraction / 100),
                (char)('0' + fraction / 10 % 10), (char)('0' + fraction % 10)};
            COMMAND_TEXT("[");
            command_decimal(line.micros / 1000);
            command_write(digits, sizeof digits);
            COMMAND_TEXT(" ms] ");
        }
        command_write(line.text, command_length(line.text));
        COMMAND_TEXT("\n");
    }
}

static void show_ms(const char *label, i64 millis) {
    if (millis < 0) { BOOT_WARN("cannot read monotonic clock\n"); return; }
    command_write(label, command_length(label));
    command_decimal((u64)millis);
    COMMAND_TEXT(" ms\n");
}

static void write_u32(u32 number) {
    char digits[10];
    usize at = sizeof digits;
    do {
        digits[--at] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    write_bytes(digits + at, sizeof digits - at);
}

static void show_status(u32 status) {
    BOOT_PRINT("exit status ");
    write_u32(status);
    BOOT_PRINT("\n");
}

static bool job_id(const char *text, u32 *id) {
    u32 value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9') return false;
        u32 digit = (u32)(*text - '0');
        if (value > ((u32)-1 - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *id = value;
    return value != 0;
}

static void list_jobs(void) {
    u32 id = 0;
    for (;;) {
        i64 next = boot_call(BOOT_JOB, BOOT_JOB_NEXT, id);
        if (next == BOOT_NOT_FOUND) {
            if (!id) BOOT_PRINT("no background job\n");
            return;
        }
        if (next < 0) { BOOT_WARN("cannot query background job\n"); return; }
        id = (u32)next;
        i64 status = boot_call(BOOT_JOB, BOOT_JOB_STATUS, id);
        if (status < 0) { BOOT_WARN("cannot query background job\n"); return; }
        BOOT_PRINT("job ");
        write_u32(id);
        BOOT_PRINT(": ");
        if (status == BOOT_JOB_RUNNING) BOOT_PRINT("running\n");
        else {
            show_status((u32)status);
            if (boot_call(BOOT_JOB, BOOT_JOB_PREEMPTIONS, id) > 0)
                BOOT_PRINT("background job was time-sliced\n");
        }
    }
}

#ifdef GREENFIELD_DOCS_BENCH_PROFILE
static void boot_docs_benchmark(void) {
    static const BootArgs net = {.count = 6, .word = {
        "dhcp", "static", "10.203.17.2", "255.255.255.252", "0.0.0.0", "0.0.0.0",
    }};
    static const BootArgs docs = {.count = 2, .word = {"docs", "18445"}};
    BOOT_PRINT("docs benchmark: configuring direct Ethernet\n");
    for (u32 attempt = 0; attempt < 10; attempt++) {
        if (!boot_call(BOOT_RUN, (usize)&net, sizeof net)) {
            if (boot_call(BOOT_START, (usize)&docs, sizeof docs) < 0) {
                BOOT_WARN("docs benchmark: unable to start Docs\n");
                return;
            }
            BOOT_PRINT("docs benchmark (" GREENFIELD_DOCS_BENCH_PROFILE "): wait for the peer to finish.\n");
#ifdef GREENFIELD_DOCS_BENCH_TRACE
            BOOT_PRINT("Allow at least 75 seconds for two 30-second phases.\n");
            BOOT_PRINT("After the peer finishes, type reboot and select the next\n");
            BOOT_PRINT("MSI trace entry in GRUB, or Linux after the last run.\n");
#else
            BOOT_PRINT("Allow about 45 seconds for the standard 0/100 Mb/s run.\n");
            BOOT_PRINT("Then type reboot and select the next queued image in GRUB,\n");
            BOOT_PRINT("following polling -> MSI -> polling -> MSI for the comparison,\n");
            BOOT_PRINT("or select Linux after the last run.\n");
#endif
            return;
        }
        if (attempt == 9 || boot_call(BOOT_SLEEP, 1000, 0)) break;
    }
    BOOT_WARN("docs benchmark: static IPv4 failed; Docs was not started\n");
}
#endif

BOOT_MAIN void _start(void) {
#ifdef GREENFIELD_DOCS_BENCH_PROFILE
    boot_docs_benchmark();
#elif defined(BOOT_AUTO_DHCP)
    static const BootArgs dhcp = {.count = 1, .word = {"dhcp"}};
    BOOT_PRINT("network: attempting DHCP\n");
    if (boot_call(BOOT_RUN, (usize)&dhcp, sizeof dhcp))
        BOOT_WARN("network: boot DHCP failed; run netinfo or retry dhcp\n");
    else BOOT_PRINT("network: boot DHCP configured IPv4\n");
#endif
#ifdef GREENFIELD_MINECRAFT
    static const BootArgs minecraft = {.count = 2, .word = {"minecraft", "--offline-world"}};
    if (boot_call(BOOT_START, (usize)&minecraft, sizeof minecraft) < 0)
        BOOT_WARN("minecraft: could not start the boot job; try minecraft --offline-world &\n");
#endif
    static History history;
    BootArgs args;
    for (;;) {
        Editor edit;
        edit.line.len = edit.cursor = 0;
        edit.recall = history.count;
        BOOT_PRINT(PROMPT);
        if (!read_line(&edit, &history)) continue;
        remember(&history, &edit.line);
        bool background;
        if (!shell_parse(edit.line.text, edit.line.len, &args, &background)) { BOOT_WARN("invalid command syntax\n"); continue; }
        if (!args.count) continue;
        const char *name = args.word[0];
        bool leave = command_is(name, "exit");
        bool wait = command_is(name, "wait"), jobs = command_is(name, "jobs");
        bool show_history = command_is(name, "history");
        bool help = command_is(name, "help"), clear = command_is(name, "clear");
        bool dmesg = command_is(name, "dmesg"), uptime = command_is(name, "uptime");
        if (leave || wait || jobs || show_history || help || clear || dmesg || uptime) {
            if (args.count > (wait || help ? 2u : 1u) || args.output[0] || background) {
                BOOT_WARN("invalid builtin arguments or operators; see help\n");
                continue;
            }
            if (leave) boot_exit(0);
            if (help) { show_help(args.count == 2 ? args.word[1] : 0); continue; }
            if (clear) {
                if (boot_call(BOOT_CONSOLE_CLEAR, 0, 0)) BOOT_WARN("clear: cannot clear console\n");
                continue;
            }
            if (dmesg) { show_log(); continue; }
            if (uptime) { show_ms("uptime: ", boot_call(BOOT_UPTIME, 0, 0)); continue; }
            if (jobs) { list_jobs(); continue; }
            if (show_history) {
                for (usize i = 0; i < history.count; i++) {
                    const Line *entry = history_at(&history, i);
                    write_bytes(entry->text, entry->len);
                    BOOT_PRINT("\n");
                }
                continue;
            }
            if (wait) {
                u32 id = 0;
                if (args.count == 2 && !job_id(args.word[1], &id)) {
                    BOOT_WARN("usage: wait [JOB_ID]\n");
                    continue;
                }
                i64 status = boot_call(BOOT_JOB, BOOT_JOB_WAIT, id);
                if (status == BOOT_NOT_FOUND) BOOT_PRINT("no background job\n");
                else if (status < 0) BOOT_WARN("cannot query background job\n");
                else show_status((u32)status);
                continue;
            }
        }
        bool timing = command_is(name, "time");
        i64 start = 0;
        if (timing) {
            if (args.count < 2 || background) { BOOT_WARN("usage: time COMMAND [ARG ...]\n"); continue; }
            args.count--;
            for (u32 i = 0; i < args.count; i++)
                for (usize j = 0; j < BOOT_WORD; j++)
                    if (!(args.word[i][j] = args.word[i + 1][j])) break;
            start = boot_call(BOOT_UPTIME, 0, 0);
            if (start < 0) { BOOT_WARN("time: cannot read monotonic clock\n"); continue; }
        }
        i64 status = boot_call(background ? BOOT_START : BOOT_RUN, (usize)&args, sizeof args);
        if (status == BOOT_NO_MEMORY) BOOT_WARN("cannot run command: out of physical memory\n");
        else if (background && status == BOOT_NO_SPACE) BOOT_WARN("background job table full; run wait\n");
        else if (background && status < 0) BOOT_WARN("command cannot run in background\n");
        else if (background) {
            BOOT_PRINT("background job ");
            write_u32((u32)status);
            BOOT_PRINT(" started\n");
        }
        else if (status == BOOT_NO_SPACE) BOOT_WARN("cannot redirect: RAM filesystem full\n");
        else if (status < 0) BOOT_WARN("cannot run command\n");
        else if (status) show_status((u32)status);
        if (timing && status >= 0) {
            i64 end = boot_call(BOOT_UPTIME, 0, 0);
            show_ms("elapsed: ", end < start ? -1 : end - start);
        }
    }
}
