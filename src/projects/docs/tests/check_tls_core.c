#include "tls/tls13_record.h"
#include "crypto/aes_gcm.h"
#include "crypto/curve25519.h"
#include "base.h"

static u8 input[16384], staging[16385], sealed[16385];

static void check_record_suffix(const u8 key[16], const u8 iv[12]) {
    static const usize sizes[] = {0, 1, 15, 16, 17, 1460, 16383, 16384};
    static const u8 aad[] = {23, 3, 3, 0x40, 0x11};
    for (usize i = 0; i < sizeof input; i++) input[i] = (u8)(i * 13);
    for (usize i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        usize len = sizes[i];
        u8 before[16], after[16];
        memcpy(staging, input, len);
        staging[len] = TLS_CONTENT_APPLICATION_DATA;
        if (crypto_aes128_gcm_encrypt(key, iv, aad, sizeof aad, staging, len + 1, staging, before) ||
            crypto_aes128_gcm_encrypt_suffix(key, iv, aad, sizeof aad, input, len,
                                             TLS_CONTENT_APPLICATION_DATA, sealed, after) ||
            memcmp(staging, sealed, len + 1) || memcmp(before, after, sizeof before))
            die("direct TLS record encryption changed ciphertext or tag");
    }
}

static void bench_record_suffix(const u8 key[16], usize len) {
    enum { RUNS = 256 };
    u64 totals[2] = {0};
    for (u32 batch = 0; batch < 6; batch++) {
        for (u32 lane = 0; lane < 2; lane++) {
            bool direct = ((batch + lane) & 1) != 0;
            u8 iv[12] = {0}, tag[16];
            u64 start = time_ns();
            for (u32 i = 0; i < RUNS; i++) {
                iv[0] = (u8)i;
                iv[1] = (u8)batch;
                if (direct) {
                    if (crypto_aes128_gcm_encrypt_suffix(key, iv, 0, 0, input, len,
                                                        23, sealed, tag)) die("benchmark encryption failed");
                } else {
                    memcpy(sealed, input, len);
                    sealed[len] = 23;
                    if (crypto_aes128_gcm_encrypt(key, iv, 0, 0, sealed, len + 1, sealed, tag))
                        die("benchmark encryption failed");
                }
            }
            totals[direct] += time_ns() - start;
        }
    }
    Out out = {0};
    out_u64(&out, len);
    out_char(&out, ',');
    out_u64(&out, totals[0] / (6 * RUNS));
    out_char(&out, ',');
    out_u64(&out, totals[1] / (6 * RUNS));
    out_char(&out, '\n');
    out_flush(&out, 1);
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)ctx;
    static const u8 scalar[] =
        "\x77\x07\x6d\x0a\x73\x18\xa5\x7d\x3c\x16\xc1\x72\x51\xb2\x66\x45"
        "\xdf\x4c\x2f\x87\xeb\xc0\x99\x2a\xb1\x77\xfb\xa5\x1d\xb9\x2c\x2a";
    static const u8 public_key[] =
        "\x85\x20\xf0\x09\x89\x30\xa7\x54\x74\x8b\x7d\xdc\xb4\x3e\xf7\x5a"
        "\x0d\xbf\x3a\x0d\x26\x38\x1a\xf4\xeb\xa4\xa9\x8e\xaa\x9b\x4e\x6a";
    u8 actual[32];
    if (crypto_x25519_scalarmult_base(actual, scalar) || memcmp(actual, public_key, sizeof actual))
        die("X25519 RFC 7748 public key vector failed");

    static const u8 key[16] = {0}, iv[12] = {0}, plaintext[16] = {0};
    static const u8 ciphertext[] = "\x03\x88\xda\xce\x60\xb6\xa3\x92\xf3\x28\xc2\xb9\x71\xb2\xfe\x78";
    static const u8 tag[] = "\xab\x6e\x47\xd4\x2c\xec\x13\xbd\xf5\x3a\x67\xb2\x12\x57\xbd\xdf";
    u8 got_tag[16];
    if (crypto_aes128_gcm_encrypt(key, iv, 0, 0, plaintext, sizeof plaintext, actual, got_tag) ||
        memcmp(actual, ciphertext, sizeof plaintext) || memcmp(got_tag, tag, sizeof got_tag))
        die("AES-128-GCM known-answer vector failed");

    u8 wire[64], type;
    usize len, out;
    if (tls13_record_encrypt(key, iv, 7, TLS_CONTENT_APPLICATION_DATA,
                             plaintext, sizeof plaintext, wire, sizeof wire, &len) ||
        tls13_record_decrypt(key, iv, 7, wire, len, &type, actual, &out) ||
        type != TLS_CONTENT_APPLICATION_DATA || out != sizeof plaintext || memcmp(actual, plaintext, out))
        die("TLS record round trip failed");
    wire[len - 1] ^= 1;
    if (!tls13_record_decrypt(key, iv, 7, wire, len, &type, actual, &out))
        die("TLS record with incorrect authentication tag accepted");
    check_record_suffix(key, iv);
    if (argc == 2 && text_equal(argv[1], "--bench")) {
        static const char header[] = "bytes,staged_ns_per_record,direct_ns_per_record\n";
        write_all(1, header, sizeof header - 1);
        bench_record_suffix(key, 1460);
        bench_record_suffix(key, 16384);
    } else if (argc != 1) die("usage: docs_tls_core_check [--bench]");
    return 0;
}
