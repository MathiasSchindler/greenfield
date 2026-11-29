#ifndef MC_HOTBAR_H
#define MC_HOTBAR_H

enum { HOTBAR_SLOTS = 9, PROFILE_BYTES = 16 };

void hotbar_load(const unsigned char *uuid, unsigned short *slots);
int hotbar_store(const unsigned char *uuid, const unsigned short *slots);

#endif
