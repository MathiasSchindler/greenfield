#include "framebuffer.h"
#include <assert.h>
#include <string.h>

enum { WIDTH = 6 * CELL_W, HEIGHT = 3 * CELL_H, PITCH = WIDTH + 3 };
static u32 reference[HEIGHT * PITCH], cached[HEIGHT * PITCH];
static u8 cells[WIDTH / CELL_W * (HEIGHT / CELL_H)];

static void write_text(const char *text) {
    while (*text) framebuffer_byte((u8)*text++);
}

static void exercise(void) {
    write_text("HgjpY!\n12_456!\n1\r3\b?\n");
    write_text("12_456!abcdefghijk\n");
}

int main(void) {
    static const char early[] = "Start\nAbc";
    framebuffer_init(reference, WIDTH, HEIGHT, PITCH);
    write_text(early);
    exercise();
    framebuffer_init(cached, WIDTH, HEIGHT, PITCH);
    write_text(early);
    framebuffer_rebind(0);
    framebuffer_shadow(cells);
    write_text(early);
    framebuffer_rebind(cached);
    exercise();
    assert(!memcmp(reference, cached, sizeof reference));

    framebuffer_clear();
    write_text("1\n\n");
    framebuffer_init(reference, WIDTH, HEIGHT, PITCH);
    write_text("1\n\n");
    assert(!memcmp(reference, cached, sizeof reference));
}
