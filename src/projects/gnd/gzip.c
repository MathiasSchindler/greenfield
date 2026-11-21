#include "convert.h"

typedef struct Huff {
    u16 entries[1u << 15];
    u32 width;
} Huff;
static Huff literals, distances, codes;
static u32 crc_table[256], crc, bits, available, remaining, distance;
static u64 output_size;
static u8 window[32768];
static u32 next_byte;
static bool header, last, stored, finished;

static u32 byte(void) {
    int data = compressed_byte();
    if (data < 0) conversion_error("truncated gzip input");
    return (u32)data;
}

static u32 mask(u32 n) { return (1u << n) - 1; }

static u32 peek(u32 n) {
    while (available < n) {
        bits |= byte() << available;
        available += 8;
    }
    return bits & mask(n);
}

static u32 take(u32 n) {
    u32 value = peek(n);
    available -= n;
    bits >>= n;
    return value;
}

static u32 crc_byte(u32 state, u32 value) { return crc_table[(state ^ value) & 255] ^ (state >> 8); }

static void huffman(Huff *tree, const u8 *length, u32 symbols) {
    u32 count[16] = {0}, start[16] = {0}, width = 0;
    for (u32 i = 0; i < symbols; i++) {
        u32 n = length[i];
        if (n) count[n]++;
        if (n > width) width = n;
    }
    tree->width = width;
    memset(tree->entries, 0, (1u << width) * sizeof(u16));
    for (u32 n = 1; n <= width; n++) {
        start[n] = (start[n - 1] + count[n - 1]) << 1;
        if (start[n] + count[n] > (1u << n)) conversion_error("oversubscribed DEFLATE tree");
    }
    for (u32 symbol = 0; symbol < symbols; symbol++) {
        u32 n = length[symbol];
        if (!n) continue;
        u32 code = start[n]++, reverse = 0;
        for (u32 i = 0; i < n; i++) { reverse = (reverse << 1) | (code & 1); code >>= 1; }
        for (u32 i = reverse; i < (1u << width); i += 1u << n)
            tree->entries[i] = (u16)((symbol << 4) | n);
    }
}

static u32 symbol(const Huff *tree) {
    u32 code = tree->entries[peek(tree->width)], n = code & 15;
    if (!n) conversion_error("invalid DEFLATE code");
    bits >>= n;
    available -= n;
    return code >> 4;
}

static void block(void) {
    last = take(1) != 0;
    u32 kind = take(2);
    stored = kind == 0;
    if (stored) {
        take(available & 7);
        remaining = take(16);
        if ((remaining ^ take(16)) != 65535) conversion_error("invalid stored DEFLATE length");
        return;
    }
    u8 lengths[320];
    if (kind == 1) {
        for (u32 i = 0; i < 288; i++)
            lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        memset(lengths + 288, 5, 32);
        huffman(&literals, lengths, 288);
        huffman(&distances, lengths + 288, 32);
    } else if (kind == 2) {
        static const u8 ordering[] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        u32 nlit = take(5) + 257, ndist = take(5) + 1, ncode = take(4) + 4;
        if (nlit > 286) conversion_error("invalid DEFLATE literal count");
        u8 code_lengths[19] = {0};
        for (u32 i = 0; i < ncode; i++) code_lengths[ordering[i]] = (u8)take(3);
        huffman(&codes, code_lengths, 19);
        for (u32 i = 0; i < nlit + ndist;) {
            u32 c = symbol(&codes);
            if (c <= 15) { lengths[i++] = (u8)c; continue; }
            if (c == 16 && !i) conversion_error("missing DEFLATE repeat predecessor");
            u32 repeats = c == 16 ? take(2) + 3 : c == 17 ? take(3) + 3 : take(7) + 11;
            if (repeats > nlit + ndist - i) conversion_error("invalid DEFLATE repeat count");
            u8 value = c == 16 ? lengths[i - 1] : 0;
            for (; repeats; repeats--) lengths[i++] = value;
        }
        if (!lengths[256]) conversion_error("missing DEFLATE end code");
        huffman(&literals, lengths, nlit);
        huffman(&distances, lengths + nlit, ndist);
    } else conversion_error("reserved DEFLATE block");
}

void gzip_begin(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 value = i;
        for (u32 j = 0; j < 8; j++) value = (value >> 1) ^ (value & 1 ? 0xedb88320u : 0);
        crc_table[i] = value;
    }
    if (byte() != 31 || byte() != 139 || byte() != 8) conversion_error("expected a gzip DEFLATE stream");
    u32 flags = byte();
    if (flags & 0xe0) conversion_error("invalid gzip flags");
    u32 check = ~0u;
    check = crc_byte(crc_byte(crc_byte(crc_byte(check, 31), 139), 8), flags);
    for (u32 i = 0; i < 6; i++) check = crc_byte(check, byte());
    if (flags & 4) {
        u32 lo = byte(), hi = byte(), len = lo | (hi << 8);
        check = crc_byte(crc_byte(check, lo), hi);
        for (u32 i = 0; i < len; i++) check = crc_byte(check, byte());
    }
    for (u32 flag = 8; flag <= 16; flag <<= 1) if (flags & flag) {
        u32 c;
        do { c = byte(); check = crc_byte(check, c); } while (c);
    }
    if (flags & 2) {
        u32 lo = byte(), hi = byte();
        if ((~check & 65535) != (lo | (hi << 8))) conversion_error("bad gzip header checksum");
    }
    crc = ~0u;
    header = true;
}

usize gzip_read(u8 *out, usize capacity) {
    static const u16 base[] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    usize n = 0;
    while (n < capacity && !finished) {
        if (header) {
            if (last) { finished = true; break; }
            block();
            header = stored && !remaining;
            if (header) continue;
        }
        if (remaining) {
            u8 c = stored ? (u8)take(8) : window[(next_byte - distance) & 32767];
            out[n++] = window[next_byte++ & 32767] = c;
            remaining--;
            if (stored && !remaining) header = true;
            continue;
        } else {
            u32 c = symbol(&literals);
            if (c < 256) { out[n++] = window[next_byte++ & 32767] = (u8)c; continue; }
            if (c > 256) {
                u32 len = c - 257;
                if (len >= sizeof base / sizeof base[0]) conversion_error("invalid DEFLATE match length");
                remaining = base[len] + take(len < 8 || len == 28 ? 0 : (len - 4) / 4);
                u32 dist = symbol(&distances);
                if (dist >= 30) conversion_error("invalid DEFLATE distance");
                if (dist < 4) distance = dist + 1;
                else {
                    u32 extra = dist / 2 - 1;
                    distance = (((2 + (dist & 1)) << extra) + 1) + take(extra);
                }
                if (distance > min_size(32768, (usize)output_size + n))
                    conversion_error("DEFLATE match before start of stream");
                continue;
            }
            header = true;
        }
    }
    for (usize i = 0; i < n; i++) crc = crc_byte(crc, out[i]);
    output_size += n;
    if (finished && header) {
        header = false;
        take(available & 7);
        u32 expected = take(16);
        expected |= take(16) << 16;
        u32 length = take(16);
        length |= take(16) << 16;
        if (~crc != expected || length != (u32)output_size || available || compressed_byte() != -1)
            conversion_error("invalid gzip trailer or unsupported extra member");
    }
    return n;
}
