#include "chat.h"
#include "protocol.h"
#include "world.h"

int take_codepoint(const unsigned char **in, const unsigned char *end, unsigned *rune)
{
    if (*in == end)
        return 0;
    unsigned byte = *(*in)++;
    if (byte < 128) {
        *rune = byte;
        return 1;
    }
    if (byte < 194 || byte > 244)
        return 0;
    unsigned more = byte < 224 ? 1 : byte < 240 ? 2 : 3;
    if ((unsigned)(end - *in) < more)
        return 0;
    unsigned value = byte & (127 >> (more + 1));
    for (unsigned i = 0; i < more; ++i) {
        byte = *(*in)++;
        if ((byte & 192) != 128)
            return 0;
        value = (value << 6) | (byte & 63);
    }
    if ((more == 2 && value < 2048) || (more == 3 && value < 65536) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        return 0;
    *rune = value;
    return 1;
}

static void nbt_char(unsigned char **out, unsigned value)
{
    if (value < 128) {
        *(*out)++ = value;
    } else {
        if (value >= 2048) {
            *(*out)++ = 224 | (value >> 12);
            *(*out)++ = 128 | ((value >> 6) & 63);
        } else {
            *(*out)++ = 192 | (value >> 6);
        }
        *(*out)++ = 128 | (value & 63);
    }
}

int parse_chat(struct chat_message *message, const unsigned char *data, unsigned size)
{
    const unsigned char *end = data + size;
    unsigned length, count;
    if (!take_varint(&data, end, &length) || !length || length > 768 ||
        length > (unsigned)(end - data))
        return 0;
    const unsigned char *text = data;
    data += length;
    if (end - data < 17 || data[16] > 1)
        return 0;
    unsigned metadata = 17 + 256 * data[16];
    if ((unsigned)(end - data) < metadata)
        return 0;
    data += metadata;
    if (!take_varint(&data, end, &count) || count > 0x7fffffffu || end - data != 4)
        return 0;

    unsigned units = 0;
    unsigned char *out = message->text;
    const unsigned char *text_end = text + length;
    while (text != text_end) {
        unsigned value;
        if (!take_codepoint(&text, text_end, &value) || value < 32 || value == 127 || value == 0xa7)
            return 0;
        units += value > 0xffff ? 2 : 1;
        if (units > 256)
            return 0;
        if (value > 0xffff) {
            // NBT strings use Java's modified UTF-8, including surrogate pairs.
            value -= 0x10000;
            nbt_char(&out, 0xd800 | (value >> 10));
            value = 0xdc00 | (value & 1023);
        }
        nbt_char(&out, value);
    }
    message->size = (unsigned)(out - message->text);
    return 1;
}

long send_chat(struct connection *conn, const struct player *player, const struct chat_message *message)
{
    unsigned char data[3 + 19 + sizeof message->text + 1], *out = data;
    unsigned size = player->name_size + 3 + message->size;
    *out++ = 8;
    *out++ = size >> 8;
    *out++ = size;
    *out++ = '<';
    for (unsigned i = 0; i < player->name_size; ++i)
        *out++ = player->name[i];
    *out++ = '>';
    *out++ = ' ';
    for (unsigned i = 0; i < message->size; ++i)
        *out++ = message->text[i];
    *out++ = 0;
    return send_packet(conn, 124, data, (unsigned)(out - data));
}
