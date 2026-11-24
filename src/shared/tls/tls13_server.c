#include "tls/tls13_server.h"

#include "crypto/crypto_util.h"
#include "crypto/curve25519.h"
#include "crypto/hkdf_sha256.h"
#include "crypto/rsa.h"
#include "crypto/sha256.h"
#include "tls/tls13.h"
#include "tls/tls13_record.h"
#include "tls/tls13_transcript.h"

#define TLS13_HS_CLIENT_HELLO 1U
#define TLS13_HS_SERVER_HELLO 2U
#define TLS13_HS_ENCRYPTED_EXTENSIONS 8U
#define TLS13_HS_CERTIFICATE 11U
#define TLS13_HS_CERTIFICATE_VERIFY 15U
#define TLS13_HS_FINISHED 20U

#define TLS13_EXT_SUPPORTED_VERSIONS 0x002bU
#define TLS13_EXT_KEY_SHARE 0x0033U
#define TLS13_EXT_SIGNATURE_ALGORITHMS 0x000dU
#define TLS13_EXT_ALPN 0x0010U
#define TLS13_GROUP_X25519 0x001dU
#define TLS13_AES_128_GCM_SHA256 0x1301U
#define TLS13_SIG_RSA_PSS_RSAE_SHA256 0x0804U

static const unsigned char *tls13_server_empty_hash(void) {
    return (const unsigned char *)
        "\xe3\xb0\xc4\x42\x98\xfc\x1c\x14\x9a\xfb\xf4\xc8\x99\x6f\xb9\x24"
        "\x27\xae\x41\xe4\x64\x9b\x93\x4c\xa4\x95\x99\x1b\x78\x52\xb8\x55";
}

typedef struct {
    unsigned char random[32];
    unsigned char session_id[32];
    size_t session_id_len;
    unsigned char key_share[32];
    int has_tls13;
    int has_x25519;
    int has_cipher;
    int has_rsa_pss_sha256;
    bool alpn;
} Tls13ClientHelloInfo;

typedef struct {
    unsigned char *data;
    size_t capacity;
    size_t size;
} Tls13Buffer;

static unsigned short tls13_load_u16(const unsigned char *data) {
    return (unsigned short)(((unsigned short)data[0] << 8U) | (unsigned short)data[1]);
}

static unsigned int tls13_load_u24(const unsigned char *data) {
    return ((unsigned int)data[0] << 16U) | ((unsigned int)data[1] << 8U) | (unsigned int)data[2];
}

static void tls13_store_u16(unsigned char *data, unsigned int value) {
    data[0] = (unsigned char)(value >> 8U);
    data[1] = (unsigned char)value;
}

static void tls13_store_u24(unsigned char *data, unsigned int value) {
    data[0] = (unsigned char)(value >> 16U);
    data[1] = (unsigned char)(value >> 8U);
    data[2] = (unsigned char)value;
}

static int tls13_buffer_append(Tls13Buffer *buffer, const void *data, size_t length) {
    if (buffer == 0 || (data == 0 && length != 0U) || buffer->size > buffer->capacity || length > buffer->capacity - buffer->size) return -1;
    if (length != 0U) memcpy(buffer->data + buffer->size, data, length);
    buffer->size += length;
    return 0;
}

static int tls13_buffer_u8(Tls13Buffer *buffer, unsigned int value) {
    unsigned char byte = (unsigned char)value;
    return tls13_buffer_append(buffer, &byte, 1U);
}

static int tls13_buffer_u16(Tls13Buffer *buffer, unsigned int value) {
    unsigned char bytes[2];
    tls13_store_u16(bytes, value);
    return tls13_buffer_append(buffer, bytes, sizeof(bytes));
}

static int tls13_buffer_u24(Tls13Buffer *buffer, unsigned int value) {
    unsigned char bytes[3];
    tls13_store_u24(bytes, value);
    return tls13_buffer_append(buffer, bytes, sizeof(bytes));
}

static int tls13_begin_handshake(Tls13Buffer *buffer, unsigned int type, size_t *length_offset_out) {
    if (tls13_buffer_u8(buffer, type) != 0) return -1;
    *length_offset_out = buffer->size;
    return tls13_buffer_u24(buffer, 0U);
}

static int tls13_finish_handshake(Tls13Buffer *buffer, size_t length_offset) {
    size_t body_length;

    if (length_offset + 3U > buffer->size) return -1;
    body_length = buffer->size - length_offset - 3U;
    if (body_length > 0xffffffU) return -1;
    tls13_store_u24(buffer->data + length_offset, (unsigned int)body_length);
    return 0;
}

static int tls13_parse_vector_bounds(size_t pos, size_t length_size, size_t total, const unsigned char *data, size_t *payload_pos_out, size_t *payload_end_out) {
    size_t vector_length = 0U;
    size_t index;

    if (length_size == 0U || length_size > 3U || pos + length_size > total) return -1;
    for (index = 0U; index < length_size; ++index) vector_length = (vector_length << 8U) | (size_t)data[pos + index];
    if (pos + length_size + vector_length > total) return -1;
    *payload_pos_out = pos + length_size;
    *payload_end_out = pos + length_size + vector_length;
    return 0;
}

static int tls13_parse_client_hello(const unsigned char *message, size_t message_length, Tls13ClientHelloInfo *info) {
    const unsigned char *body;
    size_t body_length;
    size_t pos;
    size_t end;
    size_t extension_pos;
    size_t extension_end;
    u8 seen[8192] = {0};

    if (message == 0 || info == 0 || message_length < 4U || message[0] != TLS13_HS_CLIENT_HELLO || tls13_load_u24(message + 1U) + 4U != message_length) return -1;
    memset(info, 0, sizeof(*info));
    body = message + 4U;
    body_length = message_length - 4U;
    if (body_length < 38U || tls13_load_u16(body) != 0x0303U) return -1;
    memcpy(info->random, body + 2U, sizeof(info->random));
    pos = 34U;
    if (pos >= body_length || body[pos] > sizeof(info->session_id) || pos + 1U + body[pos] > body_length) return -1;
    info->session_id_len = body[pos];
    if (info->session_id_len != 0U) memcpy(info->session_id, body + pos + 1U, info->session_id_len);
    pos += 1U + info->session_id_len;
    if (tls13_parse_vector_bounds(pos, 2U, body_length, body, &pos, &end) != 0 || ((end - pos) & 1U) != 0) return -1;
    while (pos + 2U <= end) {
        if (tls13_load_u16(body + pos) == TLS13_AES_128_GCM_SHA256) info->has_cipher = 1;
        pos += 2U;
    }
    if (end + 2U > body_length || body[end] != 1U || body[end + 1U] != 0U) return -1;
    pos = end + 2U;
    if (pos == body_length) return -1;
    if (tls13_parse_vector_bounds(pos, 2U, body_length, body, &extension_pos, &extension_end) != 0 ||
        extension_end != body_length) return -1;
    while (extension_pos + 4U <= extension_end) {
        unsigned int extension_type = tls13_load_u16(body + extension_pos);
        size_t extension_length = tls13_load_u16(body + extension_pos + 2U);
        const unsigned char *extension_data;
        size_t extension_data_end;
        size_t cursor;

        u8 bit = (u8)(1U << (extension_type & 7U));
        if (seen[extension_type >> 3U] & bit) return -1;
        seen[extension_type >> 3U] |= bit;
        extension_pos += 4U;
        if (extension_pos + extension_length > extension_end) return -1;
        extension_data = body + extension_pos;
        extension_data_end = extension_length;
        if (extension_type == TLS13_EXT_SUPPORTED_VERSIONS) {
            if (extension_length < 1U || 1U + extension_data[0] != extension_length || (extension_data[0] & 1U) != 0U) return -1;
            for (cursor = 1U; cursor + 2U <= extension_length; cursor += 2U) {
                if (tls13_load_u16(extension_data + cursor) == 0x0304U) info->has_tls13 = 1;
            }
        } else if (extension_type == TLS13_EXT_KEY_SHARE) {
            size_t share_pos;
            size_t share_end;
            if (tls13_parse_vector_bounds(0U, 2U, extension_length, extension_data, &share_pos, &share_end) != 0 ||
                share_end != extension_length) return -1;
            while (share_pos + 4U <= share_end) {
                unsigned int group = tls13_load_u16(extension_data + share_pos);
                size_t key_length = tls13_load_u16(extension_data + share_pos + 2U);
                share_pos += 4U;
                if (share_pos + key_length > share_end) return -1;
                if (group == TLS13_GROUP_X25519 && key_length == 32U) {
                    if (info->has_x25519) return -1;
                    memcpy(info->key_share, extension_data + share_pos, 32U);
                    info->has_x25519 = 1;
                }
                share_pos += key_length;
            }
            if (share_pos != share_end) return -1;
        } else if (extension_type == TLS13_EXT_SIGNATURE_ALGORITHMS) {
            size_t algorithm_pos;
            size_t algorithm_end;
            if (tls13_parse_vector_bounds(0U, 2U, extension_length, extension_data, &algorithm_pos, &algorithm_end) != 0 ||
                algorithm_end != extension_length || ((algorithm_end - algorithm_pos) & 1U) != 0) return -1;
            while (algorithm_pos + 2U <= algorithm_end) {
                if (tls13_load_u16(extension_data + algorithm_pos) == TLS13_SIG_RSA_PSS_RSAE_SHA256) info->has_rsa_pss_sha256 = 1;
                algorithm_pos += 2U;
            }
        } else if (extension_type == TLS13_EXT_ALPN) {
            size_t end_alpn;
            if (tls13_parse_vector_bounds(0U, 2U, extension_length, extension_data, &cursor, &end_alpn) ||
                end_alpn != extension_length) return -1;
            while (cursor < end_alpn) {
                u32 length = extension_data[cursor++];
                if (!length || length > end_alpn - cursor) return -1;
                if (length == 8 && !memcmp(extension_data + cursor, "http/1.1", 8)) info->alpn = true;
                cursor += length;
            }
            if (!info->alpn) return -1;
        }
        extension_pos += extension_data_end;
    }
    return extension_pos == extension_end && info->has_tls13 && info->has_x25519 &&
        info->has_cipher && info->has_rsa_pss_sha256 ? 0 : -1;
}

static int tls13_build_server_hello(const Tls13ClientHelloInfo *client, const unsigned char server_random[32], const unsigned char server_public_key[32], unsigned char *out, size_t out_capacity, size_t *out_length) {
    Tls13Buffer buffer;
    size_t handshake_length_offset;
    size_t extensions_length_offset;
    size_t extensions_start;
    size_t extensions_length;

    buffer.data = out;
    buffer.capacity = out_capacity;
    buffer.size = 0U;
    if (tls13_begin_handshake(&buffer, TLS13_HS_SERVER_HELLO, &handshake_length_offset) != 0 ||
        tls13_buffer_u16(&buffer, 0x0303U) != 0 ||
        tls13_buffer_append(&buffer, server_random, 32U) != 0 ||
        tls13_buffer_u8(&buffer, (unsigned int)client->session_id_len) != 0 ||
        tls13_buffer_append(&buffer, client->session_id, client->session_id_len) != 0 ||
        tls13_buffer_u16(&buffer, TLS13_AES_128_GCM_SHA256) != 0 ||
        tls13_buffer_u8(&buffer, 0U) != 0) return -1;
    extensions_length_offset = buffer.size;
    if (tls13_buffer_u16(&buffer, 0U) != 0) return -1;
    extensions_start = buffer.size;
    if (tls13_buffer_u16(&buffer, TLS13_EXT_SUPPORTED_VERSIONS) != 0 || tls13_buffer_u16(&buffer, 2U) != 0 || tls13_buffer_u16(&buffer, 0x0304U) != 0) return -1;
    if (tls13_buffer_u16(&buffer, TLS13_EXT_KEY_SHARE) != 0 || tls13_buffer_u16(&buffer, 36U) != 0 || tls13_buffer_u16(&buffer, TLS13_GROUP_X25519) != 0 || tls13_buffer_u16(&buffer, 32U) != 0 || tls13_buffer_append(&buffer, server_public_key, 32U) != 0) return -1;
    extensions_length = buffer.size - extensions_start;
    if (extensions_length > 0xffffU) return -1;
    tls13_store_u16(buffer.data + extensions_length_offset, (unsigned int)extensions_length);
    if (tls13_finish_handshake(&buffer, handshake_length_offset) != 0) return -1;
    *out_length = buffer.size;
    return 0;
}

static int tls13_build_encrypted_extensions(bool alpn, unsigned char *out, size_t out_capacity, size_t *out_length) {
    Tls13Buffer buffer;
    size_t handshake_length_offset;

    buffer.data = out;
    buffer.capacity = out_capacity;
    buffer.size = 0U;
    static const u8 http11[] = {0, 16, 0, 11, 0, 9, 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    if (tls13_begin_handshake(&buffer, TLS13_HS_ENCRYPTED_EXTENSIONS, &handshake_length_offset) ||
        tls13_buffer_u16(&buffer, alpn ? sizeof http11 : 0U) ||
        (alpn && tls13_buffer_append(&buffer, http11, sizeof http11)) ||
        tls13_finish_handshake(&buffer, handshake_length_offset)) return -1;
    *out_length = buffer.size;
    return 0;
}

static usize der_sequence(const u8 *p, usize len) {
    if (len < 2 || p[0] != 0x30) return 0;
    usize header = 2, size = p[1];
    if (p[1] & 0x80) {
        u32 count = p[1] & 0x7f;
        if (!count || count > 2 || len < 2 + count || !p[2]) return 0;
        size = 0;
        while (count--) size = (size << 8) | p[header++];
        if (size < 128) return 0;
    }
    return size && size <= len - header ? header + size : 0;
}

bool tls13_credentials(Tls13ServerCredentials *creds, const u8 *chain, usize len,
                       const u8 *pkcs1, usize key_len) {
    if (!len || len > TLS13_CERT_MAX || !key_len || der_sequence(pkcs1, key_len) != key_len) return false;
    u32 count = 0;
    for (usize at = 0; at < len;) {
        usize entry = der_sequence(chain + at, len - at);
        if (!entry || ++count > 8) return false;
        at += entry;
    }
    if (crypto_rsa2048_parse_private_key_der(&creds->key, pkcs1, key_len)) {
        crypto_secure_bzero(&creds->key, sizeof creds->key);
        return false;
    }
    creds->chain = chain;
    creds->chain_len = len;
    return true;
}

static int tls13_build_certificate(const Tls13ServerCredentials *creds, u8 *out,
                                   usize out_capacity, usize *out_length) {
    Tls13Buffer buffer;
    size_t handshake_length_offset;
    size_t list_length_offset;
    size_t list_start;
    size_t list_length;

    buffer.data = out;
    buffer.capacity = out_capacity;
    buffer.size = 0U;
    if (tls13_begin_handshake(&buffer, TLS13_HS_CERTIFICATE, &handshake_length_offset) != 0 || tls13_buffer_u8(&buffer, 0U) != 0) return -1;
    list_length_offset = buffer.size;
    if (tls13_buffer_u24(&buffer, 0U) != 0) return -1;
    list_start = buffer.size;
    for (usize at = 0; at < creds->chain_len;) {
        usize entry = der_sequence(creds->chain + at, creds->chain_len - at);
        if (!entry || tls13_buffer_u24(&buffer, (u32)entry) ||
            tls13_buffer_append(&buffer, creds->chain + at, entry) || tls13_buffer_u16(&buffer, 0)) return -1;
        at += entry;
    }
    list_length = buffer.size - list_start;
    if (list_length > 0xffffffU) return -1;
    tls13_store_u24(buffer.data + list_length_offset, (unsigned int)list_length);
    if (tls13_finish_handshake(&buffer, handshake_length_offset) != 0) return -1;
    *out_length = buffer.size;
    return 0;
}

static int tls13_build_certificate_verify(const Tls13ServerCredentials *creds, const unsigned char transcript_hash[32], unsigned char *out, size_t out_capacity, size_t *out_length) {
    static const char context[] = "TLS 1.3, server CertificateVerify";
    unsigned char signed_content[64U + sizeof(context) + 32U];
    unsigned char signature[CRYPTO_RSA2048_MODULUS_SIZE];
    size_t signature_length = 0U;
    Tls13Buffer buffer;
    size_t handshake_length_offset;
    size_t index;

    for (index = 0U; index < 64U; ++index) signed_content[index] = 0x20U;
    memcpy(signed_content + 64U, context, sizeof(context) - 1U);
    signed_content[64U + sizeof(context) - 1U] = 0U;
    memcpy(signed_content + 64U + sizeof(context), transcript_hash, 32U);
    if (crypto_rsa2048_pss_sha256_sign(signature, sizeof(signature), &signature_length, signed_content, sizeof(signed_content), &creds->key) != 0) {
        crypto_secure_bzero(signed_content, sizeof(signed_content));
        return -1;
    }
    buffer.data = out;
    buffer.capacity = out_capacity;
    buffer.size = 0U;
    if (tls13_begin_handshake(&buffer, TLS13_HS_CERTIFICATE_VERIFY, &handshake_length_offset) != 0 ||
        tls13_buffer_u16(&buffer, TLS13_SIG_RSA_PSS_RSAE_SHA256) != 0 ||
        tls13_buffer_u16(&buffer, (unsigned int)signature_length) != 0 ||
        tls13_buffer_append(&buffer, signature, signature_length) != 0 ||
        tls13_finish_handshake(&buffer, handshake_length_offset) != 0) {
        crypto_secure_bzero(signed_content, sizeof(signed_content));
        crypto_secure_bzero(signature, sizeof(signature));
        return -1;
    }
    *out_length = buffer.size;
    crypto_secure_bzero(signed_content, sizeof(signed_content));
    crypto_secure_bzero(signature, sizeof(signature));
    return 0;
}

static int tls13_build_finished(const unsigned char traffic_secret[32], const unsigned char transcript_hash[32], unsigned char *out, size_t out_capacity, size_t *out_length) {
    unsigned char finished_key[32];
    unsigned char verify_data[32];
    Tls13Buffer buffer;
    size_t handshake_length_offset;

    if (tls13_finished_key(traffic_secret, finished_key) != 0) return -1;
    tls13_finished_verify_data(finished_key, transcript_hash, verify_data);
    buffer.data = out;
    buffer.capacity = out_capacity;
    buffer.size = 0U;
    if (tls13_begin_handshake(&buffer, TLS13_HS_FINISHED, &handshake_length_offset) != 0 || tls13_buffer_append(&buffer, verify_data, sizeof(verify_data)) != 0 || tls13_finish_handshake(&buffer, handshake_length_offset) != 0) {
        crypto_secure_bzero(finished_key, sizeof(finished_key));
        crypto_secure_bzero(verify_data, sizeof(verify_data));
        return -1;
    }
    *out_length = buffer.size;
    crypto_secure_bzero(finished_key, sizeof(finished_key));
    crypto_secure_bzero(verify_data, sizeof(verify_data));
    return 0;
}

static int tls13_derive_key_iv(const unsigned char secret[32], unsigned char key[16], unsigned char iv[12]) {
    return tls13_hkdf_expand_label(secret, "key", 0, 0, key, 16U) != 0 || tls13_hkdf_expand_label(secret, "iv", 0, 0, iv, 12U) != 0 ? -1 : 0;
}

enum { EXPECT_HELLO, EXPECT_FINISHED, ESTABLISHED, RETIRED };
#define RECORD_LIMIT (1ull << 20)
typedef struct FlightWork {
    u8 random[32], private[32], public[32], shared[32], zeros[32];
    u8 early[32], derived[32], secret[32], hash[32], incoming[32], outgoing[32];
    u8 key[16], iv[12], finished_key[32];
    struct Tls13Transcript transcript;
    u8 messages[TLS13_PLAIN_MAX];
} FlightWork;

static bool server_flight(Ctx *ctx, Tls13Server *s, const Tls13ServerCredentials *creds,
                          u8 *flight, usize *out_len, Tls13FlightTiming *timing) {
    Tls13ClientHelloInfo client;
    if (tls13_parse_client_hello(s->handshake, s->used, &client)) return false;
    Scratch scratch = scratch_begin(ctx, 0);
    FlightWork *w = new(scratch.arena, FlightWork);
    usize hello, n, used = 0;
    bool ok = false;
    if (crypto_random_bytes(w->random, 32) || crypto_random_bytes(w->private, 32) ||
        crypto_x25519_scalarmult_base(w->public, w->private) ||
        crypto_x25519_scalarmult(w->shared, w->private, client.key_share) ||
        crypto_constant_time_equal(w->shared, w->zeros, 32)) goto done;
    if (tls13_build_server_hello(&client, w->random, w->public, flight + 5, 512, &hello)) goto done;
    flight[0] = TLS_CONTENT_HANDSHAKE;
    flight[1] = flight[2] = 3;
    tls13_store_u16(flight + 3, (u32)hello);
    tls13_transcript_init(&w->transcript);
    tls13_transcript_update(&w->transcript, s->handshake, s->used);
    tls13_transcript_update(&w->transcript, flight + 5, hello);
    crypto_hkdf_sha256_extract(w->early, w->zeros, 32, w->zeros, 32);
    if (tls13_derive_secret(w->early, "derived", tls13_server_empty_hash(), w->derived)) goto done;
    crypto_hkdf_sha256_extract(w->secret, w->derived, 32, w->shared, 32);
    tls13_transcript_final(&w->transcript, w->hash);
    if (tls13_derive_secret(w->secret, "c hs traffic", w->hash, w->incoming) ||
        tls13_derive_secret(w->secret, "s hs traffic", w->hash, w->outgoing) ||
        tls13_derive_key_iv(w->incoming, s->hs_key, s->hs_iv) ||
        tls13_derive_key_iv(w->outgoing, w->key, w->iv)) goto done;
    if (tls13_build_encrypted_extensions(client.alpn, w->messages, sizeof w->messages, &n)) goto done;
    used += n;
    if (tls13_build_certificate(creds, w->messages + used, sizeof w->messages - used, &n)) goto done;
    used += n;
    tls13_transcript_update(&w->transcript, w->messages, used);
    tls13_transcript_final(&w->transcript, w->hash);
    u64 sign_started = timing ? time_ns() : 0;
    if (tls13_build_certificate_verify(creds, w->hash, w->messages + used, sizeof w->messages - used, &n)) goto done;
    if (timing) timing->signing_ns = time_ns() - sign_started;
    tls13_transcript_update(&w->transcript, w->messages + used, n);
    used += n;
    tls13_transcript_final(&w->transcript, w->hash);
    if (tls13_build_finished(w->outgoing, w->hash, w->messages + used, sizeof w->messages - used, &n)) goto done;
    tls13_transcript_update(&w->transcript, w->messages + used, n);
    used += n;
    tls13_transcript_final(&w->transcript, w->hash);
    if (tls13_finished_key(w->incoming, w->finished_key)) goto done;
    tls13_finished_verify_data(w->finished_key, w->hash, s->expected);
    if (tls13_record_encrypt(w->key, w->iv, 0, TLS_CONTENT_HANDSHAKE, w->messages, used,
                             flight + hello + 5, TLS13_WIRE_MAX - hello - 5, &n)) goto done;
    if (tls13_derive_secret(w->secret, "derived", tls13_server_empty_hash(), w->derived)) goto done;
    crypto_hkdf_sha256_extract(w->secret, w->derived, 32, w->zeros, 32);
    if (tls13_derive_secret(w->secret, "c ap traffic", w->hash, w->incoming) ||
        tls13_derive_secret(w->secret, "s ap traffic", w->hash, w->outgoing) ||
        tls13_derive_key_iv(w->incoming, s->key_in, s->iv_in) ||
        tls13_derive_key_iv(w->outgoing, s->key_out, s->iv_out)) goto done;
    *out_len = hello + 5 + n;
    ok = true;
done:
    crypto_secure_bzero(w, sizeof *w);
    scratch_end(scratch);
    crypto_secure_bzero(s->handshake, s->used);
    s->used = 0;
    return ok;
}

int tls13_server_record(Ctx *ctx, Tls13Server *s, const Tls13ServerCredentials *creds,
                        const u8 *record, usize len, u8 *plain, u8 *flight, usize *out_len, Tls13FlightTiming *timing) {
    *out_len = 0;
    if (len < 5 || len > TLS13_WIRE_MAX || len != 5U + tls13_load_u16(record + 3)) return TLS13_ERROR;
    u8 type = record[0];
    const u8 *data = record + 5;
    usize size = len - 5;
    if (s->stage == RETIRED) return TLS13_ERROR;
    if (type == TLS_CONTENT_CHANGE_CIPHER_SPEC && s->stage == EXPECT_FINISHED &&
        tls13_load_u16(record + 1) == 0x0303 && size == 1 && data[0] == 1) return TLS13_MORE;
    if (s->stage == EXPECT_HELLO) {
        u16 version = tls13_load_u16(record + 1);
        if (type != TLS_CONTENT_HANDSHAKE || (version != 0x0301 && version != 0x0303) ||
            !size || size > sizeof s->handshake - s->used) return TLS13_ERROR;
        memcpy(s->handshake + s->used, data, size);
        s->used += (u32)size;
        if (s->used < 4) return TLS13_MORE;
        usize total = 4U + tls13_load_u24(s->handshake + 1);
        if (s->handshake[0] != TLS13_HS_CLIENT_HELLO || total > sizeof s->handshake || s->used > total)
            return TLS13_ERROR;
        if (s->used < total) return TLS13_MORE;
        if (!server_flight(ctx, s, creds, flight, out_len, timing)) return TLS13_ERROR;
        s->stage = EXPECT_FINISHED;
        return TLS13_FLIGHT;
    }
    bool handshake = s->stage == EXPECT_FINISHED;
    u64 *seq = handshake ? &s->hs_seq : &s->seq_in;
    if (*seq >= RECORD_LIMIT || tls13_record_decrypt(handshake ? s->hs_key : s->key_in,
        handshake ? s->hs_iv : s->iv_in, *seq, record, len, &type, plain, &size)) return TLS13_ERROR;
    (*seq)++;
    if (type == TLS_CONTENT_ALERT)
        return !handshake && size == 2 && plain[1] == 0 ? TLS13_CLOSED : TLS13_ERROR;
    if (handshake) {
        if (type != TLS_CONTENT_HANDSHAKE || !size || size > 36U - s->used) return TLS13_ERROR;
        memcpy(s->handshake + s->used, plain, size);
        s->used += (u32)size;
        if (s->used < 36) return TLS13_MORE;
        if (s->handshake[0] != TLS13_HS_FINISHED || tls13_load_u24(s->handshake + 1) != 32 ||
            !crypto_constant_time_equal(s->expected, s->handshake + 4, 32)) return TLS13_ERROR;
        crypto_secure_bzero(s->hs_key, sizeof s->hs_key);
        crypto_secure_bzero(s->hs_iv, sizeof s->hs_iv);
        crypto_secure_bzero(s->expected, sizeof s->expected);
        crypto_secure_bzero(s->handshake, s->used);
        s->used = 0;
        s->stage = ESTABLISHED;
        return TLS13_OPEN;
    }
    if (type != TLS_CONTENT_APPLICATION_DATA) return TLS13_ERROR;
    *out_len = size;
    return TLS13_DATA;
}

static bool send_record(Tls13Server *s, u8 type, const u8 *plain, usize len,
                        u8 *wire, usize *out_len) {
    if (s->stage != ESTABLISHED || s->seq_out >= RECORD_LIMIT ||
        tls13_record_encrypt(s->key_out, s->iv_out, s->seq_out, type, plain, len,
                             wire, TLS13_WIRE_MAX, out_len)) return false;
    s->seq_out++;
    return true;
}

bool tls13_server_send(Tls13Server *s, const u8 *plain, usize len, u8 *wire, usize *out_len) {
    return send_record(s, TLS_CONTENT_APPLICATION_DATA, plain, len, wire, out_len);
}

bool tls13_server_close(Tls13Server *s, u8 *wire, usize *out_len) {
    static const u8 notify[] = {1, 0};
    bool ok = send_record(s, TLS_CONTENT_ALERT, notify, sizeof notify, wire, out_len);
    s->stage = RETIRED;
    return ok;
}

void tls13_server_clear(Tls13Server *s) { crypto_secure_bzero(s, sizeof *s); }
