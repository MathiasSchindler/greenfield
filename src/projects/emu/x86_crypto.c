#include "x86_crypto.h"
#include "x86.h"

static u8 gf_mul(u8 a, u8 b) {
    u8 result = 0;
    for (u32 i = 0; i < 8; i++) {
        if (b & 1) result ^= a;
        a = (u8)((u32)a << 1 ^ (a & 0x80 ? 0x1bu : 0));
        b >>= 1;
    }
    return result;
}

static u8 rot8(u8 b, u32 n) { return (u8)(((u32)b << n) | ((u32)b >> (8 - n))); }

static u8 sbox(u8 x, bool inverse) {
    if (inverse) x = (u8)(rot8(x, 1) ^ rot8(x, 3) ^ rot8(x, 6) ^ 5);
    u8 p = x, y = 1;
    for (u32 i = 0; i < 8; i++) {
        if (i) y = gf_mul(y, p);
        p = gf_mul(p, p);
    }
    return inverse ? y : (u8)(y ^ rot8(y, 1) ^ rot8(y, 2) ^ rot8(y, 3) ^ rot8(y, 4) ^ 0x63);
}

static void mix(u8 out[16], const u8 in[16], bool inverse) {
    static const u8 forward[] = {2, 3, 1, 1}, reverse[] = {14, 11, 13, 9};
    const u8 *f = inverse ? reverse : forward;
    for (u32 col = 0; col < 16; col += 4)
        for (u32 i = 0; i < 4; i++) {
            u8 x = 0;
            for (u32 j = 0; j < 4; j++) x ^= gf_mul(in[col + j], f[(j + 4 - i) % 4]);
            out[col + i] = x;
        }
}

static void aes(u8 op, u8 imm, u8 dest[16], const u8 source[16]) {
    if (op == 0xdb) { mix(dest, source, true); return; }
    if (op == 0xe0) {
        for (u32 i = 0; i < 2; i++) {
            u8 *d = dest + 8 * i;
            for (u32 j = 0; j < 4; j++) d[j] = sbox(source[4 + 8 * i + j], false);
            for (u32 j = 0; j < 4; j++) d[4 + j] = d[(j + 1) % 4];
            d[4] ^= imm;
        }
        return;
    }
    bool inverse = op >= 0xde;
    u8 next[16], mixed[16];
    for (u32 col = 0; col < 4; col++)
        for (u32 row = 0; row < 4; row++) {
            u32 c = (col + (inverse ? 4 - row : row)) % 4;
            next[4 * col + row] = sbox(dest[4 * c + row], inverse);
        }
    const u8 *r = next;
    if (!(op & 1)) { mix(mixed, next, inverse); r = mixed; }
    for (u32 i = 0; i < 16; i++) dest[i] = r[i] ^ source[i];
}

static u32 rol(u32 x, u32 bits) { return (x << bits) | (x >> (32 - bits)); }
static u32 ror(u32 x, u32 bits) { return rol(x, 32 - bits); }
static u32 choose(u32 x, u32 y, u32 z) { return (x & y) ^ (~x & z); }
static u32 majority(u32 x, u32 y, u32 z) { return (x & y) ^ (x & z) ^ (y & z); }
static u32 small0(u32 x) { return ror(x, 7) ^ ror(x, 18) ^ (x >> 3); }
static u32 small1(u32 x) { return ror(x, 17) ^ ror(x, 19) ^ (x >> 10); }
static u32 big0(u32 x) { return ror(x, 2) ^ ror(x, 13) ^ ror(x, 22); }
static u32 big1(u32 x) { return ror(x, 6) ^ ror(x, 11) ^ ror(x, 25); }

static void sha(u8 map, u8 op, u8 imm, u8 dest[16], const u8 source[16], const u8 xmm0[16]) {
    u32 a[4], b[4], out[4];
    for (u32 i = 0; i < 4; i++) {
        a[i] = (u32)little_get(dest + 4 * i, 4);
        b[i] = (u32)little_get(source + 4 * i, 4);
    }
    if (map == 0x3a) {
        static const u32 constants[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
        u32 kind = imm & 3, e = 0;
        for (u32 i = 4; i--;) {
            u32 logic = kind == 0 ? choose(a[2], a[1], a[0]) :
                        kind == 2 ? majority(a[2], a[1], a[0]) : a[2] ^ a[1] ^ a[0];
            u32 next = rol(a[3], 5) + logic + e + b[i] + constants[kind];
            e = a[0]; a[0] = a[1]; a[1] = rol(a[2], 30); a[2] = a[3]; a[3] = next;
        }
        memcpy(out, a, sizeof out);
    } else if (op == 0xc8) {
        memcpy(out, b, sizeof out);
        out[3] += rol(a[3], 30);
    } else if (op == 0xc9) {
        for (u32 i = 0; i < 4; i++) out[i] = a[i] ^ (i < 2 ? b[i + 2] : a[i - 2]);
    } else if (op == 0xca) {
        for (u32 i = 3; i > 0; i--) out[i] = rol(a[i] ^ b[i - 1], 1);
        out[0] = rol(a[0] ^ out[3], 1);
    } else if (op == 0xcb) {
        u32 aa = b[3], bb = b[2], cc = a[3], dd = a[2];
        u32 ee = b[1], ff = b[0], gg = a[1], hh = a[0];
        for (u32 i = 0; i < 2; i++) {
            u32 t = hh + big1(ee) + choose(ee, ff, gg) + (u32)little_get(xmm0 + 4 * i, 4);
            u32 next = t + big0(aa) + majority(aa, bb, cc);
            hh = gg; gg = ff; ff = ee; ee = dd + t;
            dd = cc; cc = bb; bb = aa; aa = next;
        }
        out[0] = ff; out[1] = ee; out[2] = bb; out[3] = aa;
    } else if (op == 0xcc) {
        for (u32 i = 0; i < 4; i++) out[i] = a[i] + small0(i == 3 ? b[0] : a[i + 1]);
    } else {
        for (u32 i = 0; i < 4; i++) out[i] = a[i] + small1(i < 2 ? b[i + 2] : out[i - 2]);
    }
    for (u32 i = 0; i < 4; i++) little_put(dest + 4 * i, 4, out[i]);
}

bool x86_crypto_vector(u8 map, u8 op, u8 imm, bool prefix66,
                       u8 dest[16], const u8 source[16], const u8 xmm0[16]) {
    if (prefix66 && map == 0x3a && op == 0x44) {
        u64 a = little_get(dest + 8 * (imm & 1), 8), b = little_get(source + 8 * ((imm >> 4) & 1), 8);
        __uint128_t result = 0;
        for (u32 i = 0; i < 64; i++)
            if ((b >> i) & 1) result ^= (__uint128_t)a << i;
        little_put(dest, 8, (u64)result);
        little_put(dest + 8, 8, (u64)(result >> 64));
    } else if (prefix66 && map == 0x38 && op >= 0xdb && op <= 0xdf) aes(op, imm, dest, source);
    else if (prefix66 && map == 0x3a && op == 0xdf) aes(0xe0, imm, dest, source);
    else if (!prefix66 && ((map == 0x38 && op >= 0xc8 && op <= 0xcd) || (map == 0x3a && op == 0xcc)))
        sha(map, op, imm, dest, source, xmm0);
    else return false;
    return true;
}
