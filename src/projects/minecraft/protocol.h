#ifndef MC_PROTOCOL_H
#define MC_PROTOCOL_H

#include "base.h"

enum { COMPLETE = 1, CLOSED = 0, MALFORMED = 2, WRITE_CLOSED = 3, QUEUE_FULL = 4 };
enum { MAX_PACKET = 2047, OUTPUT_CAPACITY = 40 * 1024, PROTOCOL_VERSION = 777 };
enum { COMPRESSION_THRESHOLD = MAX_PACKET + 1 };

struct connection {
    u64 handle;
    unsigned input_size, output_start, output_end;
    int compression;
    unsigned char input[MAX_PACKET + 4];
    unsigned char output[OUTPUT_CAPACITY];
};

int take_varint(const unsigned char **cursor, const unsigned char *end, unsigned *value);
unsigned put_varint(unsigned char *out, unsigned value);
long send_packet(struct connection *conn, unsigned id, const unsigned char *data, unsigned size);
long send_frame(struct connection *conn, const unsigned char *frame, unsigned size);

#endif
