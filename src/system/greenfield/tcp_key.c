#include "tcp_key.h"

static u64 rotate(u64 v, u32 n) { return v << n | v >> (64 - n); }

static u64 get_le64(const u8 *p) {
    u64 v = 0;
    for (u32 i = 0; i < 8; i++) v |= (u64)p[i] << (8 * i);
    return v;
}

#define ROUND() do {                                                        \
    v0 += v1; v1 = rotate(v1, 13) ^ v0; v0 = rotate(v0, 32);                 \
    v2 += v3; v3 = rotate(v3, 16) ^ v2;                                     \
    v0 += v3; v3 = rotate(v3, 21) ^ v0;                                     \
    v2 += v1; v1 = rotate(v1, 17) ^ v2; v2 = rotate(v2, 32);                 \
} while (0)

u64 tcp_siphash(const u8 key[16], const u8 *bytes, usize len) {
    u64 k0 = get_le64(key), k1 = get_le64(key + 8);
    u64 v0 = 0x736f6d6570736575ull ^ k0, v1 = 0x646f72616e646f6dull ^ k1;
    u64 v2 = 0x6c7967656e657261ull ^ k0, v3 = 0x7465646279746573ull ^ k1;
    u64 last = (u64)len << 56;
    for (; len >= 8; len -= 8, bytes += 8) {
        u64 word = get_le64(bytes);
        v3 ^= word; ROUND(); ROUND(); v0 ^= word;
    }
    for (u32 i = 0; i < len; i++) last |= (u64)bytes[i] << (8 * i);
    v3 ^= last; ROUND(); ROUND(); v0 ^= last;
    v2 ^= 0xff; ROUND(); ROUND(); ROUND(); ROUND();
    return v0 ^ v1 ^ v2 ^ v3;
}
