#ifndef GREENFIELD_GUEST_IO_H
#define GREENFIELD_GUEST_IO_H

#include "io.h"
#include "tcp_greenfield.h"

Io *io_create_with_tcp(Arena *arena, u32 depth, TcpLoop *loop);
i64 io_listen_shared(Io *io, u16 port, u32 cpu_mask);

#endif
