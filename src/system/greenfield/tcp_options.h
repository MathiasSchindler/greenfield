#ifndef GREENFIELD_TCP_OPTIONS_H
#define GREENFIELD_TCP_OPTIONS_H

#include "base.h"

enum { TCP_SACK_BLOCKS = 4, TCP_NO_SCALE = 15 };
typedef struct TcpRange { u32 left, right; } TcpRange;
typedef struct TcpOptions {
    TcpRange blocks[TCP_SACK_BLOCKS];
    u32 timestamp, echo;
    u16 mss;
    u8 scale, count;
    bool timestamps, sack;
} TcpOptions;

bool tcp_options_parse(const u8 *p, usize len, TcpOptions *options);

#endif
