#ifndef GREENFIELD_EMU_X86_CRYPTO_H
#define GREENFIELD_EMU_X86_CRYPTO_H

#include "base.h"

bool x86_crypto_vector(u8 map, u8 op, u8 imm, bool prefix66,
                       u8 dest[16], const u8 source[16], const u8 xmm0[16]);

#endif
