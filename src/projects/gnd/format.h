#ifndef GND_FORMAT_H
#define GND_FORMAT_H

#include "service.h"

enum {
    GND_HEADER = 128, GND_KEYS = 4096, GND_KEY_BYTES = 128,
    GND_VERSION_LEGACY = 1, GND_VERSION_COMPACT = 2,
    GND_FIELD_KEY_MASK = GND_KEYS - 1, GND_FIELD_RESOURCE = 1 << 12,
    GND_FIELD_PREFIX_SHIFT = 13, GND_FIELD_LENGTH_SHIFT = 16,
};
#define GND_MAGIC 0x003178444e474647ull
static const Str gnd_prefixes[] = {
    {0}, STR("https://d-nb.info/gnd/"), STR("http://d-nb.info/gnd/"),
    STR("https://d-nb.info/standards/elementset/gnd#"), STR("http://d-nb.info/standards/elementset/gnd#"),
    STR("https://d-nb.info/"), STR("http://d-nb.info/"), STR("http://creativecommons.org/publicdomain/zero/1.0/"),
};
_Static_assert(sizeof gnd_prefixes / sizeof gnd_prefixes[0] == 8, "field has three prefix bits");

static inline Str gnd_type_name(Str value) {
    for (usize i = value.n; i; i--) if (value.p[i - 1] == '#') return drop(value, i);
    return value;
}

#endif
