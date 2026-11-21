#ifndef GREENFIELD_LINKER_SHA256_H
#define GREENFIELD_LINKER_SHA256_H
#include "../shared/base.h"
void sha256(const u8 *data, usize size, u8 out[32]);
#endif
