#include "service.h"
#include "gnd_unicode.h"

bool gnd_utf8(Str text, usize *pos, u32 *point) {
    if (*pos >= text.n) return false;
    u32 lead = (u8)text.p[(*pos)++];
    if (lead < 128) { *point = lead; return true; }
    if (lead < 0xc2 || lead > 0xf4) return false;
    u32 len = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    u32 c = lead & ((1u << (7 - len)) - 1);
    for (u32 i = 1; i < len; i++) {
        if (*pos == text.n) return false;
        u8 next = (u8)text.p[(*pos)++];
        if ((next & 0xc0) != 0x80) return false;
        c = (c << 6) | (next & 63u);
    }
    if (c < (len == 2 ? 0x80u : len == 3 ? 0x800u : 0x10000u) ||
        c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return false;
    *point = c;
    return true;
}

usize gnd_encode(u32 c, char out[4]) {
    if (c < 128) { out[0] = (char)c; return 1; }
    usize n = c < 0x800 ? 2u : c < 0x10000 ? 3u : 4u;
    for (usize i = n - 1; i; i--) {
        out[i] = (char)(0x80 | (c & 63));
        c >>= 6;
    }
    out[0] = (char)(c | (n == 2 ? 0xc0u : n == 3 ? 0xe0u : 0xf0u));
    return n;
}

static u32 char_kind(u32 point) {
    usize lo = 0, hi = sizeof unicode_ranges / sizeof unicode_ranges[0];
    while (lo < hi) {
        usize mid = lo + (hi - lo) / 2;
        if (unicode_ranges[mid].last < point) lo = mid + 1;
        else hi = mid;
    }
    return lo < sizeof unicode_ranges / sizeof unicode_ranges[0] &&
        unicode_ranges[lo].first <= point ? unicode_ranges[lo].kind : 0;
}

bool gnd_words(Str text, WordFn *word, void *ctx) {
    char out[MAX_TERM_BYTES];
    u32 len = 0, chars = 0;
    usize pos = 0;
    while (pos < text.n) {
        usize start = pos;
        u32 point;
        if (!gnd_utf8(text, &pos, &point)) return false;
        if (point < 128) {
            if (point >= 'A' && point <= 'Z') point += 'a' - 'A';
            if ((point >= 'a' && point <= 'z') || (point >= '0' && point <= '9')) {
                if (len < MAX_TERM_BYTES) out[len] = (char)point;
                if (len <= MAX_TERM_BYTES) len++;
                chars++;
                continue;
            }
        } else {
            u32 kind = char_kind(point);
            if (kind == 2) continue;
            if (kind) {
                if (len > MAX_TERM_BYTES) continue;
                if (point >= 0xac00 && point <= 0xd7a3) {
                    u32 syllable = point - 0xac00, tail = syllable % 28;
                    u32 n = tail ? 9 : 6;
                    if (n > MAX_TERM_BYTES - len) len = MAX_TERM_BYTES + 1;
                    else {
                        len += (u32)gnd_encode(0x1100 + syllable / (21 * 28), out + len);
                        len += (u32)gnd_encode(0x1161 + syllable / 28 % 21, out + len);
                        if (tail) len += (u32)gnd_encode(0x11a7 + tail, out + len);
                        chars += tail ? 3 : 2;
                    }
                    continue;
                }
                Str v = {text.p + start, pos - start};
                usize lo = 0, hi = sizeof unicode_map / sizeof unicode_map[0];
                while (lo < hi) {
                    usize mid = lo + (hi - lo) / 2;
                    if (unicode_map[mid].point < point) lo = mid + 1;
                    else hi = mid;
                }
                if (lo < sizeof unicode_map / sizeof unicode_map[0] && unicode_map[lo].point == point)
                    v = (Str){(const char *)unicode_map[lo].bytes, unicode_map[lo].size};
                if (v.n > MAX_TERM_BYTES - len) len = MAX_TERM_BYTES + 1;
                else {
                    memcpy(out + len, v.p, v.n);
                    len += (u32)v.n;
                    for (usize i = 0; i < v.n; i++) if (((u8)v.p[i] & 0xc0) != 0x80) chars++;
                }
                continue;
            }
        }
        if (len && !word(ctx, (Str){out, len}, chars)) return false;
        len = chars = 0;
    }
    return !len || word(ctx, (Str){out, len}, chars);
}

static u32 composition(u32 a, u32 b) {
    if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176)
        return 0xac00 + ((a - 0x1100) * 21 + b - 0x1161) * 28;
    if (a >= 0xac00 && a <= 0xd7a3 && (a - 0xac00) % 28 == 0 && b > 0x11a7 && b < 0x11c3)
        return a + b - 0x11a7;
    usize lo = 0, hi = sizeof unicode_pairs / sizeof unicode_pairs[0];
    while (lo < hi) {
        usize mid = lo + (hi - lo) / 2;
        if (unicode_pairs[mid].first < a ||
            (unicode_pairs[mid].first == a && unicode_pairs[mid].second < b)) lo = mid + 1;
        else hi = mid;
    }
    if (lo < sizeof unicode_pairs / sizeof unicode_pairs[0] &&
        unicode_pairs[lo].first == a && unicode_pairs[lo].second == b) return unicode_pairs[lo].result;
    return 0;
}

u32 gnd_compose(Str text, usize *pos) {
    usize start = *pos;
    u32 a;
    if (!gnd_utf8(text, pos, &a)) { *pos = start + 1; return 0xfffd; }
    while (*pos < text.n && (u8)text.p[*pos] >= 128) {
        usize next = *pos;
        u32 b;
        if (!gnd_utf8(text, &next, &b)) break;
        u32 combined = composition(a, b);
        if (!combined) break;
        a = combined;
        *pos = next;
    }
    return a;
}
