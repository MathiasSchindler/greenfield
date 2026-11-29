#include "blocks.h"
#include "chat.h"
#include "memory.h"
#include "protocol.h"
#include "sky.h"
#include "tcp_greenfield.h"
#include "world.h"

enum {
    PORT = 25565, MAX_CONNECTIONS = WORLD_MAX_PLAYERS + 4, TICK_MS = 50,
    KEEP_ALIVE_INTERVAL_MS = 5000, KEEP_ALIVE_TIMEOUT_MS = 30000,
    REQUEST_MS = 2000, CONFIG_MS = 10000, STREAM_MS = 20000, LOADING_MS = 45000, MOTD_MAX = 128
};
enum phase {
    FREE, HANDSHAKE, STATUS, STATUS_PING, LOGIN_HELLO, LOGIN_ACK, CONFIG_PACKS,
    CONFIG_ACK, STREAM_CHUNKS, LOAD_WORLD, PLAY, DRAIN
};

struct client {
    struct connection wire;
    struct player player;
    struct chunk_view view;
    enum phase phase;
    unsigned protocol, intent;
    long deadline, next_chat;
    unsigned long keep_alive_id;
    unsigned keep_alive_pending;
    int awaiting, loaded;
};

static struct client clients[MAX_CONNECTIONS];
static int world_enabled;
static unsigned player_limit = WORLD_DEFAULT_PLAYERS;
static long next_edit;
static const char *motd;

static void log_message(const char *text, long error)
{
    Out out = {0};
    out_text(&out, "minecraft: ");
    out_text(&out, text);
    if (error) {
        out_text(&out, " (");
        if (error < 0)
            out_char(&out, '-');
        out_u64(&out, error < 0 ? 0 - (u64)error : (u64)error);
        out_char(&out, ')');
    }
    out_char(&out, '\n');
    out_flush(&out, error ? 2 : 1);
}

static unsigned char *append_text(unsigned char *out, const char *text)
{
    while (*text)
        *out++ = *text++;
    return out;
}

static int valid_motd(const char *text)
{
    usize size = 0;
    while (text[size] && size < MOTD_MAX)
        ++size;
    if (!size || text[size])
        return 0;
    const u8 *in = (const u8 *)text, *end = in + size;
    while (in != end) {
        unsigned value;
        if (!take_codepoint(&in, end, &value) || value < 32 || value == 127)
            return 0;
    }
    return 1;
}

static long send_status(struct connection *wire)
{
    unsigned char payload[160 + MOTD_MAX * 2], *body = payload + 2;
    unsigned char *out = append_text(body, "{\"version\":{\"name\":\"26.3\",\"protocol\":777},\"players\":{\"max\":");
    unsigned online = 0;
    if (world_enabled) {
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i)
            online += clients[i].phase == PLAY;
    }
    *out++ = '0' + (world_enabled ? player_limit : 0);
    out = append_text(out, ",\"online\":");
    *out++ = '0' + online;
    out = append_text(out, "},\"description\":{\"text\":\"");
    for (const char *text = motd; *text; ++text) {
        if (*text == '"' || *text == '\\')
            *out++ = '\\';
        *out++ = *text;
    }
    out = append_text(out, "\"}}");
    unsigned size = (unsigned)(out - body);
    unsigned prefix = size < 128 ? 1 : 2;
    put_varint(body - prefix, size);
    return send_packet(wire, 0, body - prefix, size + prefix);
}

static void transition(struct client *client, enum phase phase, long now, long timeout)
{
    client->phase = phase;
    client->deadline = now + timeout;
}

static void report_result(long result)
{
    if (result == WRITE_CLOSED)
        log_message("Connection closed while writing", 0);
    else if (result == QUEUE_FULL)
        log_message("Client output queue is full", 0);
    else if (result < 0 && result != MALFORMED)
        log_message("Client I/O failed", result);
}

static void drop_client(struct client *client, long result)
{
    if (client->phase == FREE)
        return;
    int visible = client->phase == PLAY;
    report_result(result);
    tcp_close(client->wire.handle);
    client->phase = FREE;
    if (visible) {
        log_message("[INFO] Test player disconnected", 0);
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            struct client *peer = &clients[i];
            if (peer->phase != PLAY)
                continue;
            long removal = world_remove(&peer->wire, &client->player);
            if (removal != COMPLETE)
                drop_client(peer, removal);
        }
    }
    client->player.id = 0;
}

static int same_bytes(const unsigned char *a, const unsigned char *b, unsigned size)
{
    for (unsigned i = 0; i < size; ++i)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static long login(struct client *client, const unsigned char *data, unsigned size, long now)
{
    if (!world_parse_profile(&client->player, data, size))
        return MALFORMED;
    const char *reason = 0;
    unsigned busy = 0;
    for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
        const struct player *other = &clients[i].player;
        if (other->id) {
            busy |= 1u << (other->id - 1);
            if (same_bytes(other->uuid, client->player.uuid, sizeof other->uuid))
                reason = "{\"text\":\"That player is already connected.\"}";
        }
    }
    if (client->protocol != PROTOCOL_VERSION)
        reason = "{\"text\":\"This server requires Minecraft Java Edition 26.3.\"}";
    else if (!world_enabled)
        reason = "{\"text\":\"This server currently supports the server list only.\"}";
    else if (client->intent != 2)
        reason = "{\"text\":\"Transfers are not supported by this test world.\"}";
    else if (busy == (1u << player_limit) - 1)
        reason = "{\"text\":\"The test world is full.\"}";
    if (reason) {
        transition(client, DRAIN, now, REQUEST_MS);
        return world_login_disconnect(&client->wire, reason);
    }

    unsigned slot = 0;
    while (busy & (1u << slot))
        ++slot;
    client->player.id = slot + 1;
    world_set_spawn(&client->player, slot);
    transition(client, LOGIN_ACK, now, REQUEST_MS);
    unsigned char threshold[5];
    unsigned threshold_size = put_varint(threshold, COMPRESSION_THRESHOLD);
    long result = send_packet(&client->wire, 3, threshold, threshold_size);
    if (result != COMPLETE)
        return result;
    client->wire.compression = 1;
    return world_login_finished(&client->wire, &client->player);
}

static long enter_world(struct client *client, long now)
{
    transition(client, PLAY, now, 0);
    client->awaiting = 0;
    client->keep_alive_pending = 0;
    client->keep_alive_id = 0;
    client->next_chat = now;
    for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
        struct client *peer = &clients[i];
        if (peer == client || peer->phase != PLAY)
            continue;
        long result = world_announce(&client->wire, &peer->player);
        if (result != COMPLETE)
            return result;
        result = world_announce(&peer->wire, &client->player);
        if (result != COMPLETE)
            drop_client(peer, result);
    }
    log_message("[INFO] Test player loaded the world", 0);
    return COMPLETE;
}

static int in_world(const struct client *client)
{
    return client->phase == STREAM_CHUNKS || client->phase == LOAD_WORLD || client->phase == PLAY;
}

static int same_position(struct block_pos a, struct block_pos b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

static long update_visible_block(struct client *client, struct block_pos pos, long result)
{
    return result == COMPLETE && world_sees_block(&client->view, pos)
        ? world_block_update(&client->wire, pos) : result;
}

static long finish_edit(struct client *client, unsigned id, const struct block_action *action,
                        const struct block_transaction *tx)
{
    long result = COMPLETE;
    if (tx) {
        struct block_change neighbors[8];
        unsigned adjacent = 0, changed = 0;
        for (unsigned n = 0; n < action->count; ++n)
            for (unsigned face = 2; face <= 5; ++face) {
                struct block_pos pos = block_neighbor(action->edits[n].pos, face);
                if (block_has_neighbors(block_at(pos)))
                    neighbors[adjacent++] = (struct block_change){pos, block_wire_at(pos)};
            }
        blocks_commit(tx);
        for (unsigned n = 0; n < action->count; ++n) {
            world_invalidate_block(action->edits[n].pos);
            sky_dirty(action->edits[n].pos);
        }
        for (unsigned n = 0; n < adjacent; ++n) {
            if (neighbors[n].state != block_wire_at(neighbors[n].pos)) {
                world_invalidate_block(neighbors[n].pos);
                neighbors[changed++] = neighbors[n];
            }
        }
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            struct client *peer = &clients[i];
            if (!in_world(peer))
                continue;
            long sent = COMPLETE;
            for (unsigned n = 0; n < action->count; ++n)
                sent = update_visible_block(peer, action->edits[n].pos, sent);
            for (unsigned n = 0; n < changed; ++n)
                sent = update_visible_block(peer, neighbors[n].pos, sent);
            if (peer == client)
                result = sent;
            else if (sent != COMPLETE)
                drop_client(peer, sent);
        }
    } else {
        result = update_visible_block(client, action->target, result);
        for (unsigned n = 0; n < action->count; ++n)
            if (!same_position(action->target, action->edits[n].pos))
                result = update_visible_block(client, action->edits[n].pos, result);
        if (id == USE_BLOCK && !same_position(action->clicked, action->target))
            result = update_visible_block(client, action->clicked, result);
    }
    return result == COMPLETE ? world_block_ack(&client->wire, action->sequence) : result;
}

static long edit_block(struct client *client, unsigned id, const unsigned char *data,
                       unsigned size, long now)
{
    struct block_action action;
    if (!world_parse_block(&client->player, &action, id, data, size))
        return MALFORMED;
    if (action.inventory_only)
        return world_inventory_slot(&client->wire, &client->player, client->player.slot);
    int allowed = action.count && now >= next_edit;
    for (unsigned n = 0; n < action.count && allowed; ++n) {
        struct block_pos pos = action.edits[n].pos;
        allowed = world_sees_block(&client->view, pos);
        if (action.check_collision) {
            for (unsigned i = 0; i < MAX_CONNECTIONS; ++i)
                if (in_world(&clients[i]) && world_intersects_block(&clients[i].player, pos))
                    allowed = 0;
        }
    }
    struct block_transaction tx;
    if (!allowed || !blocks_prepare(&tx, action.edits, action.count))
        return finish_edit(client, id, &action, 0);
    next_edit = now + 100;
    return finish_edit(client, id, &action, &tx);
}

static long dispatch(struct client *client, unsigned id, const unsigned char *data,
                     unsigned size, long now)
{
    struct connection *wire = &client->wire;
    switch (client->phase) {
    case HANDSHAKE: {
        const unsigned char *cursor = data, *end = data + size;
        unsigned host_size;
        if (id || !take_varint(&cursor, end, &client->protocol) ||
            !take_varint(&cursor, end, &host_size) || host_size > 255 * 3 ||
            end - cursor < (long)host_size + 2)
            return MALFORMED;
        cursor += host_size + 2;
        if (!take_varint(&cursor, end, &client->intent) || cursor != end ||
            client->intent < 1 || client->intent > 3)
            return MALFORMED;
        transition(client, client->intent == 1 ? STATUS : LOGIN_HELLO, now, REQUEST_MS);
        if (client->intent != 1)
            log_message("[INFO] Minecraft join requested", 0);
        return COMPLETE;
    }
    case STATUS:
        if (!id && !size) {
            transition(client, STATUS_PING, now, REQUEST_MS);
            log_message("[INFO] Minecraft status requested", 0);
            return send_status(wire);
        }
        /* A direct ping without a preceding status query is also valid. */
        /* fall through */
    case STATUS_PING:
        if (id != 1 || size != 8)
            return MALFORMED;
        transition(client, DRAIN, now, REQUEST_MS);
        log_message("[INFO] Minecraft ping requested", 0);
        return send_packet(wire, 1, data, size);
    case LOGIN_HELLO:
        return id ? MALFORMED : login(client, data, size, now);
    case LOGIN_ACK:
        if (id != 3 || size)
            return MALFORMED;
        transition(client, CONFIG_PACKS, now, REQUEST_MS);
        return world_offer_packs(wire);
    case CONFIG_PACKS: {
        if (id == 0 || id == 2)
            return COMPLETE;
        int accepted = id == 7 ? world_has_core_pack(data, size) : -1;
        if (accepted < 0)
            return MALFORMED;
        if (!accepted) {
            transition(client, DRAIN, now, REQUEST_MS);
            return world_config_disconnect(wire);
        }
        transition(client, CONFIG_ACK, now, CONFIG_MS);
        return world_config_finish(wire);
    }
    case CONFIG_ACK:
        if (id == 0 || id == 2)
            return COMPLETE;
        if (id != 3 || size)
            return MALFORMED;
        world_reset_view(&client->view);
        client->loaded = 0;
        transition(client, STREAM_CHUNKS, now, STREAM_MS);
        return world_spawn(wire, &client->player, player_limit);
    case STREAM_CHUNKS:
        if (id == PLAYER_LOADED) {
            if (size)
                return MALFORMED;
            client->loaded = 1;
        }
        return COMPLETE;
    case LOAD_WORLD:
        if (id == PLAYER_LOADED)
            return size ? MALFORMED : enter_world(client, now);
        return COMPLETE;
    case PLAY: {
        if (id == MOVE_DIG || id == USE_BLOCK)
            return edit_block(client, id, data, size, now);
        if (id == SELECT_SLOT) {
            if (size != 2 || data[0] || data[1] > 8)
                return MALFORMED;
            client->player.slot = data[1];
            return COMPLETE;
        }
        if (id == CREATIVE_SLOT)
            return world_creative_slot(wire, &client->player, data, size);
        if (id == CHAT_MESSAGE) {
            struct chat_message message;
            if (!parse_chat(&message, data, size))
                return MALFORMED;
            if (now < client->next_chat)
                return COMPLETE;
            client->next_chat = now + 750;
            long result = send_chat(wire, &client->player, &message);
            if (result != COMPLETE)
                return result;
            for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
                struct client *peer = &clients[i];
                if (peer == client || peer->phase != PLAY)
                    continue;
                long sent = send_chat(&peer->wire, &client->player, &message);
                if (sent != COMPLETE)
                    drop_client(peer, sent);
            }
            return COMPLETE;
        }
        if (id == KEEP_ALIVE_REPLY) {
            if (!client->awaiting || client->keep_alive_pending || size != 8)
                return MALFORMED;
            unsigned long value = 0;
            for (unsigned i = 0; i < size; ++i)
                value = (value << 8) | data[i];
            if (value != client->keep_alive_id)
                return MALFORMED;
            client->awaiting = 0;
            client->deadline = now + KEEP_ALIVE_INTERVAL_MS;
            return COMPLETE;
        }
        int result = world_move(&client->player, id, data, size);
        return result == POSITION_REJECTED ? world_correct_position(wire, &client->player) : result;
    }
    case FREE:
    case DRAIN:
        return MALFORMED;
    }
    return MALFORMED;
}

static long reject_packet(const struct client *client, const char *reason, int has_id,
                          unsigned id, unsigned size)
{
    static const char *const phases[] = {
        [HANDSHAKE] = "handshake", [STATUS] = "status", [STATUS_PING] = "status ping",
        [LOGIN_HELLO] = "login hello", [LOGIN_ACK] = "login ack",
        [CONFIG_PACKS] = "config packs", [CONFIG_ACK] = "config ack",
        [STREAM_CHUNKS] = "stream chunks", [LOAD_WORLD] = "load world", [PLAY] = "play"
    };
    Out out = {0};
    out_text(&out, "minecraft: [WARN] Rejected Minecraft packet (");
    out_text(&out, phases[client->phase]);
    out_text(&out, "): ");
    out_text(&out, reason);
    if (has_id) {
        out_text(&out, ", ID ");
        out_u64(&out, id);
        out_text(&out, ", payload bytes ");
        out_u64(&out, size);
    }
    out_char(&out, '\n');
    out_flush(&out, 2);
    return MALFORMED;
}

static long process_input(struct client *client, long now)
{
    struct connection *wire = &client->wire;
    const unsigned char *cursor = wire->input, *end = cursor + wire->input_size;
    while (cursor != end && client->phase != DRAIN && client->phase != FREE) {
        const unsigned char *start = cursor;
        unsigned size = 0, prefix = 0;
        while (prefix < 3 && cursor != end) {
            unsigned byte = *cursor++;
            size |= (byte & 127) << (7 * prefix++);
            if (!(byte & 128))
                break;
        }
        if (cursor[-1] & 128) {
            if (prefix == 3)
                return reject_packet(client, "frame length exceeds three bytes", 0, 0, 0);
            cursor = start;
            break;
        }
        if (!size || size > MAX_PACKET + (unsigned)wire->compression)
            return reject_packet(client, "frame size outside supported limits", 0, 0, 0);
        if ((unsigned)(end - cursor) < size) {
            cursor = start;
            break;
        }
        const unsigned char *next = cursor + size;
        unsigned id;
        if (wire->compression) {
            unsigned uncompressed;
            // Every supported inbound packet is smaller than the negotiated threshold.
            if (!take_varint(&cursor, next, &uncompressed))
                return reject_packet(client, "invalid uncompressed length", 0, 0, 0);
            if (uncompressed)
                return reject_packet(client, "compressed client packet is unsupported", 0, 0, 0);
        }
        if (!take_varint(&cursor, next, &id))
            return reject_packet(client, "invalid packet ID", 0, 0, 0);
        unsigned payload_size = (unsigned)(next - cursor);
        long result = dispatch(client, id, cursor, payload_size, now);
        if (result == MALFORMED) {
            const char *reason = "invalid payload or unexpected packet for this phase";
            if (client->phase == PLAY && (id == USE_BLOCK || id == MOVE_DIG))
                reason = "invalid block interaction";
            else if (client->phase == PLAY && id == KEEP_ALIVE_REPLY)
                reason = "invalid or unexpected keep-alive reply";
            return reject_packet(client, reason, 1, id, payload_size);
        }
        if (result != COMPLETE)
            return result;
        cursor = next;
    }
    wire->input_size = (unsigned)(end - cursor);
    for (unsigned i = 0; i < wire->input_size; ++i)
        wire->input[i] = cursor[i];
    return COMPLETE;
}

static long read_client(struct client *client, long now, bool *progress)
{
    struct connection *wire = &client->wire;
    long count = tcp_recv(wire->handle, wire->input + wire->input_size,
                          sizeof wire->input - wire->input_size);
    if (count == TCP_AGAIN)
        return COMPLETE;
    if (count <= 0)
        return count == 0 && wire->input_size
            ? reject_packet(client, "connection ended with an incomplete frame", 0, 0, 0) : count;
    wire->input_size += (unsigned)count;
    *progress = true;
    return process_input(client, now);
}

static long monotonic_ms(void)
{
    return (long)(time_ns() / 1000000);
}

static long flush(struct client *client, bool *progress)
{
    struct connection *wire = &client->wire;
    unsigned pending = wire->output_end - wire->output_start;
    if (!pending)
        return COMPLETE;
    long count = tcp_send(wire->handle, wire->output + wire->output_start, pending);
    if (count == TCP_AGAIN)
        return COMPLETE;
    if (count <= 0)
        return count == TCP_CLOSED || !count ? WRITE_CLOSED : count;
    *progress = true;
    wire->output_start += (unsigned)count;
    if (wire->output_start == wire->output_end)
        wire->output_start = wire->output_end = 0;
    if (client->phase == PLAY && client->keep_alive_pending) {
        // Count through the ping's last byte, even if later packets are queued.
        if ((unsigned)count < client->keep_alive_pending) {
            client->keep_alive_pending -= (unsigned)count;
        } else {
            client->keep_alive_pending = 0;
            client->deadline = monotonic_ms() + KEEP_ALIVE_TIMEOUT_MS;
        }
    }
    return COMPLETE;
}

static void broadcast_movement(void)
{
    for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
        struct client *source = &clients[i];
        if (source->phase != PLAY || !source->player.moved)
            continue;
        source->player.moved = 0;
        for (unsigned j = 0; j < MAX_CONNECTIONS; ++j) {
            struct client *peer = &clients[j];
            if (peer == source || peer->phase != PLAY)
                continue;
            long result = world_sync(&peer->wire, &source->player);
            if (result != COMPLETE)
                drop_client(peer, result);
        }
    }
}

static void update_client(struct client *client, long now)
{
    if (client->phase == PLAY) {
        if (!client->awaiting && now >= client->deadline) {
            struct connection *wire = &client->wire;
            long result = world_keep_alive(wire, ++client->keep_alive_id);
            if (result != COMPLETE) {
                drop_client(client, result);
                return;
            }
            client->awaiting = 1;
            client->keep_alive_pending = wire->output_end - wire->output_start;
            client->deadline = now + KEEP_ALIVE_TIMEOUT_MS;
        }
    } else if (now >= client->deadline) {
        log_message("[INFO] Client request timed out", 0);
        drop_client(client, CLOSED);
        return;
    }
    if (client->phase == STREAM_CHUNKS || client->phase == PLAY) {
        long result = world_stream(&client->wire, &client->view, &client->player);
        if (result == COMPLETE && client->phase == STREAM_CHUNKS) {
            transition(client, LOAD_WORLD, now, LOADING_MS);
            log_message("[INFO] Test world spawn packets sent", 0);
            if (client->loaded) {
                result = enter_world(client, now);
                if (result != COMPLETE)
                    drop_client(client, result);
            }
        } else if (result != COMPLETE && result != QUEUE_FULL) {
            drop_client(client, result);
        }
    }
    if (client->phase == LOAD_WORLD || client->phase == PLAY) {
        long result = world_send_light(&client->wire, &client->view);
        if (result != COMPLETE && result != QUEUE_FULL)
            drop_client(client, result);
    }
    if (client->phase == DRAIN && client->wire.output_end == client->wire.output_start)
        drop_client(client, CLOSED);
}

static void service_light(void)
{
    if (sky_service()) {
        world_invalidate_light();
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i)
            if (in_world(&clients[i]))
                world_mark_light(&clients[i].view);
    }
}

static void accept_clients(long now)
{
    for (;;) {
        i64 handle = tcp_accept();
        if (handle == TCP_AGAIN)
            return;
        if (handle <= 0)
            die("minecraft: could not accept a TCP connection");
        struct client *client = clients;
        while (client != clients + MAX_CONNECTIONS && client->phase != FREE)
            ++client;
        if (client == clients + MAX_CONNECTIONS) {
            log_message("[INFO] No free connection slots", 0);
            tcp_close((u64)handle);
            continue;
        }
        client->wire.handle = (u64)handle;
        client->wire.compression = 0;
        client->wire.input_size = client->wire.output_start = client->wire.output_end = 0;
        transition(client, HANDSHAKE, now, REQUEST_MS);
    }
}

static _Noreturn void serve(void)
{
    long next_tick = 0;
    for (;;) {
        tcp_pump();
        long now = monotonic_ms();
        if (now >= next_tick) {
            broadcast_movement();
            next_tick = now + TICK_MS;
        }
        if (world_enabled)
            service_light();
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i)
            if (clients[i].phase != FREE)
                update_client(&clients[i], now);
        accept_clients(now);

        bool progress = false;
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            struct client *client = &clients[i];
            if (client->phase == FREE || client->phase == DRAIN)
                continue;
            long result = read_client(client, now, &progress);
            if (result != COMPLETE)
                drop_client(client, result);
        }
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            struct client *client = &clients[i];
            if (client->phase == FREE)
                continue;
            long result = flush(client, &progress);
            if (result != COMPLETE)
                drop_client(client, result);
        }
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            struct client *client = &clients[i];
            if (client->phase != PLAY || !client->awaiting || now < client->deadline)
                continue;
            log_message(client->keep_alive_pending
                        ? "[WARN] Keep-alive could not be sent within 30 seconds"
                        : "[WARN] No keep-alive reply within 30 seconds", 0);
            drop_client(client, CLOSED);
        }

        // A TCP ring may still contain unread data or have made room for another chunk.
        if (progress)
            continue;
        u64 deadline = (u64)-1;
        for (unsigned i = 0; i < MAX_CONNECTIONS; ++i) {
            const struct client *client = &clients[i];
            if (client->phase == FREE)
                continue;
            long wake = client->deadline;
            if (client->phase == PLAY && client->player.moved && next_tick < wake)
                wake = next_tick;
            deadline = min_size(deadline, (u64)wake * 1000000);
        }
        if (tcp_available()) {
            tcp_wait(deadline);
        } else {
            u64 retry = tcp_deadline(), at = time_ns();
            if (retry > at)
                sleep_ns(retry - at);
        }
    }
}

BOOT_MAIN void _start(const BootArgs *args)
{
    bool capacity_set = false;
    for (u32 i = 1; i < args->count; ++i) {
        const char *arg = args->word[i];
        const char *next = i + 1 < args->count ? args->word[i + 1] : "";
        if (!world_enabled && text_equal(arg, "--offline-world")) {
            world_enabled = 1;
        } else if (!motd && text_equal(arg, "--motd") && valid_motd(next)) {
            motd = args->word[++i];
        } else if (!capacity_set && text_equal(arg, "--players") &&
                   next[0] >= '1' && next[0] <= '0' + WORLD_MAX_PLAYERS && !next[1]) {
            player_limit = (unsigned)(args->word[++i][0] - '0');
            capacity_set = true;
        } else {
            BOOT_WARN("usage: minecraft [--motd TEXT] [--offline-world [--players 1-4]]\n");
            boot_exit(2);
        }
    }
    if (capacity_set && !world_enabled) {
        BOOT_WARN("minecraft: --players requires --offline-world\n");
        boot_exit(2);
    }
    if (!motd)
        motd = world_enabled ? "C Minecraft server - offline test world" : "C Minecraft server - status only";
    if (world_enabled) {
        Arena *arena = arena_create(4 * MiB, 4 * MiB);
        if (!arena)
            die("minecraft: cannot reserve world memory");
        blocks_init(arena);
        sky_init(arena);
        world_init(arena);
    }
    if (!tcp_listen_connections(PORT))
        die("minecraft: cannot listen on TCP port 25565; check NIC configuration and port use");
    if (world_enabled)
        log_message("RAM world enabled; player identities are not verified", 0);
    log_message("listening on TCP 25565 (Ethernet)", 0);
    serve();
}
