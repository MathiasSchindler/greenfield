#ifndef MC_CHAT_H
#define MC_CHAT_H

struct connection;
struct player;

enum { CHAT_MESSAGE = 9 };

struct chat_message {
    unsigned size;
    unsigned char text[768];
};

int parse_chat(struct chat_message *message, const unsigned char *data, unsigned size);
int take_codepoint(const unsigned char **in, const unsigned char *end, unsigned *rune);
long send_chat(struct connection *conn, const struct player *player, const struct chat_message *message);

#endif
