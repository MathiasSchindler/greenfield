#include "world.h"
#include "memory.h"
#include "protocol.h"
#include "sky.h"

enum {
    LOGIN_DISCONNECT = 0, LOGIN_FINISHED = 2,
    CONFIG_DISCONNECT = 2, CONFIG_FINISH = 3, CONFIG_REGISTRY = 7, CONFIG_FEATURES = 13,
    CONFIG_TAGS = 14, CONFIG_PACKS = 15,
    PLAY_ADD_ENTITY = 1, PLAY_ENTITY_POSITION = 35, PLAY_HEAD_YAW = 85,
    PLAY_INFO_UPDATE = 71, PLAY_INFO_REMOVE = 70, PLAY_REMOVE_ENTITIES = 78,
    PLAY_BLOCK_ACK = 4, PLAY_BLOCK_UPDATE = 8, PLAY_FORGET_CHUNK = 38,
    PLAY_ABILITIES = 65, PLAY_INVENTORY_SLOT = 110,
    PLAY_CHUNK_BATCH_FINISH = 11, PLAY_CHUNK_BATCH_START = 12, PLAY_EVENT = 39,
    PLAY_BORDER = 44, PLAY_KEEP_ALIVE = 45, PLAY_CHUNK = 46, PLAY_LIGHT = 49, PLAY_LOGIN = 50,
    PLAY_POSITION = 73, PLAY_CHUNK_CENTER = 96,
    MOVE_POSITION = 30, MOVE_POSITION_ROTATION = 31, MOVE_ROTATION = 32, MOVE_STATUS = 33,
    PLAYER_ENTITY_TYPE = 159
};
enum {
    CHUNK_RADIUS = 2, WORLD_BOTTOM = -64, WORLD_HEIGHT = 384,
    SECTIONS = WORLD_HEIGHT / 16, FLOOR_SECTION = (SURFACE_Y - WORLD_BOTTOM) / 16 - 1,
    FIRST_SKY_SECTION = FLOOR_SECTION + 2, SKY_SECTIONS = SECTIONS + 2 - FIRST_SKY_SECTION,
    HEIGHTMAP_LONGS = (256 + 6) / 7, SECTION_EXTRA = 8192,
    CHUNK_WIDTH = 2 * CHUNK_RADIUS + 1, CHUNK_COUNT = CHUNK_WIDTH * CHUNK_WIDTH,
    CHUNK_MIN = -WORLD_EDGE / 16, CHUNK_MAX = WORLD_EDGE / 16 - 1
};

static const char overworld[] = "minecraft:overworld";
static const unsigned char initial_hotbar[] = { STONE, DIRT, COBBLESTONE };

static void bytes(unsigned char **out, const unsigned char *data, unsigned size)
{
    for (unsigned i = 0; i < size; ++i)
        *(*out)++ = data[i];
}

static void var(unsigned char **out, unsigned value)
{
    *out += put_varint(*out, value);
}

static void be(unsigned char **out, unsigned long value, unsigned width)
{
    while (width)
        *(*out)++ = value >> (8 * --width);
}

static void double_be(unsigned char **out, double value)
{
    union { double value; unsigned long bits; } encoding = { .value = value };
    be(out, encoding.bits, 8);
}

static void float_be(unsigned char **out, float value)
{
    union { float value; unsigned bits; } encoding = { .value = value };
    be(out, encoding.bits, 4);
}

static unsigned long from_be(const unsigned char **in, unsigned width)
{
    unsigned long value = 0;
    while (width--)
        value = (value << 8) | *(*in)++;
    return value;
}

static double take_double(const unsigned char **in)
{
    union { double value; unsigned long bits; } encoding = { .bits = from_be(in, 8) };
    return encoding.value;
}

static float take_float(const unsigned char **in)
{
    union { float value; unsigned bits; } encoding = { .bits = (unsigned)from_be(in, 4) };
    return encoding.value;
}

static void string_n(unsigned char **out, const char *text, unsigned size)
{
    var(out, size);
    bytes(out, (const unsigned char *)text, size);
}

static void string(unsigned char **out, const char *text)
{
    unsigned size = 0;
    while (text[size])
        ++size;
    string_n(out, text, size);
}

static void vanilla_id(unsigned char **out, const char *name, unsigned size)
{
    static const char prefix[] = "minecraft:";
    var(out, sizeof prefix - 1 + size);
    bytes(out, (const unsigned char *)prefix, sizeof prefix - 1);
    bytes(out, (const unsigned char *)name, size);
}

static int take_string(const unsigned char **cursor, const unsigned char *end,
                       const unsigned char **text, unsigned *size)
{
    if (!take_varint(cursor, end, size) || *size > (unsigned)(end - *cursor))
        return 0;
    *text = *cursor;
    *cursor += *size;
    return 1;
}

static int matches(const unsigned char *data, unsigned size, const char *text)
{
    unsigned i = 0;
    while (i < size && text[i] && data[i] == (unsigned char)text[i])
        ++i;
    return i == size && text[i] == '\0';
}

long world_login_disconnect(struct connection *conn, const char *reason)
{
    unsigned char data[160], *out = data;
    string(&out, reason);
    return send_packet(conn, LOGIN_DISCONNECT, data, (unsigned)(out - data));
}

long world_config_disconnect(struct connection *conn)
{
    static const char reason[] = "This test world needs the vanilla Minecraft Java Edition 26.3 core pack.";
    unsigned char data[sizeof reason + 2], *out = data;
    *out++ = 8; // Network NBT string, without a root name.
    be(&out, sizeof reason - 1, 2);
    bytes(&out, (const unsigned char *)reason, sizeof reason - 1);
    return send_packet(conn, CONFIG_DISCONNECT, data, (unsigned)(out - data));
}

static void identifier_list(unsigned char **out, const char *entries)
{
    unsigned count = *entries != '\0';
    for (const char *entry = entries; *entry; ++entry)
        count += *entry == ' ';
    var(out, count);
    const char *end;
    for (const char *entry = entries; *entry; entry = *end ? end + 1 : end) {
        end = entry;
        while (*end && *end != ' ')
            ++end;
        vanilla_id(out, entry, (unsigned)(end - entry));
        *(*out)++ = 0;
    }
}

static long send_registries(struct connection *conn)
{
    static const struct { const char *name, *entries; } registries[] = {
        { "worldgen/biome", "plains" },
        { "dimension_type", "overworld" },
        { "world_clock", "overworld" },
        { "timeline", "day early_game moon" },
        { "chat_type", "chat" },
        { "damage_type",
          "arrow bad_respawn_point cactus campfire cramming dragon_breath drown dry_out ender_pearl "
          "explosion fall falling_anvil falling_block falling_stalactite fireball fireworks "
          "fly_into_wall freeze generic generic_kill hot_floor in_fire in_wall indirect_magic lava "
          "lightning_bolt mace_smash magic mob_attack mob_attack_no_aggro mob_projectile on_fire "
          "out_of_world outside_border player_attack player_explosion sonic_boom spear spit "
          "stalagmite starve sting sulfur_cube_hot sweet_berry_bush thorns thrown trident "
          "unattributed_fireball wind_charge wither wither_skull" },
        { "test_environment", "default" },
        { "trim_material", "amethyst copper diamond emerald gold iron lapis netherite quartz redstone resin" },
        { "trim_pattern", "bolt coast dune eye flow host raiser rib sentry shaper silence snout spire "
                          "tide vex ward wayfinder wild" },
        { "jukebox_song", "11 13 5 blocks bounce cat chirp creator creator_music_box far lava_chicken "
                          "mall mellohi otherside pigstep precipice relic stal strad tears wait ward" },
        { "instrument", "admire_goat_horn call_goat_horn dream_goat_horn feel_goat_horn ponder_goat_horn "
                        "seek_goat_horn sing_goat_horn yearn_goat_horn" },
        { "block_transformer", "axe hoe shovel" },
        { "decorated_pot_pattern", "angler archer arms_up blade brewer burn danger explorer flow friend "
                                  "guster heart heartbreak howl miner mourner plenty prize scrape "
                                  "sheaf shelter skull snort" },
        { "cat_variant", "tabby" },
        { "cat_sound_variant", "classic" },
        { "chicken_variant", "cold temperate warm" },
        { "chicken_sound_variant", "classic" },
        { "cow_variant", "temperate" },
        { "cow_sound_variant", "classic" },
        { "frog_variant", "temperate" },
        { "painting_variant", "kebab" },
        { "pig_variant", "temperate" },
        { "pig_sound_variant", "classic" },
        { "wolf_variant", "pale" },
        { "wolf_sound_variant", "classic" },
        { "zombie_nautilus_variant", "temperate" }
    };
    unsigned char data[2048], *out;
    for (unsigned i = 0; i < sizeof registries / sizeof registries[0]; ++i) {
        out = data;
        const char *name = registries[i].name;
        unsigned size = 0;
        while (name[size])
            ++size;
        vanilla_id(&out, name, size);
        identifier_list(&out, registries[i].entries); // Zero means read each entry from the core pack.
        long result = send_packet(conn, CONFIG_REGISTRY, data, (unsigned)(out - data));
        if (result != COMPLETE)
            return result;
    }

    static const struct { const char *registry, *tags; } empty_tags[] = {
        { "minecraft:block",
          "infiniburn_overworld incorrect_for_copper_tool incorrect_for_diamond_tool "
          "incorrect_for_gold_tool incorrect_for_iron_tool incorrect_for_netherite_tool "
          "incorrect_for_stone_tool incorrect_for_wooden_tool mineable/axe mineable/hoe "
          "mineable/pickaxe mineable/shovel sword_efficient sword_instantly_mines "
          "air turns_into_dirt_path turns_into_farmland" },
        { "minecraft:damage_type", "bypasses_shield is_explosion is_fire" },
        { "minecraft:item",
          "copper_tool_materials diamond_tool_materials gold_tool_materials iron_tool_materials "
          "netherite_tool_materials stone_tool_materials wooden_tool_materials" },
        { "minecraft:entity_type", "can_wear_horse_armor can_wear_nautilus_armor" },
        { "minecraft:banner_pattern",
          "pattern_item/bordure_indented pattern_item/creeper pattern_item/field_masoned "
          "pattern_item/flow pattern_item/flower pattern_item/globe pattern_item/guster "
          "pattern_item/mojang pattern_item/piglin pattern_item/skull" }
    };
    out = data;
    var(&out, 1 + sizeof empty_tags / sizeof empty_tags[0]);
    // The vanilla client resolves these tags while initializing unused items.
    for (unsigned i = 0; i < sizeof empty_tags / sizeof empty_tags[0]; ++i) {
        string(&out, empty_tags[i].registry);
        identifier_list(&out, empty_tags[i].tags);
    }
    string(&out, "minecraft:timeline");
    var(&out, 1);
    string(&out, "minecraft:in_overworld");
    var(&out, 3);
    var(&out, 0);
    var(&out, 1);
    var(&out, 2);
    return send_packet(conn, CONFIG_TAGS, data, (unsigned)(out - data));
}

int world_has_core_pack(const unsigned char *data, unsigned size)
{
    const unsigned char *cursor = data, *end = data + size, *text;
    unsigned count, length;
    if (!take_varint(&cursor, end, &count))
        return -1;
    if (!count && cursor == end)
        return 0;
    if (count != 1 ||
        !take_string(&cursor, end, &text, &length) || !matches(text, length, "minecraft") ||
        !take_string(&cursor, end, &text, &length) || !matches(text, length, "core") ||
        !take_string(&cursor, end, &text, &length) || !matches(text, length, "26.3") ||
        cursor != end)
        return -1;
    return 1;
}

long world_offer_packs(struct connection *conn)
{
    unsigned char data[64], *out = data;
    var(&out, 1);
    string(&out, "minecraft:vanilla");
    long result = send_packet(conn, CONFIG_FEATURES, data, (unsigned)(out - data));
    if (result != COMPLETE)
        return result;
    out = data;
    var(&out, 1);
    string(&out, "minecraft");
    string(&out, "core");
    string(&out, "26.3");
    return send_packet(conn, CONFIG_PACKS, data, (unsigned)(out - data));
}

long world_config_finish(struct connection *conn)
{
    long result = send_registries(conn);
    return result == COMPLETE ? send_packet(conn, CONFIG_FINISH, 0, 0) : result;
}

static void bitset(unsigned char **out, unsigned long mask)
{
    unsigned size = 0;
    for (unsigned long remaining = mask; remaining; remaining >>= 8)
        ++size;
    var(out, size);
    for (unsigned i = 0; i < size; ++i)
        *(*out)++ = mask >> (i * 8);
}

static void section(unsigned char **out, int chunk_x, int chunk_z, int index, int editable)
{
    unsigned state = index == FLOOR_SECTION ? 1 : 0;
    unsigned count = state ? 4096 : 0;
    unsigned short cells[4096];
    int mixed = 0;
    if (editable && (index == FLOOR_SECTION || index == FLOOR_SECTION + 1)) {
        count = 0;
        int bottom = WORLD_BOTTOM + 16 * index;
        for (unsigned i = 0; i < 4096; ++i) {
            unsigned block = block_wire_at((struct block_pos){
                chunk_x * 16 + (int)(i & 15), bottom + (int)(i >> 8),
                chunk_z * 16 + (int)((i >> 4) & 15)
            });
            cells[i] = block;
            count += block != AIR;
            mixed |= block != state;
        }
    }

    be(out, count, 2);
    be(out, 0, 2);
    if (mixed) {
        static unsigned short table[512];
        unsigned short palette[256], buckets[256];
        palette[0] = 0;
        palette[1] = 1;
        palette[2] = 10;
        palette[3] = 14;
        unsigned palette_size = 4, bits = 4;
        for (unsigned i = 0; i < palette_size; ++i) {
            buckets[i] = palette[i];
            table[buckets[i]] = i + 1;
        }
        for (unsigned i = 0; i < 4096; ++i) {
            unsigned hash = cells[i] & 511;
            while (table[hash] && palette[table[hash] - 1] != cells[i])
                hash = (hash + 1) & 511;
            if (!table[hash]) {
                if (palette_size == 256) {
                    for (unsigned j = 0; j < i; ++j)
                        cells[j] = palette[cells[j]];
                    bits = 16;
                    break;
                }
                palette[palette_size] = cells[i];
                buckets[palette_size++] = hash;
                table[hash] = palette_size;
            }
            cells[i] = table[hash] - 1;
        }
        if (bits != 16)
            while (palette_size > (1u << bits))
                ++bits;
        *(*out)++ = bits;
        if (bits != 16)
            var(out, palette_size);
        for (unsigned i = 0; i < palette_size; ++i) {
            if (bits != 16)
                var(out, palette[i]);
            table[buckets[i]] = 0;
        }
        unsigned per_long = 64 / bits;
        for (unsigned i = 0; i < 4096; i += per_long) {
            unsigned long packed = 0;
            for (unsigned j = 0; j < per_long && i + j < 4096; ++j)
                packed |= (unsigned long)cells[i + j] << (bits * j);
            be(out, packed, 8);
        }
    } else {
        var(out, 0);
        var(out, state);
    }
    var(out, 0);
    var(out, 0);
}

static void chunk_light(unsigned char **out, int x, int z, int full)
{
    unsigned char arrays[2][SKY_BYTES];
    unsigned long all_sections = (1ul << (SECTIONS + 2)) - 1;
    unsigned long edited_sections = 3ul << (FIRST_SKY_SECTION - 1);
    unsigned long upper = full ? all_sections & ~((1ul << (FIRST_SKY_SECTION + 1)) - 1) : 0;
    unsigned long sky = upper;
    unsigned count = full ? SKY_SECTIONS - 1 : 0;

    for (unsigned section = 0; section < 2; ++section) {
        int bottom = SURFACE_Y - 16 + (int)section * 16;
        unsigned nonzero = 0;
        for (unsigned i = 0; i < SKY_BYTES; ++i) {
            int bx = x * 16 + (int)(2 * (i & 7));
            int y = bottom + (int)(i >> 7);
            int bz = z * 16 + (int)((i >> 3) & 15);
            unsigned pair = sky_at(bx, y, bz) | (sky_at(bx + 1, y, bz) << 4);
            arrays[section][i] = pair;
            nonzero |= pair;
        }
        if (nonzero) {
            sky |= 1ul << (FIRST_SKY_SECTION - 1 + section);
            ++count;
        }
    }

    bitset(out, sky);
    bitset(out, 0);
    bitset(out, (full ? all_sections : edited_sections) & ~sky);
    bitset(out, full ? all_sections : 0);
    var(out, count);
    for (unsigned section = 0; section < 2; ++section) {
        if (sky & (1ul << (FIRST_SKY_SECTION - 1 + section))) {
            var(out, SKY_BYTES);
            bytes(out, arrays[section], SKY_BYTES);
        }
    }
    if (full) {
        for (unsigned i = 1; i < SKY_SECTIONS; ++i) {
            var(out, SKY_BYTES);
            for (unsigned j = 0; j < SKY_BYTES; ++j)
                *(*out)++ = 255;
        }
    }
    var(out, 0);
}

static unsigned build_chunk(unsigned char *data, int x, int z)
{
    unsigned char *out = data + 8;
    unsigned char *coordinates = data;
    be(&coordinates, (unsigned)x, 4);
    be(&coordinates, (unsigned)z, 4);
    int editable = block_chunk_modified(x, z);
    unsigned heights[256];
    for (unsigned i = 0; i < 256; ++i) {
        int top = SURFACE_Y;
        if (editable) {
            struct block_pos pos = { x * 16 + (int)(i & 15), BUILD_TOP, z * 16 + (int)(i >> 4) };
            while (pos.y >= SURFACE_Y - 1 && block_at(pos) == AIR)
                --pos.y;
            top = pos.y + 1;
        }
        heights[i] = (unsigned)(top - WORLD_BOTTOM);
    }
    static const unsigned heightmaps[] = { 1, 4 };
    var(&out, sizeof heightmaps / sizeof heightmaps[0]);
    for (unsigned map = 0; map < sizeof heightmaps / sizeof heightmaps[0]; ++map) {
        var(&out, heightmaps[map]);
        var(&out, HEIGHTMAP_LONGS);
        for (unsigned i = 0; i < HEIGHTMAP_LONGS; ++i) {
            unsigned long packed = 0;
            for (unsigned j = 0; j < 7 && i * 7 + j < 256; ++j)
                packed |= (unsigned long)heights[i * 7 + j] << (j * 9);
            be(&out, packed, 8);
        }
    }
    unsigned char sections[SECTIONS * 8 + 2 * SECTION_EXTRA], *section_out = sections;
    for (int i = 0; i < SECTIONS; ++i)
        section(&section_out, x, z, i, editable);
    unsigned section_size = (unsigned)(section_out - sections);
    var(&out, section_size);
    bytes(&out, sections, section_size);
    var(&out, 0);
    chunk_light(&out, x, z, 1);

    return (unsigned)(out - data);
}

static int chunk_coord(double x)
{
    double scaled = x / 16.0;
    int chunk = (int)scaled;
    return chunk - (scaled < chunk);
}

static int valid_chunk(int x, int z)
{
    return x >= CHUNK_MIN && x <= CHUNK_MAX && z >= CHUNK_MIN && z <= CHUNK_MAX;
}

static unsigned chunk_index(int x, int z)
{
    return (unsigned)((x - CHUNK_MIN) + (z - CHUNK_MIN) * (CHUNK_MAX - CHUNK_MIN + 1));
}

enum { CHUNK_CACHE_SLOTS = 64 };
static struct cached_chunk {
    unsigned size;
    int x, z;
    unsigned char frame[4096];
} *chunk_cache;

void world_init(Arena *arena)
{
    chunk_cache = new_array(arena, struct cached_chunk, CHUNK_CACHE_SLOTS);
}

static struct cached_chunk *cache_slot(int x, int z)
{
    return &chunk_cache[(unsigned)(x + 11 * z) % CHUNK_CACHE_SLOTS];
}

void world_invalidate_block(struct block_pos pos)
{
    int x = chunk_coord(pos.x), z = chunk_coord(pos.z);
    if (valid_chunk(x, z)) {
        struct cached_chunk *entry = cache_slot(x, z);
        if (entry->x == x && entry->z == z)
            entry->size = 0;
    }
}

void world_invalidate_light(void)
{
    for (unsigned i = 0; i < CHUNK_CACHE_SLOTS; ++i) {
        struct cached_chunk *entry = &chunk_cache[i];
        if (entry->size && sky_chunk_changed(entry->x, entry->z))
            entry->size = 0;
    }
}

static long send_chunk(struct connection *conn, int x, int z)
{
    static unsigned char data[1250 + (SKY_SECTIONS + 1) * (SKY_BYTES + 2) + 2 * SECTION_EXTRA];
    struct cached_chunk *entry = cache_slot(x, z);
    if (conn->compression && entry->size && entry->x == x && entry->z == z)
        return send_frame(conn, entry->frame, entry->size);
    unsigned pending = conn->output_end - conn->output_start;
    long result = send_packet(conn, PLAY_CHUNK, data, build_chunk(data, x, z));
    if (result == COMPLETE && conn->compression) {
        unsigned size = conn->output_end - conn->output_start - pending;
        if (size <= sizeof entry->frame) {
            entry->x = x;
            entry->z = z;
            entry->size = size;
            const unsigned char *frame = conn->output + conn->output_end - size;
            for (unsigned i = 0; i < size; ++i)
                entry->frame[i] = frame[i];
        }
    }
    return result;
}

static int chunk_loaded(const struct chunk_view *view, int x, int z)
{
    if (!valid_chunk(x, z))
        return 0;
    unsigned index = chunk_index(x, z);
    return (view->loaded[index / 32] >> (index % 32)) & 1;
}

static void mark_chunk(struct chunk_view *view, int x, int z, int loaded)
{
    unsigned index = chunk_index(x, z);
    unsigned bit = 1u << (index % 32);
    if (loaded)
        view->loaded[index / 32] |= bit;
    else {
        view->loaded[index / 32] &= ~bit;
        view->light_dirty[index / 32] &= ~bit;
    }
}

int world_sees_block(const struct chunk_view *view, struct block_pos pos)
{
    return chunk_loaded(view, chunk_coord(pos.x), chunk_coord(pos.z));
}

void world_reset_view(struct chunk_view *view)
{
    view->active = view->initialized = 0;
    for (unsigned i = 0; i < sizeof view->loaded / sizeof view->loaded[0]; ++i)
        view->loaded[i] = view->light_dirty[i] = 0;
}

void world_mark_light(struct chunk_view *view)
{
    for (int z = CHUNK_MIN; z <= CHUNK_MAX; ++z) {
        for (int x = CHUNK_MIN; x <= CHUNK_MAX; ++x) {
            if (sky_chunk_changed(x, z) && chunk_loaded(view, x, z)) {
                unsigned index = chunk_index(x, z);
                view->light_dirty[index / 32] |= 1u << (index % 32);
            }
        }
    }
}

long world_send_light(struct connection *conn, struct chunk_view *view)
{
    for (unsigned word = 0; word < sizeof view->light_dirty / sizeof view->light_dirty[0]; ++word) {
        while (view->light_dirty[word]) {
            unsigned bit = __builtin_ctz(view->light_dirty[word]);
            unsigned index = word * 32 + bit;
            const int width = CHUNK_MAX - CHUNK_MIN + 1;
            int x = (int)(index % width) + CHUNK_MIN;
            int z = (int)(index / width) + CHUNK_MIN;
            if (conn->output_end - conn->output_start >= OUTPUT_CAPACITY / 2)
                return QUEUE_FULL;
            unsigned char payload[2 * SKY_BYTES + 40], *out = payload;
            var(&out, (unsigned)x);
            var(&out, (unsigned)z);
            chunk_light(&out, x, z, 0);
            long result = send_packet(conn, PLAY_LIGHT, payload, (unsigned)(out - payload));
            if (result != COMPLETE)
                return result;
            view->light_dirty[word] &= ~(1u << bit);
        }
    }
    return COMPLETE;
}

long world_stream(struct connection *conn, struct chunk_view *view, const struct player *player)
{
    if (!view->active) {
        int x = chunk_coord(player->x), z = chunk_coord(player->z);
        if (view->initialized && x == view->x && z == view->z)
            return COMPLETE;
        if (view->initialized) {
            unsigned char center[10], *out = center;
            var(&out, (unsigned)x);
            var(&out, (unsigned)z);
            long result = send_packet(conn, PLAY_CHUNK_CENTER, center, (unsigned)(out - center));
            if (result != COMPLETE)
                return result;
        }
        view->x = x;
        view->z = z;
        view->active = 1;
        view->started = 0;
        view->sent = view->index = 0;
    }
    if (!view->started) {
        for (int z = CHUNK_MIN; z <= CHUNK_MAX; ++z) {
            for (int x = CHUNK_MIN; x <= CHUNK_MAX; ++x) {
                if (!chunk_loaded(view, x, z) ||
                    (x >= view->x - CHUNK_RADIUS && x <= view->x + CHUNK_RADIUS &&
                     z >= view->z - CHUNK_RADIUS && z <= view->z + CHUNK_RADIUS))
                    continue;
                unsigned char coord[8], *out = coord;
                be(&out, (unsigned)z, 4);
                be(&out, (unsigned)x, 4);
                long result = send_packet(conn, PLAY_FORGET_CHUNK, coord, sizeof coord);
                if (result != COMPLETE)
                    return result;
                mark_chunk(view, x, z, 0);
            }
        }
        long result = send_packet(conn, PLAY_CHUNK_BATCH_START, 0, 0);
        if (result != COMPLETE)
            return result;
        view->started = 1;
    }
    while (view->index < CHUNK_COUNT) {
        int x = view->x + (int)(view->index % CHUNK_WIDTH) - CHUNK_RADIUS;
        int z = view->z + (int)(view->index / CHUNK_WIDTH) - CHUNK_RADIUS;
        if (valid_chunk(x, z) && !chunk_loaded(view, x, z)) {
            if (conn->output_end - conn->output_start >= OUTPUT_CAPACITY / 2)
                return QUEUE_FULL;
            long result = send_chunk(conn, x, z);
            if (result != COMPLETE)
                return result;
            mark_chunk(view, x, z, 1);
            ++view->sent;
        }
        ++view->index;
    }
    const unsigned char count = view->sent;
    long result = send_packet(conn, PLAY_CHUNK_BATCH_FINISH, &count, 1);
    if (result == COMPLETE) {
        view->active = 0;
        view->initialized = 1;
    }
    return result;
}

static long player_info(struct connection *conn, const struct player *player)
{
    unsigned char data[64], *out = data;
    *out++ = 0x0d;
    var(&out, 1);
    bytes(&out, player->uuid, sizeof player->uuid);
    string_n(&out, player->name, player->name_size);
    var(&out, 0);
    var(&out, 1);
    *out++ = 1;
    return send_packet(conn, PLAY_INFO_UPDATE, data, (unsigned)(out - data));
}

long world_inventory_slot(struct connection *conn, const struct player *player, unsigned slot)
{
    unsigned char data[16], *out = data;
    unsigned item = slot < HOTBAR_SLOTS ? player->hotbar[slot] : 0;
    var(&out, slot);
    if (item) {
        var(&out, block_from_item(item) ? 64 : 1);
        var(&out, item);
        var(&out, 0);
        var(&out, 0);
    } else {
        var(&out, 0);
    }
    return send_packet(conn, PLAY_INVENTORY_SLOT, data, (unsigned)(out - data));
}

long world_creative_slot(struct connection *conn, struct player *player,
                         const unsigned char *data, unsigned size)
{
    if (size < 3)
        return MALFORMED;
    unsigned slot = ((unsigned)data[0] << 8) | data[1];
    if (slot >= 9 && slot <= 35)
        return world_inventory_slot(conn, player, slot);
    if (slot < 36 || slot > 44)
        return COMPLETE;
    slot -= 36;
    const unsigned char *in = data + 2, *end = data + size;
    unsigned count, item;
    if (!take_varint(&in, end, &count))
        return MALFORMED;
    unsigned previous = player->hotbar[slot];
    if (!count && in == end) {
        player->hotbar[slot] = AIR;
    } else if (count && count <= 64 && take_varint(&in, end, &item) &&
               end - in == 2 && in[0] == 0 && in[1] == 0) {
        if (item && item_valid(item))
            player->hotbar[slot] = item;
    }
    if (player->hotbar[slot] != previous && !hotbar_store(player->uuid, player->hotbar))
        player->hotbar[slot] = previous;
    return world_inventory_slot(conn, player, slot);
}

static int signed_field(unsigned value, unsigned bits)
{
    unsigned sign = 1u << (bits - 1);
    return (int)(value ^ sign) - (int)sign;
}

static struct block_pos read_pos(const unsigned char **in)
{
    unsigned long packed = from_be(in, 8);
    return (struct block_pos){
        signed_field(packed >> 38, 26),
        signed_field(packed & 4095, 12),
        signed_field((packed >> 12) & 0x3ffffff, 26)
    };
}

static double axis_distance(double point, int block)
{
    return point < block ? block - point : point > block + 1 ? point - block - 1 : 0;
}

static unsigned facing(float yaw)
{
    static const unsigned directions[] = {1, 2, 0, 3};
    double quarter = yaw / 90.0 + 0.5;
    int rounded = (int)quarter;
    return directions[(unsigned)(rounded - (quarter < rounded)) & 3];
}

static void door_pair(struct block_action *action, struct block_pos pos, unsigned state,
                      unsigned current)
{
    unsigned base = block_door_base(current);
    unsigned upper = (current - base) & 1;
    struct block_pos other = block_neighbor(pos, upper ? 0 : 1);
    if (block_at(other) != base + ((current - base) ^ 1))
        return;
    action->edits[0] = (struct block_change){pos, state};
    action->edits[1] = (struct block_change){other, state ? base + ((state - base) ^ 1) : AIR};
    action->count = 2;
}

int world_intersects_block(const struct player *player, struct block_pos pos)
{
    return axis_distance(player->x, pos.x) < 0.3 &&
           axis_distance(player->z, pos.z) < 0.3 &&
           player->y < pos.y + 1 && player->y + 1.8 > pos.y;
}

int world_parse_block(const struct player *player, struct block_action *action, unsigned id,
                      const unsigned char *data, unsigned size)
{
    const unsigned char *in = data, *end = data + size;
    unsigned kind, face;
    if (!take_varint(&in, end, &kind) || end - in < 9)
        return 0;
    action->clicked = action->target = read_pos(&in);
    action->count = 0;
    action->inventory_only = 0;
    action->check_collision = 0;
    unsigned clicked = block_at(action->clicked);
    if (id == USE_BLOCK) {
        if (kind > 1 || !take_varint(&in, end, &face) || face > 5 || end - in < 15)
            return 0;
        int hit_in_range = 1, upper_hit = 0;
        for (unsigned i = 0; i < 3; ++i) {
            double offset = take_float(&in) - 0.5;
            if (!__builtin_isfinite(offset))
                return 0;
            // Vanilla checks distance from the block center, not the exact face.
            hit_in_range &= offset > -1.0000001 && offset < 1.0000001;
            if (i == 1)
                upper_hit = offset > 0;
        }
        unsigned inside = *in++, border = *in++;
        if (inside > 1 || border > 1)
            return 0;
        action->target = block_neighbor(action->clicked, face);
        if (kind == 0 && !border && hit_in_range && clicked != AIR) {
            unsigned item = block_from_item(player->hotbar[player->slot]);
            unsigned merged = block_slab_merge(clicked, item, face, upper_hit);
            unsigned toggled = block_toggle(clicked);
            if (toggled) {
                action->target = action->clicked;
                if (block_door_base(clicked))
                    door_pair(action, action->clicked, toggled, clicked);
                else
                    action->edits[action->count++] = (struct block_change){action->target, toggled};
            } else if (merged) {
                action->target = action->clicked;
                action->edits[action->count++] = (struct block_change){action->target, merged};
                action->check_collision = 1;
            } else if (item != AIR && block_at(action->target) == AIR) {
                unsigned state = block_placement(item, facing(player->yaw), face == 0 || (face >= 2 && upper_hit));
                if (!block_door_base(item)) {
                    action->edits[action->count++] = (struct block_change){action->target, state};
                } else {
                    struct block_pos above = block_neighbor(action->target, 1);
                    if (block_at(above) == AIR && block_full(block_at(block_neighbor(action->target, 0)))) {
                        action->edits[action->count++] = (struct block_change){action->target, state};
                        action->edits[action->count++] = (struct block_change){above, state + 1};
                    }
                }
                action->check_collision = 1;
            } else {
                unsigned filled = block_slab_fill(block_at(action->target), item);
                if (filled) {
                    action->edits[action->count++] = (struct block_change){action->target, filled};
                    action->check_collision = 1;
                }
            }
        }
    } else {
        face = *in++;
        if (kind > 8 || face > 5)
            return 0;
        if (kind == 0 && clicked != AIR) {
            if (block_door_base(clicked))
                door_pair(action, action->clicked, AIR, clicked);
            else if (!block_door_base(block_at(block_neighbor(action->clicked, 1))))
                action->edits[action->count++] = (struct block_change){action->target, AIR};
        }
        action->inventory_only = kind >= 4;
    }
    double dx = axis_distance(player->x, action->clicked.x);
    double dy = axis_distance(player->y + 1.62, action->clicked.y);
    double dz = axis_distance(player->z, action->clicked.z);
    if (dx * dx + dy * dy + dz * dz > 4.5 * 4.5)
        action->count = 0;
    for (unsigned i = 0; i < action->count; ++i)
        if (!block_editable(action->edits[i].pos))
            action->count = 0;
    return take_varint(&in, end, &action->sequence) && action->sequence <= 0x7fffffffu && in == end;
}

long world_block_update(struct connection *conn, struct block_pos pos)
{
    unsigned char data[13], *out = data;
    unsigned long packed = ((unsigned long)(pos.x & 0x3ffffff) << 38) |
                           ((unsigned long)(pos.z & 0x3ffffff) << 12) | (unsigned)(pos.y & 4095);
    be(&out, packed, 8);
    var(&out, block_wire_at(pos));
    return send_packet(conn, PLAY_BLOCK_UPDATE, data, (unsigned)(out - data));
}

long world_block_ack(struct connection *conn, unsigned sequence)
{
    unsigned char data[5];
    unsigned size = put_varint(data, sequence);
    return send_packet(conn, PLAY_BLOCK_ACK, data, size);
}

long world_correct_position(struct connection *conn, struct player *player)
{
    unsigned char data[64], *out = data;
    var(&out, ++player->teleport_id);
    double_be(&out, player->x);
    double_be(&out, player->y);
    double_be(&out, player->z);
    for (unsigned i = 0; i < 3; ++i)
        be(&out, 0, 8);
    float_be(&out, player->yaw);
    float_be(&out, player->pitch);
    be(&out, 0, 4);
    return send_packet(conn, PLAY_POSITION, data, (unsigned)(out - data));
}

long world_spawn(struct connection *conn, struct player *player, unsigned limit)
{
    unsigned char data[128], *out = data;
    be(&out, player->id, 4);
    *out++ = 0;
    var(&out, 1);
    string(&out, overworld);
    var(&out, limit);
    var(&out, CHUNK_RADIUS);
    var(&out, CHUNK_RADIUS);
    *out++ = 0;
    *out++ = 1;
    *out++ = 0;
    var(&out, 0);
    string(&out, overworld);
    be(&out, 0, 8);
    var(&out, 1);
    var(&out, 0);
    *out++ = 0;
    *out++ = 1;
    *out++ = 0;
    var(&out, 0);
    var(&out, 63);
    *out++ = 0;
    *out++ = 0;
    long result = send_packet(conn, PLAY_LOGIN, data, (unsigned)(out - data));
    if (result != COMPLETE)
        return result;
    result = player_info(conn, player);
    if (result != COMPLETE)
        return result;

    const unsigned char center[] = {0, 0};
    result = send_packet(conn, PLAY_CHUNK_CENTER, center, sizeof center);
    if (result != COMPLETE)
        return result;
    out = data;
    double_be(&out, 0);
    double_be(&out, 0);
    double_be(&out, 2 * WORLD_EDGE);
    double_be(&out, 2 * WORLD_EDGE);
    var(&out, 0);
    var(&out, 29999984);
    var(&out, 0);
    var(&out, 0);
    result = send_packet(conn, PLAY_BORDER, data, (unsigned)(out - data));
    if (result != COMPLETE)
        return result;

    result = world_correct_position(conn, player);
    if (result != COMPLETE)
        return result;
    out = data;
    *out++ = 1 | 4 | 8;
    float_be(&out, 0.05f);
    float_be(&out, 0.1f);
    result = send_packet(conn, PLAY_ABILITIES, data, (unsigned)(out - data));
    for (unsigned i = 0; i < HOTBAR_SLOTS && result == COMPLETE; ++i)
        if (player->hotbar[i])
            result = world_inventory_slot(conn, player, i);
    if (result != COMPLETE)
        return result;
    const unsigned char start_loading[] = {13, 0, 0, 0, 0};
    return send_packet(conn, PLAY_EVENT, start_loading, sizeof start_loading);
}

int world_parse_profile(struct player *player, const unsigned char *data, unsigned size)
{
    const unsigned char *cursor = data, *end = data + size, *name;
    unsigned name_size;
    if (!take_string(&cursor, end, &name, &name_size) || !name_size ||
        name_size > sizeof player->name || end - cursor != sizeof player->uuid)
        return 0;
    for (unsigned i = 0; i < name_size; ++i) {
        unsigned char c = name[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && c != '_')
            return 0;
        player->name[i] = c;
    }
    player->name_size = name_size;
    for (unsigned i = 0; i < sizeof player->uuid; ++i)
        player->uuid[i] = cursor[i];
    return 1;
}

void world_set_spawn(struct player *player, unsigned slot)
{
    player->x = slot & 2 ? 3.5 : 8.5;
    player->y = SURFACE_Y;
    player->z = slot & 1 ? 13.5 : 8.5;
    for (int y = BUILD_TOP; y >= SURFACE_Y; --y) {
        if (block_at((struct block_pos){ (int)player->x, y, (int)player->z }) != AIR) {
            player->y = y + 1;
            break;
        }
    }
    player->yaw = slot & 1 ? 180 : 0;
    player->pitch = 0;
    player->on_ground = 1;
    player->moved = 0;
    player->teleport_id = 0;
    player->slot = 0;
    for (unsigned i = 0; i < HOTBAR_SLOTS; ++i)
        player->hotbar[i] = i < sizeof initial_hotbar ? block_item(initial_hotbar[i]) : AIR;
    hotbar_load(player->uuid, player->hotbar);
}

long world_login_finished(struct connection *conn, const struct player *player)
{
    unsigned char profile[64], *out = profile;
    bytes(&out, player->uuid, sizeof player->uuid);
    string_n(&out, player->name, player->name_size);
    var(&out, 0);
    be(&out, 0, 8);
    be(&out, 0, 8);
    return send_packet(conn, LOGIN_FINISHED, profile, (unsigned)(out - profile));
}

long world_keep_alive(struct connection *conn, unsigned long id)
{
    unsigned char data[8], *out = data;
    be(&out, id, 8);
    return send_packet(conn, PLAY_KEEP_ALIVE, data, sizeof data);
}

int world_move(struct player *player, unsigned id, const unsigned char *data, unsigned size)
{
    if (id < MOVE_POSITION || id > MOVE_STATUS)
        return COMPLETE;
    int position = id == MOVE_POSITION || id == MOVE_POSITION_ROTATION;
    int rotation = id == MOVE_ROTATION || id == MOVE_POSITION_ROTATION;
    if (size != 1u + 24u * position + 8u * rotation)
        return MALFORMED;
    double x = player->x, y = player->y, z = player->z;
    float yaw = player->yaw, pitch = player->pitch;
    if (position) {
        x = take_double(&data);
        y = take_double(&data);
        z = take_double(&data);
    }
    if (rotation) {
        yaw = take_float(&data);
        pitch = take_float(&data);
    }
    if (!__builtin_isfinite(x) || !__builtin_isfinite(y) || !__builtin_isfinite(z) ||
        !__builtin_isfinite(yaw) || !__builtin_isfinite(pitch) ||
        yaw < -1.0e9f || yaw > 1.0e9f || pitch < -90.0f || pitch > 90.0f)
        return MALFORMED;
    if (x < -WORLD_EDGE + 0.3 || x > WORLD_EDGE - 0.3 ||
        z < -WORLD_EDGE + 0.3 || z > WORLD_EDGE - 0.3 || y < 63 || y > 319)
        return POSITION_REJECTED;
    yaw -= 360.0 * (int)(yaw / 360.0);
    player->moved |= x != player->x || y != player->y || z != player->z ||
                     yaw != player->yaw || pitch != player->pitch ||
                     (*data & 1) != player->on_ground;
    player->x = x;
    player->y = y;
    player->z = z;
    player->yaw = yaw;
    player->pitch = pitch;
    player->on_ground = *data & 1;
    return COMPLETE;
}

static unsigned char angle(float degrees)
{
    double scaled = (double)degrees * (256.0 / 360.0);
    int rounded = (int)scaled;
    return (unsigned char)(rounded - (scaled < rounded));
}

long world_announce(struct connection *conn, const struct player *player)
{
    long result = player_info(conn, player);
    if (result != COMPLETE)
        return result;
    unsigned char data[64], *out = data;
    var(&out, player->id);
    bytes(&out, player->uuid, sizeof player->uuid);
    var(&out, PLAYER_ENTITY_TYPE);
    double_be(&out, player->x);
    double_be(&out, player->y);
    double_be(&out, player->z);
    var(&out, 0);
    *out++ = angle(player->pitch);
    *out++ = angle(player->yaw);
    *out++ = angle(player->yaw);
    var(&out, 0);
    return send_packet(conn, PLAY_ADD_ENTITY, data, (unsigned)(out - data));
}

long world_sync(struct connection *conn, const struct player *player)
{
    unsigned char data[48], *out = data;
    var(&out, player->id);
    var(&out, 0);
    double_be(&out, player->x);
    double_be(&out, player->y);
    double_be(&out, player->z);
    float_be(&out, player->yaw);
    float_be(&out, player->pitch);
    *out++ = player->on_ground;
    long result = send_packet(conn, PLAY_ENTITY_POSITION, data, (unsigned)(out - data));
    out = data;
    var(&out, player->id);
    *out++ = angle(player->yaw);
    return result == COMPLETE ? send_packet(conn, PLAY_HEAD_YAW, data, (unsigned)(out - data)) : result;
}

long world_remove(struct connection *conn, const struct player *player)
{
    unsigned char data[17], *out = data;
    var(&out, 1);
    var(&out, player->id);
    long result = send_packet(conn, PLAY_REMOVE_ENTITIES, data, (unsigned)(out - data));
    data[0] = 1;
    out = data + 1;
    bytes(&out, player->uuid, sizeof player->uuid);
    return result == COMPLETE ? send_packet(conn, PLAY_INFO_REMOVE, data, sizeof data) : result;
}
