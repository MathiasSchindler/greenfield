#include "blocks.h"
#include "memory.h"

typedef u8 BlockChunk[CHUNK_CELLS];
static BlockChunk *world;
static unsigned short edits_per_chunk[BUILD_CHUNK_COUNT];
static const struct { unsigned short item, state; } registry[BLOCK_LIMIT] = {
    [STONE] = {1, 1}, [DIRT] = {55, 10}, [COBBLESTONE] = {62, 14},
    [BRICKS] = {376, 3832}, [OAK_PLANKS] = {63, 15}, [STONE_BRICKS] = {449, 9488},
    [WHITE_WOOL] = {250, 2409}, [RED_WOOL] = {264, 2423}, [DEEPSLATE_BRICKS] = {455, 35009},
    [SPRUCE] = {64, 16}, [BIRCH] = {65, 17}, [JUNGLE] = {66, 18}, [ACACIA] = {67, 19},
    [DARK_OAK] = {69, 21}, [MANGROVE] = {71, 26}, [CHERRY] = {68, 20}, [BAMBOO] = {73, 28},
    [PALE_OAK] = {70, 25}, [GRANITE] = {2, 2}, [POLISHED_GRANITE] = {3, 3},
    [DIORITE] = {4, 4}, [ANDESITE] = {6, 6}, [COBBLED_DEEPSLATE] = {9, 33776},
    [GLASS] = {231, 661}, [TINTED_GLASS] = {232, 30518}, [BLACK_CONCRETE] = {704, 17026},
    [WHITE_CONCRETE] = {689, 17011}, [RED_CONCRETE] = {703, 17025}, [BLUE_CONCRETE] = {700, 17022},
    [GREEN_CONCRETE] = {702, 17024}, [YELLOW_CONCRETE] = {693, 17015},
    [BLACK_WOOL] = {265, 2424}, [BLUE_WOOL] = {261, 2420}, [GREEN_WOOL] = {263, 2422},
    [YELLOW_WOOL] = {254, 2413}, [OAK_FENCE] = {417, 8666},
    [OAK_SLAB] = {341, 15180}, [STONE_SLAB] = {355, 15252},
    [OAK_STAIRS] = {515, 5474}, [STONE_STAIRS] = {494, 10503}, [OAK_DOOR] = {889, 7254},
    [SPRUCE_FENCE] = {418, 15682}, [SPRUCE_SLAB] = {342, 15186},
    [SPRUCE_STAIRS] = {516, 11481}, [SPRUCE_DOOR] = {890, 15982},
    [OAK_TRAPDOOR] = {911, 8799}, [OAK_GATE] = {932, 10387},
#define STANDARD(name, item, state, transparent) [STD_##name] = {item, state},
#define ITEM_LIMIT(count)
#include "palette.inc"
#undef ITEM_LIMIT
#undef STANDARD
};
_Static_assert(BLOCK_LIMIT < 255, "Saved block IDs must fit in one byte");
_Static_assert(PART_LIMIT == STANDARD_START + 1, "Do not move generated block IDs in world saves");

#define STANDARD(name, item, state, transparent) [STD_##name - STANDARD_START - 1] = transparent,
#define ITEM_LIMIT(count)
static const unsigned char transparent_standard[] = {
#include "palette.inc"
};
#undef ITEM_LIMIT
#undef STANDARD

int item_valid(unsigned item)
{
#define STANDARD(name, item, state, transparent)
#define ITEM_LIMIT(count) return item < count;
#include "palette.inc"
#undef ITEM_LIMIT
#undef STANDARD
}

struct block_pos block_neighbor(struct block_pos pos, unsigned face)
{
    static const struct block_pos offsets[] = {
        {0, -1, 0}, {0, 1, 0}, {0, 0, -1}, {0, 0, 1}, {-1, 0, 0}, {1, 0, 0}
    };
    return (struct block_pos){pos.x + offsets[face].x, pos.y + offsets[face].y, pos.z + offsets[face].z};
}

static unsigned slab_base(unsigned block)
{
    if (block >= OAK_SLAB && block < OAK_STAIRS)
        return block < STONE_SLAB ? OAK_SLAB : STONE_SLAB;
    return block >= SPRUCE_SLAB && block < SPRUCE_STAIRS ? SPRUCE_SLAB : AIR;
}

static unsigned stair_base(unsigned block)
{
    if (block >= OAK_STAIRS && block < OAK_DOOR)
        return block < STONE_STAIRS ? OAK_STAIRS : STONE_STAIRS;
    return block >= SPRUCE_STAIRS && block < SPRUCE_DOOR ? SPRUCE_STAIRS : AIR;
}

static int fence(unsigned block)
{
    return block == OAK_FENCE || block == SPRUCE_FENCE;
}

int block_full(unsigned block)
{
    unsigned slab = slab_base(block);
    return (block != AIR && block < OAK_FENCE) ||
           (block >= PART_LIMIT && block < BLOCK_LIMIT) || (slab && block == slab + 2);
}

static int transparent(unsigned block)
{
    return block == GLASS || (block >= PART_LIMIT && block < BLOCK_LIMIT &&
                             transparent_standard[block - STANDARD_START - 1]);
}

int block_has_neighbors(unsigned block)
{
    return fence(block) || stair_base(block);
}

unsigned block_door_base(unsigned block)
{
    if (block >= OAK_DOOR && block < LEGACY_BLOCK_LIMIT)
        return OAK_DOOR;
    return block >= SPRUCE_DOOR && block < OAK_TRAPDOOR ? SPRUCE_DOOR : AIR;
}

unsigned block_toggle(unsigned block)
{
    unsigned door = block_door_base(block);
    if (door)
        return door + ((block - door) ^ 2);
    if (block >= OAK_TRAPDOOR && block < OAK_GATE)
        return OAK_TRAPDOOR + ((block - OAK_TRAPDOOR) ^ 2);
    if (block >= OAK_GATE && block < PART_LIMIT)
        return OAK_GATE + ((block - OAK_GATE) ^ 1);
    return AIR;
}

unsigned block_placement(unsigned block, unsigned facing, int top)
{
    if (slab_base(block))
        return block + top;
    if (stair_base(block))
        return block + 2 * facing + top;
    if (block_door_base(block))
        return block + 4 * facing;
    if (block == OAK_TRAPDOOR)
        return block + 4 * facing + top;
    if (block == OAK_GATE)
        return block + 2 * facing;
    return block;
}

unsigned block_slab_merge(unsigned clicked, unsigned block, unsigned face, int upper_hit)
{
    if (!slab_base(block))
        return AIR;
    if ((clicked == block && (face == 1 || (face >= 2 && upper_hit))) ||
        (clicked == block + 1 && (face == 0 || (face >= 2 && !upper_hit))))
        return block + 2;
    return AIR;
}

unsigned block_slab_fill(unsigned clicked, unsigned item)
{
    return slab_base(item) && (clicked == item || clicked == item + 1) ? item + 2 : AIR;
}

static int same_stair(unsigned block, unsigned direction, unsigned top)
{
    unsigned base = stair_base(block);
    return base && block - base == 2 * direction + top;
}

static unsigned stair_shape(struct block_pos pos, unsigned direction, unsigned top)
{
    static const unsigned left[] = {2, 3, 1, 0};
    for (unsigned behind = 0; behind < 2; ++behind) {
        unsigned neighbor = block_at(block_neighbor(pos, 2 + (direction ^ behind)));
        unsigned base = stair_base(neighbor);
        if (!base)
            continue;
        unsigned variant = neighbor - base;
        unsigned other = variant / 2;
        if ((variant & 1) != top || (other < 2) == (direction < 2))
            continue;
        if (same_stair(block_at(block_neighbor(pos, 2 + (other ^ (behind ^ 1)))), direction, top))
            continue;
        return (behind ? 1 : 3) + (other != left[direction]);
    }
    return 0;
}

unsigned block_wire_at(struct block_pos pos)
{
    unsigned block = block_at(pos);
    if (fence(block)) {
        unsigned state = registry[block].state;
        static const unsigned weights[] = {8, 4, 1, 16};
        for (unsigned i = 0; i < 4; ++i) {
            unsigned neighbor = block_at(block_neighbor(pos, i + 2));
            int gate = neighbor >= OAK_GATE && neighbor < PART_LIMIT;
            if (fence(neighbor) || (gate && ((neighbor - OAK_GATE) / 4 != (i / 2))) ||
                (block_full(neighbor) && !transparent(neighbor) && neighbor != TINTED_GLASS))
                state -= weights[i];
        }
        return state;
    }
    unsigned base = slab_base(block);
    if (base) {
        return registry[base].state + (block == base + 2 ? 2 : 0) - (block == base + 1 ? 2 : 0);
    }
    base = stair_base(block);
    if (base) {
        unsigned direction = (block - base) / 2, top = (block - base) & 1;
        return registry[base].state + 20 * direction - 10 * top + 2 * stair_shape(pos, direction, top);
    }
    base = block_door_base(block);
    if (base) {
        unsigned variant = block - base;
        return registry[base].state + 16 * (variant / 4) - 8 * (variant & 1) - 2 * ((variant >> 1) & 1);
    }
    if (block >= OAK_TRAPDOOR && block < OAK_GATE) {
        unsigned variant = block - OAK_TRAPDOOR;
        return registry[OAK_TRAPDOOR].state + 16 * (variant / 4) - 8 * (variant & 1) - 4 * (variant >> 1 & 1);
    }
    if (block >= OAK_GATE && block < PART_LIMIT) {
        unsigned variant = block - OAK_GATE;
        return registry[OAK_GATE].state + 8 * (variant / 2) - 2 * (variant & 1);
    }
    return registry[block].state;
}

unsigned block_item(unsigned block)
{
    return block < sizeof registry / sizeof registry[0] ? registry[block].item : 0;
}

unsigned block_from_item(unsigned item)
{
    for (unsigned i = 1; i < sizeof registry / sizeof registry[0]; ++i)
        if (item && registry[i].item == item)
            return i;
    return AIR;
}

int block_editable(struct block_pos pos)
{
    return pos.x >= BUILD_MIN && pos.x <= BUILD_MAX && pos.z >= BUILD_MIN && pos.z <= BUILD_MAX &&
           pos.y >= SURFACE_Y - 1 && pos.y <= BUILD_TOP;
}

static unsigned index_of(struct block_pos pos)
{
    return (unsigned)((pos.y - SURFACE_Y + 1) * 256 + ((pos.z - BUILD_MIN) & 15) * 16 +
                      ((pos.x - BUILD_MIN) & 15));
}

static unsigned chunk_of(struct block_pos pos)
{
    return (unsigned)((pos.z - BUILD_MIN) / 16 * BUILD_CHUNKS + (pos.x - BUILD_MIN) / 16);
}

static unsigned base_state(int y)
{
    return y >= SURFACE_Y - 16 && y < SURFACE_Y ? STONE : AIR;
}

void blocks_init(Arena *arena)
{
    world = new_array(arena, BlockChunk, BUILD_CHUNK_COUNT);
}

unsigned block_at(struct block_pos pos)
{
    unsigned change = world && block_editable(pos) ? world[chunk_of(pos)][index_of(pos)] : 0;
    return change ? change - 1 : base_state(pos.y);
}

int block_chunk_modified(int x, int z)
{
    int half = BUILD_CHUNKS / 2;
    return x >= -half && x < half && z >= -half && z < half &&
           edits_per_chunk[(z + half) * BUILD_CHUNKS + x + half] != 0;
}

int block_solid(struct block_pos pos)
{
    unsigned block = block_at(pos);
    return block_full(block) && !transparent(block);
}

static int valid_state(unsigned state)
{
    return state == AIR || block_item(state) ||
           (state >= OAK_SLAB && state < LEGACY_BLOCK_LIMIT) ||
           (state >= SPRUCE_SLAB && state < PART_LIMIT);
}

int blocks_prepare(struct block_transaction *tx, const struct block_change *edits, unsigned count)
{
    if (!count || count > 2 || !block_editable(edits[0].pos))
        goto invalid;
    tx->chunk = chunk_of(edits[0].pos);
    tx->count = count;
    for (unsigned i = 0; i < count; ++i) {
        if (!block_editable(edits[i].pos) || !valid_state(edits[i].state) ||
            tx->chunk != chunk_of(edits[i].pos))
            goto invalid;
        tx->ids[i] = index_of(edits[i].pos);
        if (i && tx->ids[0] == tx->ids[i])
            goto invalid;
        tx->values[i] = edits[i].state == base_state(edits[i].pos.y) ? 0 : edits[i].state + 1;
    }
    return 1;
invalid:
    warn("minecraft: invalid block edit transaction");
    return 0;
}

void blocks_commit(const struct block_transaction *tx)
{
    unsigned char *cells = world[tx->chunk];
    for (unsigned i = 0; i < tx->count; ++i) {
        unsigned id = tx->ids[i];
        edits_per_chunk[tx->chunk] += (tx->values[i] != 0) - (cells[id] != 0);
        cells[id] = tx->values[i];
    }
}
