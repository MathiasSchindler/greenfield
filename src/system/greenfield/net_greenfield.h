#ifndef GREENFIELD_NET_GREENFIELD_H
#define GREENFIELD_NET_GREENFIELD_H

#include "kernel_boot.h"

enum { NET_IP_HEADER = 20, NET_ETH_HEADER = 14, NET_MAX = 1514 };
#define NET_SECOND 1000000000ull

typedef struct Net {
    BootNetConfig config;
    u8 mac[6], neighbor_mac[6];
    u32 neighbor;
} Net;

typedef struct NetPacket {
    u8 frame[NET_MAX];
    usize header, len;
    u32 from, to;
    u8 protocol;
} NetPacket;

static inline u32 net_get16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static inline u32 net_get32(const u8 *p) { return net_get16(p) << 16 | net_get16(p + 2); }
static inline void net_put16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void net_put32(u8 *p, u32 v) { net_put16(p, v >> 16); net_put16(p + 2, v); }

u32 net_sum(u32 sum, const u8 *p, usize len);
u32 net_checksum(u32 sum);
bool net_ipv4(const char *text, u32 *address);
bool net_open(Net *net, bool need_lease);
bool net_bind(u32 protocol, u32 id, bool listener);
void net_unbind(u32 protocol, u32 id);
void net_idle(void);
void net_wait(u64 deadline);
i64 net_wait_status(u64 deadline);
bool net_config_valid(const BootNetConfig *config);
bool net_probe_address(Net *net, u32 address);
bool net_answer_arp(u8 *frame, usize len, const u8 *mac, u32 address);
void net_answer_echo(u8 *frame, usize header, usize len, const u8 *mac);
bool net_route(Net *net, u32 dest);
bool net_poll(Net *net, NetPacket *packet);
bool net_send(Net *net, const u8 *packet, usize len);
bool net_ip_send(Net *net, u32 from, u32 to, u8 protocol, u8 ttl, const u8 *data, usize len);
bool net_udp_send(Net *net, u32 from, u32 to, u32 sport, u32 dport, const u8 *data, usize len);
const u8 *net_udp_data(const NetPacket *packet, u32 sport, u32 dport, usize *len);
bool net_resolve(Net *net, const char *name, u32 *address);
int net_echo(Net *net, u32 dest, u8 ttl, u32 id, u32 seq, u32 *peer, u64 *elapsed);
int net_echo_payload(Net *net, u32 dest, u8 ttl, u32 id, u32 seq, u32 *peer, u64 *elapsed, usize payload);

#endif
