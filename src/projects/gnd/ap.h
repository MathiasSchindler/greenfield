#ifndef GND_AP_H
#define GND_AP_H

#include "kernel_boot.h"
#include "service.h"

enum { GND_AP_SEARCH = 1 };
typedef struct GndApQuery {
    u64 after, id;
    u32 docs, ids, terms, strings, strings_size;
    u32 records, id_count, term_count, posting_count, limit, prefix;
    Words words;
} GndApQuery;

typedef struct GndApResult { u32 status; Hits hits; } GndApResult;
_Static_assert(sizeof(GndApQuery) <= BOOT_QUERY_INPUT_MAX, "search fits in the AP command");
_Static_assert(sizeof(GndApResult) <= BOOT_QUERY_OUTPUT_MAX, "row IDs fit in the AP result");

#endif
