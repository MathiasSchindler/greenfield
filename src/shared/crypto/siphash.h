#ifndef GREENFIELD_SIPHASH_H
#define GREENFIELD_SIPHASH_H

#include "base.h"

u64 siphash24(const u8 key[16], const u8 *bytes, usize len);

#endif
