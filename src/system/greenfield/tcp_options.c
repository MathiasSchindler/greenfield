#include "tcp_options.h"

static u32 get32(const u8 *p) {
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

bool tcp_options_parse(const u8 *p, usize len, TcpOptions *o) {
    *o = (TcpOptions){.mss = 536, .scale = TCP_NO_SCALE};
    if (len > 40) return false;
    bool has_mss = false;
    while (len) {
        u8 kind = *p++;
        len--;
        if (!kind) return true;
        if (kind == 1) continue;
        if (!len || p[0] < 2 || (usize)(p[0] - 1) > len) return false;
        u8 size = p[0];
        switch (kind) {
        case 2:
            if (size != 4 || has_mss) return false;
            has_mss = true;
            o->mss = (u16)((u16)p[1] << 8 | p[2]);
            if (!o->mss) return false;
            break;
        case 3:
            if (size != 3 || o->scale != TCP_NO_SCALE) return false;
            o->scale = (u8)min_size(p[1], 14);
            break;
        case 4:
            if (size != 2 || o->sack) return false;
            o->sack = true;
            break;
        case 5:
            if (size < 10 || (size - 2) % 8 || o->count) return false;
            o->count = (u8)((size - 2) / 8);
            for (u8 i = 0; i < o->count; i++) {
                u32 left = get32(p + 1 + 8 * i), right = get32(p + 5 + 8 * i);
                if (right == left || right - left >= 0x80000000u) return false;
                o->blocks[i] = (TcpRange){left, right};
            }
            break;
        case 8:
            if (size != 10 || o->timestamps) return false;
            o->timestamps = true;
            o->timestamp = get32(p + 1);
            o->echo = get32(p + 5);
            break;
        }
        p += size - 1;
        len -= size - 1;
    }
    return true;
}
