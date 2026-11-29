#ifndef MC_WORLD_H
#define MC_WORLD_H

#include "blocks.h"
#include "hotbar.h"

void world_init(Arena *arena);

struct connection;

enum { WORLD_DEFAULT_PLAYERS = 2, WORLD_MAX_PLAYERS = 4,
       PLAYER_LOADED = 44, KEEP_ALIVE_REPLY = 28, POSITION_REJECTED = 5 };
enum { MOVE_DIG = 41, SELECT_SLOT = 54, CREATIVE_SLOT = 57, USE_BLOCK = 66 };

struct chunk_view {
    unsigned loaded[8];
    unsigned light_dirty[8];
    int x, z, active, started, initialized;
    unsigned index, sent;
};

struct player {
    unsigned id, name_size, teleport_id, slot;
    unsigned short hotbar[HOTBAR_SLOTS];
    unsigned char uuid[PROFILE_BYTES];
    char name[16];
    double x, y, z;
    float yaw, pitch;
    int on_ground, moved;
};

struct block_action {
    struct block_pos clicked, target;
    struct block_change edits[2];
    unsigned sequence, count;
    int inventory_only, check_collision;
};

int world_parse_profile(struct player *player, const unsigned char *data, unsigned size);
void world_set_spawn(struct player *player, unsigned slot);
long world_login_disconnect(struct connection *conn, const char *reason);
long world_login_finished(struct connection *conn, const struct player *player);
long world_offer_packs(struct connection *conn);
int world_has_core_pack(const unsigned char *data, unsigned size);
long world_config_disconnect(struct connection *conn);
long world_config_finish(struct connection *conn);
long world_spawn(struct connection *conn, struct player *player, unsigned limit);
void world_reset_view(struct chunk_view *view);
long world_stream(struct connection *conn, struct chunk_view *view, const struct player *player);
int world_sees_block(const struct chunk_view *view, struct block_pos pos);
void world_invalidate_block(struct block_pos pos);
void world_invalidate_light(void);
void world_mark_light(struct chunk_view *view);
long world_send_light(struct connection *conn, struct chunk_view *view);
int world_parse_block(const struct player *player, struct block_action *action, unsigned id,
                      const unsigned char *data, unsigned size);
int world_intersects_block(const struct player *player, struct block_pos pos);
long world_block_update(struct connection *conn, struct block_pos pos);
long world_block_ack(struct connection *conn, unsigned sequence);
long world_inventory_slot(struct connection *conn, const struct player *player, unsigned slot);
long world_creative_slot(struct connection *conn, struct player *player,
                         const unsigned char *data, unsigned size);
long world_correct_position(struct connection *conn, struct player *player);
long world_keep_alive(struct connection *conn, unsigned long id);
int world_move(struct player *player, unsigned id, const unsigned char *data, unsigned size);
long world_announce(struct connection *conn, const struct player *player);
long world_sync(struct connection *conn, const struct player *player);
long world_remove(struct connection *conn, const struct player *player);

#endif
