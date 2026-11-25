#include "base.h"

// Clang lowers variable-width i128 shifts and multiplication to these helpers on WebAssembly.
typedef union Wide {
    __uint128_t value;
    struct { u64 low, high; } words;
} Wide;

__uint128_t __ashlti3(__uint128_t a, int shift) {
    Wide x = {.value = a}, r = {0};
    u32 n = (u32)shift;
    if (!n) return a;
    if (n < 64) {
        r.words.low = x.words.low << n;
        r.words.high = (x.words.high << n) | (x.words.low >> (64 - n));
    } else if (n < 128) r.words.high = x.words.low << (n - 64);
    return r.value;
}

__uint128_t __lshrti3(__uint128_t a, int shift) {
    Wide x = {.value = a}, r = {0};
    u32 n = (u32)shift;
    if (!n) return a;
    if (n < 64) {
        r.words.low = (x.words.low >> n) | (x.words.high << (64 - n));
        r.words.high = x.words.high >> n;
    } else if (n < 128) r.words.low = x.words.high >> (n - 64);
    return r.value;
}

__int128 __ashrti3(__int128 a, int shift) {
    Wide x = {.value = (__uint128_t)a}, r;
    u32 n = (u32)shift;
    i64 high = (i64)x.words.high;
    if (!n) return a;
    if (n < 64) {
        r.words.low = (x.words.low >> n) | (x.words.high << (64 - n));
        r.words.high = (u64)(high >> n);
    } else {
        r.words.high = (u64)(high >> 63);
        r.words.low = n < 128 ? (u64)(high >> (n - 64)) : r.words.high;
    }
    return (__int128)r.value;
}

__uint128_t __multi3(__uint128_t a, __uint128_t b) {
    Wide x = {.value = a}, y = {.value = b};
    u64 al = (u32)x.words.low, ah = x.words.low >> 32;
    u64 bl = (u32)y.words.low, bh = y.words.low >> 32;
    u64 low = al * bl, mid = ah * bl + (low >> 32);
    u64 carry = (u32)mid + al * bh;
    Wide result = {.words = {
        .low = (carry << 32) | (u32)low,
        .high = ah * bh + (mid >> 32) + (carry >> 32) +
                x.words.high * y.words.low + x.words.low * y.words.high,
    }};
    return result.value;
}
