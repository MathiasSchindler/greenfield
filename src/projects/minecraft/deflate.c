#include "deflate.h"

struct bit_writer {
    unsigned char *out;
    unsigned bits, count;
};

static void emit(struct bit_writer *writer, unsigned bits, unsigned count)
{
    writer->bits |= bits << writer->count;
    writer->count += count;
    while (writer->count >= 8) {
        *writer->out++ = writer->bits;
        writer->bits >>= 8;
        writer->count -= 8;
    }
}

static void symbol(struct bit_writer *writer, unsigned value)
{
    unsigned code, count;
    if (value < 144) {
        code = 0x30 + value;
        count = 8;
    } else if (value < 256) {
        code = 0x190 + value - 144;
        count = 9;
    } else if (value < 280) {
        code = value - 256;
        count = 7;
    } else {
        code = 0xc0 + value - 280;
        count = 8;
    }
    unsigned reversed = 0;
    for (unsigned i = 0; i < count; ++i) {
        reversed = (reversed << 1) | (code & 1);
        code >>= 1;
    }
    emit(writer, reversed, count);
}

static void repeat(struct bit_writer *writer, unsigned length)
{
    static const unsigned short base[] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35,
        43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    unsigned i = sizeof base / sizeof base[0] - 1;
    while (length < base[i])
        --i;
    symbol(writer, 257 + i);
    if (i >= 8 && i != 28)
        emit(writer, length - base[i], (i - 4) / 4);
    emit(writer, 0, 5); // Distance 1: repeated bytes use the preceding byte.
}

unsigned deflate_runs(unsigned char *out, const unsigned char *data, unsigned size)
{
    out[0] = 0x78;
    out[1] = 0x01;
    struct bit_writer writer = { .out = out + 2 };
    emit(&writer, 3, 3); // One final fixed-Huffman DEFLATE block.
    unsigned a = 1, b = 0;
    for (unsigned i = 0; i < size;) {
        unsigned run = 1;
        if (i && data[i] == data[i - 1]) {
            while (run < 258 && run < size - i && data[i + run] == data[i])
                ++run;
        }
        if (run >= 3)
            repeat(&writer, run);
        else {
            for (unsigned j = 0; j < run; ++j)
                symbol(&writer, data[i + j]);
        }
        for (unsigned j = 0; j < run; ++j) {
            a += data[i];
            if (a >= 65521)
                a -= 65521;
            b += a;
            if (b >= 65521)
                b -= 65521;
        }
        i += run;
    }
    symbol(&writer, 256);
    if (writer.count)
        *writer.out++ = writer.bits;
    *writer.out++ = b >> 8;
    *writer.out++ = b;
    *writer.out++ = a >> 8;
    *writer.out++ = a;
    return (unsigned)(writer.out - out);
}
