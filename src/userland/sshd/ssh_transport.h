#ifndef GREENFIELD_SSH_TRANSPORT_H
#define GREENFIELD_SSH_TRANSPORT_H

#include "tcp_greenfield.h"
#include "crypto/rsa.h"

#define SSH_RSA_SHA256 "rsa-sha2-256"
typedef struct SshBytes { const u8 *data; usize size; } SshBytes;
#define SSH_TEXT(s) ((SshBytes){(const u8 *)(s), sizeof(s) - 1})

typedef struct SshReader { SshBytes left; bool failed; } SshReader;
typedef struct SshWriter { u8 *data; usize size, cap; bool failed; } SshWriter;
typedef struct SshRsa { SshBytes modulus, exponent; } SshRsa;
typedef struct SshCipher { u8 key[16], iv[12]; bool enabled; } SshCipher;
typedef struct SshTransport {
    u64 handle, deadline;
    SshCipher rx, tx;
    u8 session_id[32];
} SshTransport;

bool ssh_equal(SshBytes a, SshBytes b);
u8 ssh_byte(SshReader *r);
u32 ssh_u32(SshReader *r);
SshBytes ssh_string(SshReader *r);
bool ssh_end(const SshReader *r);
void ssh_put_byte(SshWriter *w, u8 value);
void ssh_put_u32(SshWriter *w, u32 value);
void ssh_put_string(SshWriter *w, SshBytes bytes);
SshWriter ssh_message(u8 type);
bool ssh_send(SshTransport *s, SshWriter msg);
bool ssh_receive(SshTransport *s, SshReader *msg, u8 *type);
bool ssh_parse_rsa(SshBytes blob, SshRsa *key);
bool ssh_verify(const SshRsa *key, SshBytes sig, const u8 digest[32]);
bool ssh_exchange(SshTransport *s, const CryptoRsaPrivateKey *priv, SshBytes host, const SshRsa *pub);

#endif
