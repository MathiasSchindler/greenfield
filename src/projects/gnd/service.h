#ifndef GND_SERVICE_H
#define GND_SERVICE_H
#include "memory.h"

typedef struct Str { const char *p; usize n; } Str;
#define STR(s) ((Str){(s), sizeof(s) - 1})
static inline bool equal(Str a, Str b) { return a.n == b.n && (!a.n || !memcmp(a.p, b.p, a.n)); }
static inline bool begins(Str a, Str b) { return a.n >= b.n && (!b.n || !memcmp(a.p, b.p, b.n)); }
static inline Str drop(Str a, usize n) { return (Str){a.p + n, a.n - n}; }
static inline u32 le32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}
static inline u64 le64(const u8 *p) { return le32(p) | (u64)le32(p + 4) << 32; }

typedef struct BlockCache BlockCache;
typedef struct Index {
    const u8 *file, *table, *postings, *docs, *ids, *terms, *strings, *keys;
    const u8 *summary_offsets, *summaries;
    usize detail_bytes, index_bytes, strings_bytes, summaries_bytes;
    u32 count, posting_count, id_count, term_count;
    bool partial;
#ifdef GREENFIELD_GUEST
    BlockCache *cache;
    u64 index_load_ns;
#endif
} Index;

enum { MAX_HITS = 50, MAX_TERMS = 8, MAX_TERM_BYTES = 160, MAX_PROPERTIES = 2048 };
typedef struct Words {
    char text[MAX_TERMS][MAX_TERM_BYTES];
    u32 length[MAX_TERMS], count, last_chars;
} Words;
typedef struct Query {
    Words words;
    Str text;
    u64 after;
    u32 limit;
    bool prefix;
} Query;
typedef struct Hits {
    u32 rows[MAX_HITS], count, next;
} Hits;
typedef struct Property { Str key, value, target_label; u64 target; bool resource; } Property;
typedef struct Record { u64 id; Str label; Property *fields; u32 count; } Record;
enum { GND_OK, GND_CORRUPT, GND_BROAD, GND_TOO_LARGE, GND_IO };

bool gnd_utf8(Str text, usize *position, u32 *point);
typedef bool WordFn(void *ctx, Str word, u32 characters);
bool gnd_words(Str text, WordFn *word, void *ctx);
u32 gnd_compose(Str text, usize *position);
usize gnd_encode(u32 point, char out[4]);

void index_open(Index *idx, const char *path, bool ram);
#ifdef GREENFIELD_GUEST
void index_share(Index *dst, const Index *src, Arena *arena);
#endif
#ifdef GREENFIELD_GUEST
u64 index_block_reads(const Index *idx);
u64 index_cache_hits(const Index *idx);
#endif
bool id_read(Str text, u64 *id);
Str id_write(u64 id, char out[16]);
u32 id_lookup(const Index *idx, u64 id);
u32 index_search(const Index *idx, const Query *query, Hits *out);
u32 index_find(const Index *idx, const Words *words, u64 after, u64 id, u32 limit, bool prefix, Hits *out);
u32 index_record_at(const Index *idx, u32 row, bool detail, Record *out, Arena *scratch);

typedef struct Writer { char *bytes; usize len, cap; bool full; } Writer;
void append(Writer *w, Str data);
void number(Writer *w, u64 value);
void json_string(Writer *w, Str text);
void html_text(Writer *w, Str text);
void record_json(Writer *w, const Record *record, bool detail);
void page_begin(Writer *w, const Index *idx, Str title);
void page_end(Writer *w);
void page_form(Writer *w, const Query *query);
void page_hit(Writer *w, const Record *record);
void page_next(Writer *w, const Query *query, u32 next);
void page_record(Writer *w, const Record *record);
#endif
