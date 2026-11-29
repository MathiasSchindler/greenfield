#include "sky.h"
#include "memory.h"

enum { SKY_RADIUS = 14, SKY_MASK_WORDS = (BUILD_CHUNK_COUNT + 31) / 32,
       WIDTH = 16 + 2 * SKY_RADIUS + 2, PLANE = WIDTH * WIDTH,
       CELLS = PLANE * (BUILD_HEIGHT + 2), BOTTOM = SURFACE_Y - 1, SOLID = 255 };
typedef u8 LightChunk[CHUNK_CELLS];
static LightChunk *published;
static bool initialized[BUILD_CHUNK_COUNT];
static u32 pending[SKY_MASK_WORDS], changed[SKY_MASK_WORDS];
static unsigned char scratch[CELLS];
static unsigned queue[CELLS];

void sky_init(Arena *arena)
{
    published = new_array(arena, LightChunk, BUILD_CHUNK_COUNT);
}

static int chunk_coord(int block)
{
    return (block - (block < 0 ? 15 : 0)) / 16;
}

void sky_dirty(struct block_pos pos)
{
    const int half = BUILD_CHUNKS / 2;
    for (int z = chunk_coord(pos.z - SKY_RADIUS); z <= chunk_coord(pos.z + SKY_RADIUS); ++z)
        for (int x = chunk_coord(pos.x - SKY_RADIUS); x <= chunk_coord(pos.x + SKY_RADIUS); ++x) {
            if (x < -half || x >= half || z < -half || z >= half)
                continue;
            unsigned index = (unsigned)((z + half) * BUILD_CHUNKS + x + half);
            pending[index / 32] |= 1u << (index % 32);
        }
}

int sky_chunk_changed(int x, int z)
{
    const int half = BUILD_CHUNKS / 2;
    if (x < -half || x >= half || z < -half || z >= half)
        return 0;
    unsigned index = (unsigned)((z + half) * BUILD_CHUNKS + x + half);
    return (changed[index / 32] >> (index % 32)) & 1;
}

unsigned sky_at(int x, int y, int z)
{
    if (x >= BUILD_MIN && x <= BUILD_MAX && z >= BUILD_MIN && z <= BUILD_MAX &&
        y >= BOTTOM && y <= BUILD_TOP) {
        unsigned col = (unsigned)(x - BUILD_MIN), row = (unsigned)(z - BUILD_MIN);
        unsigned index = row / 16 * BUILD_CHUNKS + col / 16;
        if (initialized[index])
            return published[index][(y - BOTTOM) * 256 + (row & 15) * 16 + (col & 15)];
    }
    return y >= SURFACE_Y ? 15 : 0;
}

static bool compute_chunk(unsigned index)
{
    int low_x = (int)(index % BUILD_CHUNKS) * 16 + BUILD_MIN - SKY_RADIUS - 1;
    int low_z = (int)(index / BUILD_CHUNKS) * 16 + BUILD_MIN - SKY_RADIUS - 1;
    static const int neighbors[] = { -1, 1, -WIDTH, WIDTH, -PLANE, PLANE };
    volatile unsigned char *fill = scratch;
    for (unsigned i = 0; i < CELLS; ++i)
        fill[i] = SOLID;
    for (int z = 1; z < WIDTH - 1; ++z) {
        for (int x = 1; x < WIDTH - 1; ++x) {
            unsigned sun = 15;
            for (int y = BUILD_TOP; y >= BOTTOM; --y) {
                unsigned i = (unsigned)((y - BOTTOM + 1) * PLANE + z * WIDTH + x);
                if (block_solid((struct block_pos){ low_x + x, y, low_z + z }))
                    sun = 0;
                else
                    scratch[i] = sun;
            }
        }
    }

    // Diffuse light loses one per step, so the 14-block halo covers every source.
    unsigned head = 0, tail = 0;
    for (unsigned i = PLANE; i < CELLS - PLANE; ++i) {
        if (scratch[i])
            continue;
        for (unsigned n = 0; n < sizeof neighbors / sizeof neighbors[0]; ++n) {
            if (scratch[i + neighbors[n]] == 15) {
                scratch[i] = 14;
                queue[tail++] = i;
                break;
            }
        }
    }
    while (head < tail) {
        unsigned i = queue[head++];
        if (scratch[i] == 1)
            break;
        for (unsigned n = 0; n < sizeof neighbors / sizeof neighbors[0]; ++n) {
            unsigned adjacent = i + neighbors[n];
            if (!scratch[adjacent]) {
                scratch[adjacent] = scratch[i] - 1;
                queue[tail++] = adjacent;
            }
        }
    }
    bool different = false;
    for (unsigned i = 0; i < CHUNK_CELLS; ++i) {
        unsigned z = ((i >> 4) & 15) + SKY_RADIUS + 1;
        unsigned x = (i & 15) + SKY_RADIUS + 1;
        unsigned value = scratch[(i / 256 + 1) * PLANE + z * WIDTH + x];
        if (value == SOLID)
            value = 0;
        unsigned previous = initialized[index] ? published[index][i] : i < 256 ? 0 : 15;
        different |= value != previous;
        published[index][i] = value;
    }
    initialized[index] = true;
    return different;
}

bool sky_service(void)
{
    bool updated = false;
    for (unsigned word = 0; word < SKY_MASK_WORDS; ++word) {
        u32 dirty = pending[word];
        pending[word] = changed[word] = 0;
        while (dirty) {
            unsigned bit = (unsigned)__builtin_ctz(dirty);
            dirty &= dirty - 1;
            if (compute_chunk(word * 32 + bit)) {
                changed[word] |= 1u << bit;
                updated = true;
            }
        }
    }
    return updated;
}
