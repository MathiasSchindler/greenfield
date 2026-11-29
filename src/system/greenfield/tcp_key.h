#ifndef GREENFIELD_TCP_KEY_H
#define GREENFIELD_TCP_KEY_H

#include "base.h"

u64 tcp_siphash(const u8 key[16], const u8 *bytes, usize len);

#endif
