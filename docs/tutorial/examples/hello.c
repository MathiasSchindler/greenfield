#include "base.h"

int tool_main(Ctx *c, int argc, char **argv) {
    (void)c;
    (void)argv;
    if (argc != 1) die("usage: tutorial_hello");
    static const char message[] = "hello without libc\n";
    write_all(1, message, sizeof message - 1);
    return 0;
}
