#ifndef GREENFIELD_AES_BACKEND_H
#define GREENFIELD_AES_BACKEND_H

#include "crypto/aes.h"

void crypto_aes128_encrypt_portable(const CryptoAes128Context *ctx, const unsigned char in[16], unsigned char out[16]);
void crypto_ghash_mul(unsigned char x[16], const unsigned char h[16]);

static inline void ghash_shift_right(unsigned char v[16]) {
    unsigned char carry = 0;
    for (int i = 0; i < 16; i++) {
        unsigned char b = v[i], next = (unsigned char)(b & 1u);
        v[i] = (unsigned char)((b >> 1) | (carry ? 0x80u : 0x00u));
        carry = next;
    }
}

#endif
