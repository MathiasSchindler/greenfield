#ifndef MC_SKY_H
#define MC_SKY_H

#include "blocks.h"

enum { SKY_BYTES = 2048 };
void sky_init(Arena *arena);
void sky_dirty(struct block_pos pos);
bool sky_service(void);
unsigned sky_at(int x, int y, int z);
int sky_chunk_changed(int x, int z);

#endif
