#ifndef GREENFIELD_TLS13_SERVER_H
#define GREENFIELD_TLS13_SERVER_H
#include "memory.h"
#include "crypto/rsa.h"

enum { TLS13_CERT_MAX = 12288, TLS13_PLAIN_MAX = 16384, TLS13_WIRE_MAX = 16645 };
enum { TLS13_MORE, TLS13_FLIGHT, TLS13_OPEN, TLS13_DATA, TLS13_CLOSED, TLS13_ERROR };

typedef struct Tls13ServerCredentials {
    CryptoRsaPrivateKey key;
    const u8 *chain;
    usize chain_len;
} Tls13ServerCredentials;

typedef struct Tls13Server {
    u8 key_in[16], iv_in[12], key_out[16], iv_out[12];
    u8 hs_key[16], hs_iv[12], expected[32];
    u64 seq_in, seq_out, hs_seq;
    u32 stage, used;
    u8 handshake[TLS13_PLAIN_MAX];
} Tls13Server;

typedef struct Tls13FlightTiming {
    u64 signing_ns;
} Tls13FlightTiming;

bool tls13_credentials(Tls13ServerCredentials *creds, const u8 *chain, usize len,
                       const u8 *pkcs1, usize key_len);
int tls13_server_record(Ctx *ctx, Tls13Server *s, const Tls13ServerCredentials *creds,
                        const u8 *record, usize len, u8 *plain, u8 *flight, usize *out_len, Tls13FlightTiming *timing);
bool tls13_server_send(Tls13Server *s, const u8 *plain, usize len, u8 *wire, usize *out_len);
bool tls13_server_close(Tls13Server *s, u8 *wire, usize *out_len);
void tls13_server_clear(Tls13Server *s);
#endif
