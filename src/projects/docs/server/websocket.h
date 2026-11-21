#ifndef GREENFIELD_DOC_WEBSOCKET_H
#define GREENFIELD_DOC_WEBSOCKET_H
#include "base.h"

bool ws_accept(const u8 *key, u32 len, char out[29]);
u32 ws_header(u8 *out, u32 kind, u32 len);

#endif
