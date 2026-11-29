#include "protocol.h"
#include "deflate.h"

int take_varint(const unsigned char **cursor, const unsigned char *end, unsigned *value)
{
    *value = 0;
    for (unsigned shift = 0; shift <= 28 && *cursor != end; shift += 7) {
        unsigned byte = *(*cursor)++;
        if (shift == 28 && byte > 15)
            break;
        *value |= (byte & 127) << shift;
        if (!(byte & 128))
            return 1;
    }
    return 0;
}

unsigned put_varint(unsigned char *out, unsigned value)
{
    unsigned size = 0;
    while (value >= 128) {
        out[size++] = (value & 127) | 128;
        value >>= 7;
    }
    out[size++] = value;
    return size;
}

static unsigned char *reserve_output(struct connection *conn, unsigned size)
{
    unsigned pending = conn->output_end - conn->output_start;
    if (size > OUTPUT_CAPACITY - pending)
        return 0;
    if (size > OUTPUT_CAPACITY - conn->output_end) {
        for (unsigned i = 0; i < pending; ++i)
            conn->output[i] = conn->output[conn->output_start + i];
        conn->output_start = 0;
        conn->output_end = pending;
    }
    unsigned char *out = conn->output + conn->output_end;
    conn->output_end += size;
    return out;
}

long send_frame(struct connection *conn, const unsigned char *frame, unsigned size)
{
    unsigned char *out = reserve_output(conn, size);
    if (!out)
        return QUEUE_FULL;
    for (unsigned i = 0; i < size; ++i)
        out[i] = frame[i];
    return COMPLETE;
}

long send_packet(struct connection *conn, unsigned id, const unsigned char *data, unsigned size)
{
    unsigned char header[10], packet_id[5], length[5];
    unsigned id_size = put_varint(packet_id, id);
    unsigned length_size = 0;
    if (conn->compression) {
        unsigned payload = id_size + size;
        length_size = put_varint(length, payload >= COMPRESSION_THRESHOLD ? payload : 0);
        if (payload >= COMPRESSION_THRESHOLD) {
            enum { MAX_OUT_PAYLOAD = 56 * 1024 };
            static unsigned char plain[MAX_OUT_PAYLOAD];
            static unsigned char compressed[MAX_OUT_PAYLOAD + MAX_OUT_PAYLOAD / 8 + 16];
            if (payload > sizeof plain)
                return QUEUE_FULL;
            for (unsigned i = 0; i < id_size; ++i)
                plain[i] = packet_id[i];
            for (unsigned i = 0; i < size; ++i)
                plain[id_size + i] = data[i];
            size = deflate_runs(compressed, plain, payload);
            data = compressed;
            id_size = 0;
        }
    }
    unsigned prefix = put_varint(header, length_size + id_size + size);
    unsigned char *out = reserve_output(conn, prefix + length_size + id_size + size);
    if (!out)
        return QUEUE_FULL;
    for (unsigned i = 0; i < prefix; ++i)
        *out++ = header[i];
    for (unsigned i = 0; i < length_size; ++i)
        *out++ = length[i];
    for (unsigned i = 0; i < id_size; ++i)
        *out++ = packet_id[i];
    for (unsigned i = 0; i < size; ++i)
        *out++ = data[i];
    return COMPLETE;
}
