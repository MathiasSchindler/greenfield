#include "ssh_transport.h"
#include "crypto/aes_gcm.h"
#include "crypto/crypto_util.h"
#include "crypto/curve25519.h"
#include "crypto/sha256.h"

#define SSH_KEX "curve25519-sha256"
#define SSH_CIPHER "aes128-gcm@openssh.com"
#define SSH_IDENT "SSH-2.0-Greenfield"
enum { SSH_PACKET_MAX = 35000, SSH_TX_MAX = 4096, SSH_TAG = 16 };
static u8 inbound[4 + SSH_PACKET_MAX + SSH_TAG], outbound[4 + SSH_TX_MAX + SSH_TAG];

bool ssh_equal(SshBytes a, SshBytes b) {
    return a.size == b.size && (!a.size || !memcmp(a.data, b.data, a.size));
}

static SshBytes take(SshReader *r, usize n) {
    if (r->failed || n > r->left.size) {
        r->failed = true;
        return (SshBytes){0};
    }
    SshBytes result = {r->left.data, n};
    r->left.data += n;
    r->left.size -= n;
    return result;
}

u8 ssh_byte(SshReader *r) {
    SshBytes value = take(r, 1);
    return value.size ? value.data[0] : 0;
}

u32 ssh_u32(SshReader *r) {
    SshBytes value = take(r, 4);
    return value.size ? net_get32(value.data) : 0;
}

SshBytes ssh_string(SshReader *r) {
    u32 len = ssh_u32(r);
    return take(r, len);
}

bool ssh_end(const SshReader *r) { return !r->failed && !r->left.size; }

static void put(SshWriter *w, SshBytes value) {
    if (w->failed || value.size > w->cap - w->size) {
        w->failed = true;
        return;
    }
    if (value.size) memcpy(w->data + w->size, value.data, value.size);
    w->size += value.size;
}

void ssh_put_byte(SshWriter *w, u8 value) { put(w, (SshBytes){&value, 1}); }
void ssh_put_u32(SshWriter *w, u32 value) {
    u8 b[4];
    net_put32(b, value);
    put(w, (SshBytes){b, sizeof b});
}
void ssh_put_string(SshWriter *w, SshBytes bytes) {
    if (bytes.size > w->cap) { w->failed = true; return; }
    ssh_put_u32(w, (u32)bytes.size);
    put(w, bytes);
}

static bool read_bytes(SshTransport *s, u8 *p, usize size) {
    while (size && time_ns() < s->deadline) {
        tcp_pump();
        i64 n = tcp_recv(s->handle, p, size);
        if (n == TCP_AGAIN) tcp_wait(s->deadline);
        else if (n <= 0) return false;
        else { p += (usize)n; size -= (usize)n; }
    }
    return !size;
}

static bool send_bytes(SshTransport *s, const u8 *p, usize size) {
    while (size && time_ns() < s->deadline) {
        i64 n = tcp_send(s->handle, p, size);
        tcp_pump();
        if (n == TCP_AGAIN) tcp_wait(s->deadline);
        else if (n <= 0) return false;
        else { p += (usize)n; size -= (usize)n; }
    }
    return !size;
}

static bool next_iv(u8 iv[12]) {
    for (usize i = 12; i > 4;) if (++iv[--i]) return true;
    return false;
}

SshWriter ssh_message(u8 type) {
    SshWriter msg = {outbound + 5, 0, SSH_TX_MAX - 32, false};
    ssh_put_byte(&msg, type);
    return msg;
}

bool ssh_send(SshTransport *s, SshWriter msg) {
    if (msg.failed) return false;
    usize align = s->tx.enabled ? 16 : 8, aad = s->tx.enabled ? 4 : 0;
    usize pad = align - ((5 - aad + msg.size) % align);
    if (pad < 4) pad += align;
    usize len = 1 + msg.size + pad;
    net_put32(outbound, (u32)len);
    outbound[4] = (u8)pad;
    if (crypto_random_bytes(msg.data + msg.size, pad)) return false;
    if (s->tx.enabled &&
        (crypto_aes128_gcm_encrypt(s->tx.key, s->tx.iv, outbound, 4, outbound + 4, len,
            outbound + 4, outbound + 4 + len) || !next_iv(s->tx.iv))) return false;
    return send_bytes(s, outbound, 4 + len + (s->tx.enabled ? SSH_TAG : 0));
}

static bool receive_packet(SshTransport *s, SshReader *msg) {
    if (!read_bytes(s, inbound, 4)) return false;
    usize len = net_get32(inbound), tag = s->rx.enabled ? SSH_TAG : 0;
    if (len < 6 || len > SSH_PACKET_MAX ||
        (s->rx.enabled ? len % 16 : (len + 4) % 8) ||
        !read_bytes(s, inbound + 4, len + tag)) return false;
    if (s->rx.enabled &&
        (crypto_aes128_gcm_decrypt(s->rx.key, s->rx.iv, inbound, 4, inbound + 4, len,
            inbound + 4 + len, inbound + 4) || !next_iv(s->rx.iv))) return false;
    usize pad = inbound[4];
    if (pad < 4 || pad > len - 2) return false;
    *msg = (SshReader){{inbound + 5, len - 1 - pad}, false};
    return true;
}

bool ssh_receive(SshTransport *s, SshReader *msg, u8 *type) {
    while (receive_packet(s, msg)) {
        *type = ssh_byte(msg);
        if (*type == 1) return false;
        if (*type != 2 && *type != 4) return true;
    }
    return false;
}

static bool contains_name(SshBytes names, SshBytes name, bool first) {
    for (usize at = 0; at < names.size;) {
        usize end = at;
        while (end < names.size && names.data[end] != ',') end++;
        if (ssh_equal((SshBytes){names.data + at, end - at}, name)) return true;
        if (first) break;
        at = end + 1;
    }
    return false;
}

static SshBytes positive_mpint(SshReader *r) {
    SshBytes value = ssh_string(r);
    if (!value.size || (value.data[0] & 0x80) ||
        (!value.data[0] && (value.size < 2 || !(value.data[1] & 0x80)))) return (SshBytes){0};
    if (!value.data[0]) { value.data++; value.size--; }
    return value;
}

bool ssh_parse_rsa(SshBytes blob, SshRsa *key) {
    SshReader r = {blob, false};
    if (!ssh_equal(ssh_string(&r), SSH_TEXT("ssh-rsa"))) return false;
    key->exponent = positive_mpint(&r);
    key->modulus = positive_mpint(&r);
    return ssh_end(&r) && ssh_equal(key->exponent, SSH_TEXT("\x01\x00\x01")) &&
        key->modulus.size >= 256 && key->modulus.size <= CRYPTO_RSA_MAX_MODULUS_SIZE &&
        (key->modulus.data[0] & 0x80) && (key->modulus.data[key->modulus.size - 1] & 1);
}

bool ssh_verify(const SshRsa *key, SshBytes sig, const u8 digest[32]) {
    u8 padded[CRYPTO_RSA_MAX_MODULUS_SIZE] = {0};
    if (!sig.size || sig.size > key->modulus.size) return false;
    memcpy(padded + key->modulus.size - sig.size, sig.data, sig.size);
    return !crypto_rsa_pkcs1_v15_verify_digest(key->modulus.data, key->modulus.size,
        key->exponent.data, key->exponent.size, padded, key->modulus.size, digest, 32, CRYPTO_RSA_HASH_SHA256);
}

static void hash_string(CryptoSha256Context *sha, SshBytes data) {
    u8 len[4];
    net_put32(len, (u32)data.size);
    crypto_sha256_update(sha, len, 4);
    crypto_sha256_update(sha, data.data, data.size);
}

static void derive(u8 *out, usize len, const u8 hash[32], SshBytes shared, u8 label) {
    CryptoSha256Context sha;
    u8 value[32];
    crypto_sha256_init(&sha);
    hash_string(&sha, shared);
    crypto_sha256_update(&sha, hash, 32);
    crypto_sha256_update(&sha, &label, 1);
    crypto_sha256_update(&sha, hash, 32);
    crypto_sha256_final(&sha, value);
    memcpy(out, value, len);
    crypto_secure_bzero(value, sizeof value);
    crypto_secure_bzero(&sha, sizeof sha);
}

static bool exchange_secret(SshTransport *s, CryptoSha256Context *sha, SshBytes peer, SshBytes host,
                            const CryptoRsaPrivateKey *priv, const SshRsa *pub) {
    u8 scalar[32], secret[33] = {0}, point[32], digest[32], sig[256], sig_blob[300];
    if (peer.size != 32 || crypto_random_bytes(scalar, sizeof scalar)) return false;
    int error = crypto_x25519_scalarmult_base(point, scalar) |
        crypto_x25519_scalarmult(secret + 1, scalar, peer.data);
    crypto_secure_bzero(scalar, sizeof scalar);
    if (error) {
        crypto_secure_bzero(secret, sizeof secret);
        return false;
    }
    /* RFC 8731 interprets the X25519 result bytes as a big-endian SSH integer. */
    usize at = 1;
    while (at < sizeof secret && !secret[at]) at++;
    if (at == sizeof secret) return false;
    if (secret[at] & 0x80) at--;
    SshBytes shared = {secret + at, sizeof secret - at};
    hash_string(sha, host);
    hash_string(sha, peer);
    hash_string(sha, (SshBytes){point, sizeof point});
    hash_string(sha, shared);
    crypto_sha256_final(sha, s->session_id);
    derive(s->rx.iv, sizeof s->rx.iv, s->session_id, shared, 'A');
    derive(s->tx.iv, sizeof s->tx.iv, s->session_id, shared, 'B');
    derive(s->rx.key, sizeof s->rx.key, s->session_id, shared, 'C');
    derive(s->tx.key, sizeof s->tx.key, s->session_id, shared, 'D');
    crypto_secure_bzero(secret, sizeof secret);
    crypto_sha256_hash(s->session_id, 32, digest);
    if (crypto_rsa2048_pkcs1_v15_sha256_sign(sig, digest, priv) ||
        !ssh_verify(pub, (SshBytes){sig, sizeof sig}, digest)) return false;
    SshWriter signature = {sig_blob, 0, sizeof sig_blob, false};
    ssh_put_string(&signature, SSH_TEXT(SSH_RSA_SHA256));
    ssh_put_string(&signature, (SshBytes){sig, sizeof sig});
    SshWriter reply = ssh_message(31);
    ssh_put_string(&reply, host);
    ssh_put_string(&reply, (SshBytes){point, sizeof point});
    ssh_put_string(&reply, (SshBytes){sig_blob, signature.size});
    return ssh_send(s, reply);
}

bool ssh_exchange(SshTransport *s, const CryptoRsaPrivateKey *priv, SshBytes host, const SshRsa *pub) {
    u8 id[255], cookie[16], type;
    usize len = 0;
    SshBytes greeting = SSH_TEXT(SSH_IDENT "\r\n");
    if (!send_bytes(s, greeting.data, greeting.size)) return false;
    while (len < sizeof id) {
        if (!read_bytes(s, id + len, 1)) return false;
        if (id[len++] == '\n') break;
    }
    if (len < 10 || id[len - 1] != '\n' || memcmp(id, "SSH-2.0-", 8)) return false;
    len--;
    if (id[len - 1] == '\r') len--;
    for (usize i = 8; i < len; i++) if (id[i] < ' ' || id[i] > '~') return false;
    if (len <= 8) return false;

    CryptoSha256Context sha;
    crypto_sha256_init(&sha);
    hash_string(&sha, (SshBytes){id, len});
    hash_string(&sha, SSH_TEXT(SSH_IDENT));
    if (crypto_random_bytes(cookie, sizeof cookie)) return false;
    SshWriter hello = ssh_message(20);
    put(&hello, (SshBytes){cookie, sizeof cookie});
    ssh_put_string(&hello, SSH_TEXT(SSH_KEX));
    ssh_put_string(&hello, SSH_TEXT(SSH_RSA_SHA256));
    for (u32 i = 0; i < 2; i++) ssh_put_string(&hello, SSH_TEXT(SSH_CIPHER));
    for (u32 i = 0; i < 2; i++) ssh_put_string(&hello, SSH_TEXT("hmac-sha2-256"));
    for (u32 i = 0; i < 2; i++) ssh_put_string(&hello, SSH_TEXT("none"));
    for (u32 i = 0; i < 2; i++) ssh_put_string(&hello, SSH_TEXT(""));
    ssh_put_byte(&hello, 0);
    ssh_put_u32(&hello, 0);
    if (!ssh_send(s, hello)) return false;

    SshReader msg;
    if (!ssh_receive(s, &msg, &type) || type != 20) return false;
    hash_string(&sha, (SshBytes){msg.left.data - 1, msg.left.size + 1});
    hash_string(&sha, (SshBytes){hello.data, hello.size});
    (void)take(&msg, 16);
    SshBytes kex = ssh_string(&msg), keys = ssh_string(&msg);
    if (!contains_name(kex, SSH_TEXT(SSH_KEX), false) ||
        !contains_name(keys, SSH_TEXT(SSH_RSA_SHA256), false)) return false;
    for (u32 i = 0; i < 2; i++)
        if (!contains_name(ssh_string(&msg), SSH_TEXT(SSH_CIPHER), false)) return false;
    for (u32 i = 0; i < 2; i++) (void)ssh_string(&msg); /* AEAD uses no separate MAC. */
    for (u32 i = 0; i < 2; i++)
        if (!contains_name(ssh_string(&msg), SSH_TEXT("none"), false)) return false;
    for (u32 i = 0; i < 2; i++) (void)ssh_string(&msg);
    u8 guessed = ssh_byte(&msg);
    if (ssh_u32(&msg) || !ssh_end(&msg) || guessed > 1) return false;
    bool ext_info = contains_name(kex, SSH_TEXT("ext-info-c"), false);
    if (guessed && (!contains_name(kex, SSH_TEXT(SSH_KEX), true) ||
        !contains_name(keys, SSH_TEXT(SSH_RSA_SHA256), true)) && !receive_packet(s, &msg)) return false;
    if (!ssh_receive(s, &msg, &type) || type != 30) return false;
    SshBytes peer = ssh_string(&msg);
    bool ok = ssh_end(&msg) && exchange_secret(s, &sha, peer, host, priv, pub);
    crypto_secure_bzero(&sha, sizeof sha);
    if (!ok || !ssh_send(s, ssh_message(21))) return false;
    s->tx.enabled = true;
    if (!ssh_receive(s, &msg, &type) || type != 21 || !ssh_end(&msg)) return false;
    s->rx.enabled = true;
    if (!ext_info) return true;
    SshWriter ext = ssh_message(7);
    ssh_put_u32(&ext, 1);
    ssh_put_string(&ext, SSH_TEXT("server-sig-algs"));
    ssh_put_string(&ext, SSH_TEXT(SSH_RSA_SHA256));
    return ssh_send(s, ext);
}
