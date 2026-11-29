#ifndef GREENFIELD_NET_IPV6_H
#define GREENFIELD_NET_IPV6_H

#include "net_greenfield.h"

enum { NET_IP6 = 40, NET_IPV6 = 0x86dd };
typedef struct NetIpv6 {
    u8 link[16], global[16], mac[6];
    u8 router[16], hop[16], neighbor[6];
    u64 expires, preferred, solicit_at, router_until, neighbor_until;
    u64 link_ready, global_ready, query_until;
    u8 solicitations;
    bool link_duplicate, global_duplicate, on_link, did_link_dad, did_global_dad;
} NetIpv6;

bool net_ipv6_parse(const char *text, u8 address[16]);
void net_ipv6_init(NetIpv6 *net, const u8 mac[6], u64 now);
bool net_ipv6_local(const NetIpv6 *net, const u8 address[16], u64 now);
bool net_ipv6_unicast(const u8 address[16]);
u32 net_ipv6_sum(const u8 *ip, u8 protocol, usize len);
void net_ipv6_tick(NetIpv6 *net, u64 now);
u64 net_ipv6_deadline(const NetIpv6 *net, u64 now);
bool net_ipv6_next_hop(const NetIpv6 *net, const u8 dest[16], u64 now, u8 src[16], u8 hop[16]);
void net_ipv6_probe(NetIpv6 *net, const u8 src[16], const u8 hop[16], u64 now);
bool net_ipv6_control(NetIpv6 *net, const u8 *frame, usize len, u64 now);

#endif
