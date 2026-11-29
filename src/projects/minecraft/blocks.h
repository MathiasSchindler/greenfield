#ifndef MC_BLOCKS_H
#define MC_BLOCKS_H

#include "base.h"

enum {
    AIR = 0, STONE = 1, DIRT = 10, COBBLESTONE = 14,
    BRICKS = 15, OAK_PLANKS, STONE_BRICKS, WHITE_WOOL, RED_WOOL, DEEPSLATE_BRICKS,
    SPRUCE, BIRCH, JUNGLE, ACACIA, DARK_OAK, MANGROVE, CHERRY, BAMBOO, PALE_OAK,
    GRANITE, POLISHED_GRANITE, DIORITE, ANDESITE, COBBLED_DEEPSLATE, GLASS, TINTED_GLASS,
    BLACK_CONCRETE, WHITE_CONCRETE, RED_CONCRETE, BLUE_CONCRETE, GREEN_CONCRETE, YELLOW_CONCRETE,
    BLACK_WOOL, BLUE_WOOL, GREEN_WOOL, YELLOW_WOOL,
    OAK_FENCE, OAK_SLAB, STONE_SLAB = OAK_SLAB + 3,
    OAK_STAIRS = STONE_SLAB + 3, STONE_STAIRS = OAK_STAIRS + 8,
    OAK_DOOR = STONE_STAIRS + 8, LEGACY_BLOCK_LIMIT = OAK_DOOR + 16,
    SPRUCE_FENCE = LEGACY_BLOCK_LIMIT, SPRUCE_SLAB, SPRUCE_STAIRS = SPRUCE_SLAB + 3,
    SPRUCE_DOOR = SPRUCE_STAIRS + 8, OAK_TRAPDOOR = SPRUCE_DOOR + 16,
    OAK_GATE = OAK_TRAPDOOR + 16, PART_LIMIT = OAK_GATE + 8,
#define STANDARD(name, item, state, transparent) STD_##name,
#define ITEM_LIMIT(count)
    STANDARD_START = 137,
#include "palette.inc"
#undef ITEM_LIMIT
#undef STANDARD
    BLOCK_LIMIT,
    SURFACE_Y = 64, WORLD_EDGE = 128, BUILD_MIN = -WORLD_EDGE, BUILD_MAX = WORLD_EDGE - 1,
    BUILD_TOP = 79, BUILD_HEIGHT = BUILD_TOP - SURFACE_Y + 2,
    BUILD_CHUNKS = WORLD_EDGE / 8, CHUNK_CELLS = 256 * BUILD_HEIGHT,
    BUILD_CHUNK_COUNT = BUILD_CHUNKS * BUILD_CHUNKS
};

struct block_pos { int x, y, z; };
struct block_change { struct block_pos pos; unsigned state; };
struct block_transaction {
    unsigned chunk, count, ids[2], values[2];
};

void blocks_init(Arena *arena);
int block_editable(struct block_pos pos);
unsigned block_at(struct block_pos pos);
int blocks_prepare(struct block_transaction *tx, const struct block_change *edits, unsigned count);
void blocks_commit(const struct block_transaction *tx);
unsigned block_wire_at(struct block_pos pos);
unsigned block_item(unsigned block);
unsigned block_from_item(unsigned item);
int item_valid(unsigned item);
int block_full(unsigned block);
int block_has_neighbors(unsigned block);
unsigned block_door_base(unsigned block);
unsigned block_toggle(unsigned block);
unsigned block_placement(unsigned item_block, unsigned facing, int top);
unsigned block_slab_merge(unsigned clicked, unsigned item_block, unsigned face, int top);
unsigned block_slab_fill(unsigned clicked, unsigned item);
struct block_pos block_neighbor(struct block_pos pos, unsigned face);
int block_chunk_modified(int x, int z);
int block_solid(struct block_pos pos);

#endif
