#include "framebuffer.h"

enum { CELL_W = 8, CELL_H = 12, GLYPH_TOP = 2, GLYPH_ROWS = 9 };
static volatile u32 *pixels;
static u32 cols, rows, pitch, x, y;
static const u32 ink = 0xeeeeee, paper = 0x181818;

/* Five-bit rows, with two rows below the baseline for descenders. */
static const u8 uppercase[26][GLYPH_ROWS] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30},
    {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},
    {14,4,4,4,4,4,14},      {7,2,2,2,2,18,12},
    {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17},
    {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30},   {31,4,4,4,4,4,4},
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4},
    {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4},     {31,1,2,4,8,16,31},
};
static const u8 lowercase[26][GLYPH_ROWS] = {
    {0,0,14,1,15,17,15},       {16,16,30,17,17,17,30},
    {0,0,14,17,16,17,14},      {1,1,15,17,17,17,15},
    {0,0,14,17,31,16,14},      {6,9,8,28,8,8,8},
    {0,0,15,17,17,17,15,1,14}, {16,16,30,17,17,17,17},
    {4,0,12,4,4,4,14},         {2,0,6,2,2,2,2,18,12},
    {16,16,18,20,24,20,18},     {12,4,4,4,4,4,14},
    {0,0,26,21,21,21,21},      {0,0,30,17,17,17,17},
    {0,0,14,17,17,17,14},      {0,0,30,17,17,17,30,16,16},
    {0,0,15,17,17,17,15,1,1},  {0,0,22,25,16,16,16},
    {0,0,15,16,14,1,30},       {0,8,28,8,8,9,6},
    {0,0,17,17,17,19,13},      {0,0,17,17,17,10,4},
    {0,0,17,17,21,21,10},      {0,0,17,10,4,10,17},
    {0,0,17,17,17,17,15,1,14}, {0,0,31,2,4,8,31},
};
static const u8 digits[10][GLYPH_ROWS] = {
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14},
};
static const u8 marks[127][GLYPH_ROWS] = {
    ['!'] = {4,4,4,4,4,0,4},      ['"'] = {10,10,10},
    ['#'] = {10,10,31,10,31,10,10}, ['$'] = {4,15,20,14,5,30,4},
    ['%'] = {17,2,4,8,16,17,0},   ['&'] = {12,18,20,8,21,18,13},
    ['\''] = {4,4,8},             ['('] = {2,4,8,8,8,4,2},
    [')'] = {8,4,2,2,2,4,8},      ['*'] = {0,21,14,31,14,21},
    ['+'] = {0,4,4,31,4,4},        [','] = {0,0,0,0,0,4,8},
    ['-'] = {0,0,0,31},            ['.'] = {0,0,0,0,0,0,4},
    ['/'] = {1,1,2,4,8,16,16},    [':'] = {0,0,4,0,0,4},
    [';'] = {0,0,4,0,0,4,8},      ['<'] = {1,2,4,8,4,2,1},
    ['='] = {0,0,31,0,31},        ['>'] = {16,8,4,2,4,8,16},
    ['?'] = {14,17,1,2,4,0,4},    ['@'] = {14,17,23,21,23,16,14},
    ['['] = {14,8,8,8,8,8,14},    ['\\'] = {16,16,8,4,2,1,1},
    [']'] = {14,2,2,2,2,2,14},    ['^'] = {4,10,17},
    ['_'] = {0,0,0,0,0,0,31},     ['`'] = {8,4},
    ['{'] = {6,4,4,8,4,4,6},      ['|'] = {4,4,4,4,4,4,4},
    ['}'] = {12,4,4,2,4,4,12},    ['~'] = {0,0,9,22},
};

static void clear(u32 first, u32 last) {
    for (u32 row = first; row < last; row++)
        for (u32 col = 0; col < cols * CELL_W; col++) pixels[(usize)row * pitch + col] = paper;
}

void framebuffer_clear(void) {
    x = y = 0;
    if (pixels) clear(0, rows * CELL_H);
}

void framebuffer_init(volatile u32 *address, u32 width, u32 height, u32 stride) {
    pixels = address;
    cols = width / CELL_W;
    rows = height / CELL_H;
    pitch = stride;
    framebuffer_clear();
}

void framebuffer_rebind(volatile u32 *address) {
    pixels = address;
}

static void next_row(void) {
    x = 0;
    if (++y < rows) return;
    y = rows - 1;
    for (u32 row = 0; row < y * CELL_H; row++)
        for (u32 col = 0; col < cols * CELL_W; col++)
            pixels[(usize)row * pitch + col] = pixels[(usize)(row + CELL_H) * pitch + col];
    clear(y * CELL_H, rows * CELL_H);
}

void framebuffer_byte(u8 byte) {
    if (!pixels) return;
    if (byte == '\n') { next_row(); return; }
    if (byte == '\r') { x = 0; return; }
    if (byte == '\b') { if (x) x--; return; }
    if (byte < ' ') return;
    if (x == cols) next_row();
    const u8 *glyph = byte >= 'A' && byte <= 'Z' ? uppercase[byte - 'A'] :
                      byte >= 'a' && byte <= 'z' ? lowercase[byte - 'a'] :
                      byte >= '0' && byte <= '9' ? digits[byte - '0'] : marks[byte < 127 ? byte : '?'];
    for (u32 row = 0; row < CELL_H; row++)
        for (u32 col = 0; col < CELL_W; col++) {
            bool dot = row >= GLYPH_TOP && row < GLYPH_TOP + GLYPH_ROWS &&
                       col >= 1 && col <= 5 && (glyph[row - GLYPH_TOP] & (1u << (5 - col)));
            pixels[(usize)(y * CELL_H + row) * pitch + x * CELL_W + col] = dot ? ink : paper;
        }
    x++;
}
