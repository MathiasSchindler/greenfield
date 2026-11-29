#include "hotbar.h"
#include "base.h"

typedef struct Hotbar {
    u8 uuid[PROFILE_BYTES];
    u16 slots[HOTBAR_SLOTS];
} Hotbar;

static Hotbar profiles[128];
static usize count;

static usize find(const u8 *uuid)
{
    usize index = 0;
    while (index < count && memcmp(profiles[index].uuid, uuid, PROFILE_BYTES))
        ++index;
    return index;
}

void hotbar_load(const u8 *uuid, u16 *slots)
{
    usize index = find(uuid);
    if (index != count)
        memcpy(slots, profiles[index].slots, sizeof profiles[index].slots);
}

int hotbar_store(const u8 *uuid, const u16 *slots)
{
    usize index = find(uuid);
    if (index == sizeof profiles / sizeof profiles[0]) {
        warn("minecraft: hotbar profile limit reached; change was not saved");
        return 0;
    }
    if (index == count) {
        memcpy(profiles[index].uuid, uuid, PROFILE_BYTES);
        ++count;
    }
    memcpy(profiles[index].slots, slots, sizeof profiles[index].slots);
    return 1;
}
