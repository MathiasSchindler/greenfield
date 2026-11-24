#ifndef GREENFIELD_KERNEL_FRAMEBUFFER_H
#define GREENFIELD_KERNEL_FRAMEBUFFER_H

#include "base.h"

enum { CELL_W = 8, CELL_H = 12 };

void framebuffer_init(volatile u32 *pixels, u32 width, u32 height, u32 pitch);
void framebuffer_rebind(volatile u32 *pixels);
void framebuffer_shadow(u8 *storage);
void framebuffer_clear(void);
void framebuffer_byte(u8 byte);

#endif
