#include "convert.h"
#include "format.h"

enum { MAX_DOCS = 1u << 24, MAX_DICTIONARY = 1u << 24, MAX_PAIRS = 1u << 28,
       ID_SLOTS = 1u << 24, TERM_SLOTS = 1u << 25 };
typedef struct Vector { u8 *ptr; usize capacity, committed; } Vector;
typedef struct Doc { u64 id, head, summary; } Doc;
typedef struct Term { u32 text, len, first, count; } Term;
typedef struct Key { char name[GND_NAME]; } Key;
static Vector doc_memory, term_memory, pair_memory, strings, summary_rows, summaries;
static Doc *docs;
static Term *terms;
static u64 *pairs;
static u32 *ids, *term_ids, *summary_offsets;
static Key keys[GND_KEYS];
_Static_assert(sizeof(Key) == GND_KEY_BYTES && GND_VALUE == 65536, "snapshot field dimensions");
static u32 key_count, doc_count, doc, nterms, npairs, strings_len;
static usize descriptions;
static u8 body[512 * KiB], projection[512 * KiB];
static u32 body_size, projection_size, summaries_size;
static bool preferred, projected_name;

static void *reserve(Vector *v, usize capacity) {
    if (!round_size(capacity, VM_GRANULE, &v->capacity) || !(v->ptr = vm_reserve(v->capacity)))
        conversion_error("could not reserve index build memory");
    return v->ptr;
}

static void grow(Vector *v, usize need) {
    if (need <= v->committed) return;
    usize aligned;
    if (!round_size(need, VM_GRANULE, &aligned) || aligned > v->capacity ||
        !vm_commit(v->ptr + v->committed, aligned - v->committed))
        conversion_error("index build capacity exhausted");
    v->committed = aligned;
}

static void *array(usize bytes) {
    Vector v = {0};
    reserve(&v, bytes);
    grow(&v, bytes);
    return v.ptr;
}

static u32 id_hash(u64 id) {
    return ((u32)id ^ (u32)(id >> 32)) * 0x9e3779b1u;
}

static u32 hash(const u8 *text, usize len) {
    u32 h = 2166136261u;
    for (usize i = 0; i < len; i++) h = (h ^ text[i]) * 16777619u;
    return h;
}

static bool starts(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return false;
    return true;
}

void index_begin(void) {
    docs = reserve(&doc_memory, (usize)MAX_DOCS * sizeof *docs);
    terms = reserve(&term_memory, (usize)MAX_DICTIONARY * sizeof *terms);
    pairs = reserve(&pair_memory, (usize)MAX_PAIRS * sizeof *pairs);
    reserve(&strings, 512 * MiB);
    summary_offsets = reserve(&summary_rows, (usize)MAX_DOCS * sizeof *summary_offsets);
    reserve(&summaries, GiB);
    ids = array((usize)ID_SLOTS * sizeof *ids);
    term_ids = array((usize)TERM_SLOTS * sizeof *term_ids);
    u8 header[GND_HEADER] = {0};
    snapshot_write(header, sizeof header);
}

void index_record(const char *text) {
    u64 id = 0;
    for (usize i = 0; text[i]; i++) {
        u64 code = text[i] == '-' ? 11 : text[i] == 'X' ? 12 : (u64)(text[i] - '0' + 1);
        id |= code << (i * 4);
    }
    u32 slot = (id_hash(id) ^ (id_hash(id) >> 16)) & (ID_SLOTS - 1);
    while (ids[slot] && docs[ids[slot] - 1].id != id) slot = (slot + 1) & (ID_SLOTS - 1);
    if (!ids[slot]) {
        if (doc_count == ID_SLOTS * 7 / 8) conversion_error("too many authority records");
        grow(&doc_memory, ((usize)doc_count + 1) * sizeof *docs);
        grow(&summary_rows, ((usize)doc_count + 1) * sizeof *summary_offsets);
        docs[doc_count].id = id;
        ids[slot] = ++doc_count;
    }
    doc = ids[slot] - 1;
    body_size = projection_size = 0;
    preferred = projected_name = false;
}

static bool token(void *ctx, Str word, u32 characters) {
    (void)ctx;
    (void)characters;
    if (word.n > MAX_TERM_BYTES) return true;
    const u8 *text = (const u8 *)word.p;
    u32 len = (u32)word.n;
    u32 slot = hash(text, len) & (TERM_SLOTS - 1);
    while (term_ids[slot]) {
        const Term *term = &terms[term_ids[slot] - 1];
        if (term->len == len && !memcmp(strings.ptr + term->text, text, len)) break;
        slot = (slot + 1) & (TERM_SLOTS - 1);
    }
    if (!term_ids[slot]) {
        if (nterms == MAX_DICTIONARY) conversion_error("too many indexed terms");
        grow(&term_memory, ((usize)nterms + 1) * sizeof *terms);
        grow(&strings, (usize)strings_len + len);
        terms[nterms] = (Term){strings_len, len, 0, 0};
        memcpy(strings.ptr + strings_len, text, len);
        strings_len += len;
        term_ids[slot] = ++nterms;
    }
    if (npairs == MAX_PAIRS) conversion_error("too many term occurrences");
    grow(&pair_memory, ((usize)npairs + 1) * sizeof *pairs);
    pairs[npairs++] = ((u64)(term_ids[slot] - 1) << 32) | doc;
    return true;
}

static void pack_field(u8 *out, u32 *used, Str text, u32 flag) {
    if (text.n >= GND_VALUE || text.n + 4 > sizeof body - *used)
        conversion_error("authority description too large");
    u32 header = (u32)text.n << GND_FIELD_LENGTH_SHIFT | flag;
    memcpy(out + *used, &header, 4);
    memcpy(out + *used + 4, text.p, text.n);
    *used += (u32)text.n + 4;
}

void index_property(const char *name, const char *value, bool resource) {
    if (!*value || text_equal(name, "gndIdentifier")) return;
    bool primary = starts(name, "preferredNameFor");
    if (!resource && (primary || starts(name, "variantNameFor")) &&
        !gnd_words((Str){value, str_len(value)}, token, 0)) conversion_error("invalid UTF-8 label");
    preferred |= primary;
    u32 key = hash((const u8 *)name, str_len(name)) & GND_FIELD_KEY_MASK;
    while (keys[key].name[0] && !text_equal(keys[key].name, name)) key = (key + 1) & GND_FIELD_KEY_MASK;
    if (!keys[key].name[0]) {
        if (++key_count == GND_KEYS) conversion_error("too many RDF properties");
        memcpy(keys[key].name, name, str_len(name) + 1);
    }
    Str text = {value, str_len(value)};
    u32 flag = key | (resource ? GND_FIELD_RESOURCE : 0);
    bool type = text_equal(name, "type");
    if ((primary && !projected_name) || type) {
        pack_field(projection, &projection_size, type ? gnd_type_name(text) : text, flag);
        projected_name |= primary;
    }
    if (resource) {
        for (u32 i = 1; i < sizeof gnd_prefixes / sizeof gnd_prefixes[0]; i++) {
            Str prefix = gnd_prefixes[i];
            if (!begins(text, prefix)) continue;
            text = drop(text, prefix.n);
            flag |= i << GND_FIELD_PREFIX_SHIFT;
            break;
        }
    }
    pack_field(body, &body_size, text, flag);
}

void index_end_record(void) {
    Doc *r = &docs[doc];
    u64 offset = snapshot_offset();
    snapshot_write(&r->head, 8);
    snapshot_write(&body_size, 4);
    snapshot_write(body, body_size);
    // Keep the summary flag in the high bit: record offsets need not be aligned.
    if (!r->summary || (preferred && !(r->summary >> 63))) {
        r->summary = offset | ((u64)preferred << 63);
        grow(&summaries, (usize)summaries_size + 4 + projection_size);
        summary_offsets[doc] = summaries_size;
        memcpy(summaries.ptr + summaries_size, &projection_size, 4);
        memcpy(summaries.ptr + summaries_size + 4, projection, projection_size);
        summaries_size += 4 + projection_size;
    }
    r->head = offset;
    if (++descriptions % 1000000 == 0) {
        Out out = {0};
        out_text(&out, "gnd: read "); out_u64(&out, descriptions);
        out_text(&out, " descriptions\n"); out_flush(&out, 2);
    }
}

static void align8(void) {
    const u64 zero = 0;
    snapshot_write(&zero, (8 - snapshot_offset() % 8) % 8);
}

static void order_pairs(void) {
    u64 *other = array((usize)npairs * 8);
    static u32 positions[65536];
    for (u32 shift = 0; shift < 64; shift += 16) {
        memset(positions, 0, sizeof positions);
        for (u32 i = 0; i < npairs; i++) positions[(pairs[i] >> shift) & 65535]++;
        u32 total = 0;
        for (u32 i = 0; i < 65536; i++) {
            u32 count = positions[i];
            positions[i] = total;
            total += count;
        }
        for (u32 i = 0; i < npairs; i++) other[positions[(pairs[i] >> shift) & 65535]++] = pairs[i];
        u64 *prev = pairs;
        pairs = other;
        other = prev;
    }
}

static bool less(u32 a, u32 b) {
    const Term *x = &terms[a], *y = &terms[b];
    int cmp = memcmp(strings.ptr + x->text, strings.ptr + y->text, min_size(x->len, y->len));
    return cmp ? cmp < 0 : x->len < y->len;
}

static u32 *order_terms(void) {
    u32 *a = array((usize)nterms * 4), *b = array((usize)nterms * 4);
    for (u32 i = 0; i < nterms; i++) a[i] = i;
    for (u32 width = 1; width < nterms; width *= 2) {
        for (u32 i = 0; i < nterms; i += width * 2) {
            u32 j = i, mid = (u32)min_size(i + width, nterms), k = mid;
            u32 end = (u32)min_size(i + width * 2, nterms);
            for (u32 dest = i; dest < end; dest++)
                b[dest] = k == end || (j < mid && less(a[j], a[k])) ? a[j++] : a[k++];
        }
        u32 *prev = a;
        a = b;
        b = prev;
    }
    return a;
}

void index_finish(bool partial) {
    if (!doc_count || !npairs) conversion_error("snapshot contains no searchable authority records");
    Out progress = {0};
    out_text(&progress, "gnd: building postings for "); out_u64(&progress, doc_count);
    out_text(&progress, " distinct records\n"); out_flush(&progress, 2);
    order_pairs();
    align8();
    u64 index = snapshot_offset();
    u32 postings = 0;
    for (u32 i = 0; i < npairs; i++) {
        if (i && pairs[i] == pairs[i - 1]) continue;
        u32 term = (u32)(pairs[i] >> 32), row = (u32)pairs[i];
        Term *t = &terms[term];
        if (!t->count) t->first = postings;
        t->count++;
        postings++;
        snapshot_write(&row, 4);
    }
    align8();
    u64 docs_offset = snapshot_offset() - index;
    for (u32 i = 0; i < doc_count; i++) docs[i].summary &= ~(1ull << 63);
    snapshot_write(docs, (usize)doc_count * sizeof *docs);
    // Shrink the served ID table for small snapshots.
    u32 cap = 16;
    while (cap < doc_count + doc_count / 3 + 1) cap *= 2;
    memset(ids, 0, (usize)cap * 4);
    for (u32 i = 0; i < doc_count; i++) {
        u32 h = id_hash(docs[i].id), slot = (h ^ (h >> 16)) & (cap - 1);
        while (ids[slot]) slot = (slot + 1) & (cap - 1);
        ids[slot] = i + 1;
    }
    u64 ids_offset = snapshot_offset() - index;
    snapshot_write(ids, (usize)cap * 4);
    u64 terms_offset = snapshot_offset() - index;
    u32 *ordered = order_terms();
    for (u32 i = 0; i < nterms; i++) snapshot_write(&terms[ordered[i]], sizeof(Term));
    u64 strings_offset = snapshot_offset() - index;
    snapshot_write(strings.ptr, strings_len);
    u64 keys_offset = snapshot_offset() - index;
    snapshot_write(keys, sizeof keys);
    snapshot_write(summary_offsets, (usize)doc_count * 4);
    snapshot_write(summaries.ptr, summaries_size);
    u64 header[GND_HEADER / 8] = {
        GND_MAGIC, GND_VERSION_COMPACT, doc_count, partial, index, snapshot_offset() - index,
        0, postings, docs_offset, ids_offset, cap, terms_offset, nterms,
        strings_offset, strings_len, keys_offset,
    };
    snapshot_header(header, sizeof header);
    Out out = {0};
    out_text(&out, "gnd: published "); out_u64(&out, doc_count);
    out_text(&out, " records, "); out_u64(&out, nterms);
    out_text(&out, " terms, "); out_u64(&out, postings);
    out_text(&out, " postings\n"); out_flush(&out, 2);
}
