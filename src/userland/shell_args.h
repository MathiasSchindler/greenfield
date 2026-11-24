#ifndef GREENFIELD_SHELL_ARGS_H
#define GREENFIELD_SHELL_ARGS_H

#include "kernel_boot.h"

static inline void skip_space(const char *line, usize len, usize *at) {
    while (*at < len && line[*at] == ' ') (*at)++;
}

static inline bool shell_word(const char *line, usize len, usize *at, char word[BOOT_WORD]) {
    usize n = 0;
    char quote = 0;
    while (*at < len) {
        char ch = line[*at];
        if (!quote && (ch == ' ' || ch == '>' || ch == '&')) break;
        (*at)++;
        if (ch == quote) quote = 0;
        else if (!quote && (ch == '\'' || ch == '"')) quote = ch;
        else {
            if (n == BOOT_WORD - 1) return false;
            word[n++] = ch;
        }
    }
    word[n] = 0;
    return !quote;
}

static inline bool shell_parse(const char *line, usize len, BootArgs *args, bool *background) {
    usize at = 0;
    args->count = 0;
    args->output[0] = 0;
    args->append = false;
    *background = false;
    skip_space(line, len, &at);
    while (at < len && line[at] != '>' && line[at] != '&') {
        if (args->count == BOOT_ARG_MAX || !shell_word(line, len, &at, args->word[args->count]))
            return false;
        args->count++;
        skip_space(line, len, &at);
    }
    if (args->count && !args->word[0][0]) return false;
    if (at < len && line[at] == '>') {
        at++;
        if (at < len && line[at] == '>') { args->append = true; at++; }
        skip_space(line, len, &at);
        if (!args->count || !shell_word(line, len, &at, args->output) || !args->output[0]) return false;
        skip_space(line, len, &at);
    }
    if (at < len && line[at] == '&') {
        if (!args->count || args->output[0]) return false;
        *background = true;
        at++;
        skip_space(line, len, &at);
    }
    return at == len;
}

#endif
