#ifndef GREENFIELD_KERNEL_PORT_H
#define GREENFIELD_KERNEL_PORT_H

#include "base.h"

typedef unsigned short u16;

#define PORT_IO(bits, type, suffix) \
static inline void out##bits(u16 port, type value) { \
    __asm__ volatile("out" suffix " %0, %1" :: "a"(value), "Nd"(port) : "memory"); \
} \
static inline type in##bits(u16 port) { \
    type value; \
    __asm__ volatile("in" suffix " %1, %0" : "=a"(value) : "Nd"(port) : "memory"); \
    return value; \
}

PORT_IO(8, u8, "b")
PORT_IO(16, u16, "w")
PORT_IO(32, u32, "l")
#undef PORT_IO

#endif
