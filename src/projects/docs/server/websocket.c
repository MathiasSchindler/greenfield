#include "websocket.h"
#include "doc.h"

static u32 rotate(u32 n, u32 bits) { return n << bits | n >> (32 - bits); }

static void sha1_block(u32 h[5], const u8 *block) {
    u32 w[80];
    for (u32 i = 0; i < 16; i++) w[i] = doc_u32(block + i * 4);
    for (u32 i = 16; i < 80; i++)
        w[i] = rotate(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (u32 i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else { f = b ^ c ^ d; k = 0xca62c1d6; }
        u32 sum = rotate(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rotate(b, 30); b = a; a = sum;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

bool ws_accept(const u8 *key, u32 len, char out[29]) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (len != 24 || key[22] != '=' || key[23] != '=') return false;
    for (u32 i = 0; i < 22; i++) {
        u32 k = 0;
        while (k < 64 && (u8)alphabet[k] != key[i]) k++;
        if (k == 64 || (i == 21 && (k & 15))) return false;
    }
    u8 blocks[128] = {0};
    memcpy(blocks, key, 24);
    memcpy(blocks + 24, guid, 36);
    blocks[60] = 0x80;
    doc_put32(blocks + 124, 60 * 8);
    u32 h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    sha1_block(h, blocks);
    sha1_block(h, blocks + 64);
    u8 digest[20];
    for (u32 i = 0; i < 5; i++) doc_put32(digest + i * 4, h[i]);
    for (u32 i = 0, j = 0; i < 20; i += 3, j += 4) {
        u32 b = (u32)digest[i] << 16 | (u32)digest[i+1] << 8;
        if (i + 2 < 20) b |= digest[i+2];
        out[j] = alphabet[b >> 18];
        out[j+1] = alphabet[b >> 12 & 63];
        out[j+2] = alphabet[b >> 6 & 63];
        out[j+3] = i + 2 < 20 ? alphabet[b & 63] : '=';
    }
    out[28] = 0;
    return true;
}

u32 ws_header(u8 *out, u32 kind, u32 len) {
    out[0] = (u8)(0x80 | kind);
    if (len < 126) { out[1] = (u8)len; return 2; }
    if (len <= 65535) {
        out[1] = 126;
        doc_put16(out + 2, len);
        return 4;
    }
    out[1] = 127;
    doc_put32(out + 2, 0);
    doc_put32(out + 6, len);
    return 10;
}
