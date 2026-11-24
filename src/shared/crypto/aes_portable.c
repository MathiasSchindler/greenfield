#include "crypto/aes_backend.h"
#include "base.h"

void crypto_aes128_encrypt_block(const CryptoAes128Context *ctx, const unsigned char in[16], unsigned char out[16]) {
    crypto_aes128_encrypt_portable(ctx, in, out);
}

void crypto_ghash_mul(unsigned char x[16], const unsigned char h[16]) {
    unsigned char z[16] = {0}, v[16];
    memcpy(v, h, sizeof v);
    for (int byte = 0; byte < 16; byte++) {
        unsigned char xb = x[byte];
        for (int bit = 0; bit < 8; bit++) {
            if (xb & 0x80u)
                for (int i = 0; i < 16; i++) z[i] ^= v[i];
            unsigned char lsb = (unsigned char)(v[15] & 1u);
            ghash_shift_right(v);
            if (lsb) v[0] ^= 0xe1u;
            xb = (unsigned char)(xb << 1);
        }
    }
    memcpy(x, z, sizeof z);
}
