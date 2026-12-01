#include "format.h"
#include "io.h"
#if defined(GREENFIELD_GUEST)
#include "kernel_boot.h"
#include "platform.h"
#elif defined(__APPLE__)
#include "darwin.h"
#define host_call darwin_call
enum { MAP_FILE = D_MMAP, SEEK_FILE = D_LSEEK, CLOSE_FILE = D_CLOSE };
#else
#include "linux.h"
#define host_call sys6
#if defined(__x86_64__)
enum { SEEK_FILE = 8 };
#else
enum { SEEK_FILE = 62 };
#endif
enum { MAP_FILE = SYS_MMAP, CLOSE_FILE = SYS_CLOSE };
#endif

enum { PROPERTY_BYTES = GND_KEYS * GND_KEY_BYTES, MAX_BLOCK = 512 * 1024, PREFIX_LISTS = 512 };
#define ID_LIMIT (1u << 24)

#ifdef GREENFIELD_GUEST
enum { DISK_SECTOR = 512, BLOCK_BYTES = 8192, CACHE_SLOTS = 256 };
typedef struct CachedBlock {
    usize tag;
    u8 data[BLOCK_BYTES];
} CachedBlock;
struct BlockCache {
    u64 reads, hits;
    CachedBlock blocks[CACHE_SLOTS];
};
static u32 media_inflight;

static bool media_read(u64 offset, void *out, usize len) {
    /* The guest read-only VirtIO profile offers two outstanding requests. */
    for (;;) {
        u32 n = load(&media_inflight);
        if (n >= 2) wait32(&media_inflight, n);
        else if (cas(&media_inflight, &n, n + 1)) break;
    }
    u8 *dst = out;
    bool ok = true;
    while (len) {
        usize slice = min_size(len, BOOT_BLOCK_MAX - (usize)(offset % DISK_SECTOR));
        BootBlockRead request = {.offset = offset, .buffer = dst, .size = slice};
        if (boot_call(BOOT_BLOCK_READ, (usize)&request, sizeof request) != (i64)slice) { ok = false; break; }
        dst += slice;
        offset += slice;
        len -= slice;
    }
    __atomic_sub_fetch(&media_inflight, 1, __ATOMIC_RELEASE);
    wake_one(&media_inflight);
    return ok;
}

static bool detail_read(const Index *idx, u64 offset, void *out, usize len) {
    u8 *dst = out;
    while (len) {
        usize block = (usize)offset / BLOCK_BYTES, start = block * BLOCK_BYTES;
        usize skip = (usize)offset - start, size = min_size(len, BLOCK_BYTES - skip);
        CachedBlock *entry = &idx->cache->blocks[(block ^ (block >> 8)) % CACHE_SLOTS];
        if (entry->tag != block + 1) {
            entry->tag = 0;
            idx->cache->reads++;
            if (!media_read(start, entry->data, min_size(BLOCK_BYTES, idx->detail_bytes - start))) return false;
            entry->tag = block + 1;
        } else idx->cache->hits++;
        memcpy(dst, entry->data + skip, size);
        offset += size;
        dst += size;
        len -= size;
    }
    return true;
}

u64 index_block_reads(const Index *idx) { return idx->cache ? idx->cache->reads : 0; }
u64 index_cache_hits(const Index *idx) { return idx->cache ? idx->cache->hits : 0; }

void index_share(Index *dst, const Index *src, Arena *arena) {
    *dst = *src;
    dst->cache = src->file ? 0 : new(arena, BlockCache);
}

static u8 *load_region(u64 offset, usize size) {
    usize reserve;
    if (!round_size(size, VM_GRANULE, &reserve)) die("gnd: invalid snapshot RAM reservation");
    u8 *region = vm_reserve(reserve);
    if (!region || !vm_commit(region, reserve)) die("gnd: cannot allocate snapshot RAM");
    if (!media_read(offset, region, size)) die("gnd: cannot load snapshot from block device");
    return region;
}
#endif

void index_open(Index *idx, const char *path, bool ram) {
#ifdef GREENFIELD_GUEST
    if (!text_equal(path, "snapshot.gnd")) die("gnd: expected the read-only snapshot device");
    i64 size = boot_call(BOOT_BLOCK_SIZE, 0, 0);
    if (size < GND_HEADER) die("gnd: read-only virtio snapshot device missing or unusable");
    u8 header[GND_HEADER];
    if (!media_read(0, header, sizeof header)) die("gnd: cannot read snapshot header");
    const u8 *p = header;
#else
    (void)ram;
    i64 fd = io_open_read(path);
    if (fd < 0) die_os("gnd: open snapshot", (u32)-fd);
    i64 size = host_call(SEEK_FILE, (u64)fd, 0, 2, 0, 0, 0);
    if (size < 0) die_os("gnd: seek snapshot", (u32)-size);
    if (size < GND_HEADER) die("gnd: truncated snapshot");
    i64 addr = host_call(MAP_FILE, 0, (u64)size, 1, 2, (u64)fd, 0);
    if (addr < 0) die_os("gnd: map read-only snapshot", (u32)-addr);
    if (host_call(CLOSE_FILE, (u64)fd, 0, 0, 0, 0, 0) < 0) die("gnd: snapshot close failed");
    const u8 *p = (const u8 *)(usize)addr;
#endif
    u64 version = le64(p + 8);
    if (le64(p) != GND_MAGIC || (version != GND_VERSION_LEGACY && version != GND_VERSION_COMPACT))
        die("gnd: unsupported snapshot format");
    bool compact = version == GND_VERSION_COMPACT;
    u64 records = le64(p + 16), partial = le64(p + 24), start = le64(p + 32), bytes = le64(p + 40);
    u64 post_count = le64(p + 56), docs = le64(p + 64), ids = le64(p + 72), id_count = le64(p + 80);
    u64 terms = le64(p + 88), term_count = le64(p + 96), strings = le64(p + 104);
    u64 strings_bytes = le64(p + 112), keys = le64(p + 120);
    if (!records || records > ID_LIMIT || partial > 1 || start < GND_HEADER || start % 8 ||
        start > (u64)size || bytes > (u64)size - start || bytes > 1ull << 32 ||
#ifdef GREENFIELD_GUEST
        (u64)size - start - bytes >= DISK_SECTOR ||
#else
        bytes != (u64)size - start ||
#endif
        le64(p + 48) || !post_count || post_count > 1u << 28 ||
        docs != ((post_count + 1) & ~1ull) * 4 || ids != docs + records * 24 ||
        id_count <= records || id_count > ID_LIMIT || !power_of_two((usize)id_count) ||
        terms != ids + id_count * 4 || !term_count || term_count > ID_LIMIT ||
        strings != terms + term_count * 16 || strings > bytes || strings_bytes > bytes - strings ||
        keys != strings + strings_bytes || keys > bytes || bytes - keys < PROPERTY_BYTES)
        die("gnd: invalid snapshot layout");
    u64 summary_offsets = keys + PROPERTY_BYTES, summaries = summary_offsets + records * 4;
    if ((!compact && summary_offsets != bytes) ||
        (compact && (summaries > bytes || bytes - summaries < 4)))
        die("gnd: invalid summary layout");
#ifdef GREENFIELD_GUEST
    if (ram && !compact) die("gnd: --ram requires a compact v2 snapshot");
    u64 begin = time_ns();
    const u8 *t = load_region(start, (usize)bytes);
    u64 load_ns = time_ns() - begin;
    const u8 *file = ram ? load_region(0, (usize)start) : 0;
#else
    const u8 *t = p + start, *file = p;
#endif
    *idx = (Index){.file = file, .table = t, .postings = t, .docs = t + docs, .ids = t + ids,
        .terms = t + terms, .strings = t + strings, .keys = t + keys, .detail_bytes = (usize)start,
        .index_bytes = (usize)bytes, .strings_bytes = (usize)strings_bytes,
        .summary_offsets = compact ? t + summary_offsets : 0, .summaries = compact ? t + summaries : 0,
        .summaries_bytes = compact ? (usize)(bytes - summaries) : 0,
        .count = (u32)records, .posting_count = (u32)post_count, .id_count = (u32)id_count,
        .term_count = (u32)term_count, .partial = partial != 0};
#ifdef GREENFIELD_GUEST
    if (!ram) {
        Arena *cache = arena_create(3 * MiB, 3 * MiB);
        if (!cache) die("gnd: cannot allocate block cache");
        idx->cache = new(cache, BlockCache);
    }
    idx->index_load_ns = load_ns;
#endif
}

bool id_read(Str text, u64 *out) {
    u64 id = 0;
    if (!text.n || text.n > 16 || text.p[0] < '0' || text.p[0] > '9') return false;
    for (usize i = 0; i < text.n; i++) {
        u8 c = (u8)text.p[i];
        u32 v = c >= '0' && c <= '9' ? (u32)(c - '0' + 1) : c == '-' ? 11 : c == 'X' || c == 'x' ? 12 : 0;
        if (!v) return false;
        id |= (u64)v << (i * 4);
    }
    *out = id;
    return true;
}

Str id_write(u64 id, char out[16]) {
    static const char digits[] = " 0123456789-X";
    usize n = 0;
    for (; id; id >>= 4) {
        u32 v = (u32)(id & 15);
        if (!v || v >= sizeof digits - 1) return (Str){0};
        out[n++] = digits[v];
    }
    return (Str){out, n};
}

u32 id_lookup(const Index *idx, u64 id) {
    u32 h = ((u32)id ^ (u32)(id >> 32)) * 0x9e3779b1u;
    u32 mask = idx->id_count - 1, slot = (h ^ (h >> 16)) & mask;
    for (u32 n = 0; n < idx->id_count; n++, slot = (slot + 1) & mask) {
        u32 row = le32(idx->ids + slot * 4u) - 1;
        if (row >= idx->count) break;
        if (le64(idx->docs + (usize)row * 24) == id) return row;
    }
    return idx->count;
}

typedef struct Cursor { const u8 *p, *end; u64 previous; } Cursor;

static u32 read_block(const Index *idx, u64 offset, Cursor *cursor, Arena *scratch) {
    if (offset < GND_HEADER || idx->detail_bytes < 12 || offset > idx->detail_bytes - 12) return GND_CORRUPT;
#ifdef GREENFIELD_GUEST
    u8 header[12];
    if (!idx->file && !detail_read(idx, offset, header, sizeof header)) return GND_IO;
    const u8 *p = idx->file ? idx->file + offset : header;
#else
    (void)scratch;
    const u8 *p = idx->file + offset;
#endif
    u32 len = le32(p + 8);
    if (len > MAX_BLOCK || len > idx->detail_bytes - offset - 12) return GND_CORRUPT;
    u64 prev = le64(p);
    if (prev >= offset) return GND_CORRUPT;
#ifdef GREENFIELD_GUEST
    const u8 *body = p + 12;
    if (!idx->file) {
        u8 *buffer = arena_alloc(scratch, len, 1);
        if (!detail_read(idx, offset + 12, buffer, len)) return GND_IO;
        body = buffer;
    }
#else
    const u8 *body = p + 12;
#endif
    *cursor = (Cursor){body, body + len, prev};
    return GND_OK;
}

static u32 read_summary(const Index *idx, u32 row, Cursor *cursor, Arena *scratch) {
    if (!idx->summaries)
        return read_block(idx, le64(idx->docs + (usize)row * 24 + 16), cursor, scratch);
    u32 offset = le32(idx->summary_offsets + (usize)row * 4);
    if (offset > idx->summaries_bytes - 4) return GND_CORRUPT;
    const u8 *p = idx->summaries + offset;
    u32 len = le32(p);
    if (len > MAX_BLOCK || len > idx->summaries_bytes - offset - 4) return GND_CORRUPT;
    *cursor = (Cursor){p + 4, p + 4 + len, 0};
    return GND_OK;
}

static bool get_field(const Index *idx, Cursor *cursor, Property *field, Arena *scratch) {
    const u8 *p = cursor->p;
    bool compact = idx->summaries != 0;
    if ((usize)(cursor->end - p) < (compact ? 4u : 8u)) return false;
    u32 flag = le32(p), key = compact ? flag & GND_FIELD_KEY_MASK : flag & 0x7fffffffu;
    u32 len = compact ? flag >> GND_FIELD_LENGTH_SHIFT : le32(p + 4);
    bool resource = (flag & (compact ? GND_FIELD_RESOURCE : 0x80000000u)) != 0;
    u32 code = compact ? (flag >> GND_FIELD_PREFIX_SHIFT) & 7u : 0;
    p += compact ? 4 : 8;
    if (key >= GND_KEYS || len > (usize)(cursor->end - p) || (code && !resource)) return false;
    const char *name = (const char *)idx->keys + key * GND_KEY_BYTES;
    usize n = 0;
    while (n < GND_KEY_BYTES && name[n]) n++;
    if (!n || n == GND_KEY_BYTES) return false;
    Str value = {(const char *)p, len};
    if (code) {
        Str prefix = gnd_prefixes[code];
        char *text = arena_alloc(scratch, prefix.n + len, 1);
        memcpy(text, prefix.p, prefix.n);
        memcpy(text + prefix.n, p, len);
        value = (Str){text, prefix.n + len};
    }
    *field = (Property){.key = {name, n}, .value = value, .resource = resource};
    cursor->p = p + len;
    return true;
}

static u32 lookup_label(const Index *idx, u32 row, Arena *scratch, Str *out) {
    Cursor cursor;
    u32 status = read_summary(idx, row, &cursor, scratch);
    if (status) return status;
    while (cursor.p < cursor.end) {
        Property field;
        if (!get_field(idx, &cursor, &field, scratch)) return GND_CORRUPT;
        if (begins(field.key, STR("preferredNameFor"))) {
            *out = field.value;
            break;
        }
    }
    return GND_OK;
}

static u32 add_fields(const Index *idx, Record *out, Cursor cursor, bool detail, u32 cap, Arena *scratch) {
    while (cursor.p < cursor.end) {
        Property field;
        if (!get_field(idx, &cursor, &field, scratch)) return GND_CORRUPT;
        if (begins(field.key, STR("preferredNameFor"))) {
            if (!out->label.n) out->label = field.value;
        } else if (equal(field.key, STR("type"))) field.value = gnd_type_name(field.value);
        else if (!detail) continue;
        if (!detail && !equal(field.key, STR("type"))) continue;
        // DNB descriptions overlap. Bound the total number of retained fields.
        bool duplicate = false;
        for (u32 i = 0; i < out->count; i++) {
            Property *old = &out->fields[i];
            if (old->resource == field.resource && equal(old->key, field.key) && equal(old->value, field.value)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        if (out->count == cap) return GND_TOO_LARGE;
        out->fields[out->count++] = field;
    }
    return GND_OK;
}

u32 index_record_at(const Index *idx, u32 row, bool detail, Record *out, Arena *scratch) {
    if (row >= idx->count) return GND_CORRUPT;
    const u8 *entry = idx->docs + (usize)row * 24;
    u64 id = le64(entry), summary = le64(entry + 16);
    char tmp[16];
    if (!id_write(id, tmp).n) return GND_CORRUPT;
    u32 cap = detail ? MAX_PROPERTIES : 64;
    *out = (Record){.id = id, .fields = arena_alloc_array(scratch, cap, sizeof(Property), _Alignof(Property))};
    Cursor cursor;
    u32 status = detail ? read_block(idx, summary, &cursor, scratch) : read_summary(idx, row, &cursor, scratch);
    if (status) return status;
    u64 previous = cursor.previous;
    status = add_fields(idx, out, cursor, detail, cap, scratch);
    if (!detail || status) return status;
    u32 blocks = 0, resolved = 0;
    for (u64 offset = le64(entry + 8); offset;) {
        if (++blocks > 128) return GND_TOO_LARGE;
        if (offset == summary) { offset = previous; continue; }
        status = read_block(idx, offset, &cursor, scratch);
        if (status) return status;
        status = add_fields(idx, out, cursor, true, cap, scratch);
        if (status) return status;
        offset = cursor.previous;
    }
    for (u32 i = 0; i < out->count; i++) {
        Property *f = &out->fields[i];
        if (!f->resource) continue;
        Str value = f->value;
        Str secure = STR("https://d-nb.info/gnd/"), plain = STR("http://d-nb.info/gnd/");
        if (begins(value, secure)) value = drop(value, secure.n);
        else if (begins(value, plain)) value = drop(value, plain.n);
        else continue;
        if (!id_read(value, &f->target) || resolved == 32) continue;
        u32 r = id_lookup(idx, f->target);
        if (r < idx->count) {
            status = lookup_label(idx, r, scratch, &f->target_label);
            if (status) return status;
        }
        resolved++;
    }
    return GND_OK;
}

typedef struct Range { u32 lo, end; } Range;
typedef struct Group { Range *ranges; u32 count, weight; } Group;

static bool term(const Index *idx, u32 i, Str *out) {
    const u8 *p = idx->terms + (usize)i * 16;
    u32 off = le32(p), len = le32(p + 4);
    if (!len || len > MAX_TERM_BYTES || off > idx->strings_bytes || len > idx->strings_bytes - off) return false;
    *out = (Str){(const char *)idx->strings + off, len};
    return true;
}

static u32 group(const Index *idx, Str word, bool prefix, Group *group) {
    u32 lo = 0, hi = idx->term_count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        Str key;
        if (!term(idx, mid, &key)) return GND_CORRUPT;
        int cmp = memcmp(key.p, word.p, min_size(key.n, word.n));
        if (cmp < 0 || (!cmp && key.n < word.n)) lo = mid + 1;
        else hi = mid;
    }
    for (; lo < idx->term_count; lo++) {
        Str key;
        if (!term(idx, lo, &key)) return GND_CORRUPT;
        if (!(prefix ? begins(key, word) : equal(key, word))) break;
        if (group->count == PREFIX_LISTS) return GND_BROAD;
        const u8 *p = idx->terms + (usize)lo * 16;
        u32 from = le32(p + 8), count = le32(p + 12);
        if (!count || from >= idx->posting_count || count > idx->posting_count - from) return GND_CORRUPT;
        group->ranges[group->count++] = (Range){from, from + count};
        group->weight += count;
        if (!prefix) break;
    }
    return GND_OK;
}

static u32 seek_row(const Index *idx, u32 lo, u32 hi, u32 target) {
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (le32(idx->postings + (usize)mid * 4) < target) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static u32 next_row(const Index *idx, Group *group, u32 target, u32 *budget) {
    u32 best = idx->count;
    for (u32 i = 0; i < group->count; i++) {
        if (!*budget) return best;
        --*budget;
        Range *r = &group->ranges[i];
        if (r->lo < r->end && le32(idx->postings + (usize)r->lo * 4) < target)
            r->lo = seek_row(idx, r->lo + 1, r->end, target);
        if (r->lo < r->end) {
            u32 row = le32(idx->postings + (usize)r->lo * 4);
            if (row < best) best = row;
        }
    }
    return best;
}

static u32 single_range(const Index *idx, Range range, u32 after, u32 limit, Hits *out) {
    u32 lo = after ? seek_row(idx, range.lo, range.end, after) : range.lo;
    for (; lo < range.end; lo++) {
        u32 row = le32(idx->postings + (usize)lo * 4);
        if (row >= idx->count || row < after) return GND_CORRUPT;
        if (out->count == limit) { out->next = after; break; }
        out->rows[out->count++] = row;
        after = row + 1;
    }
    return GND_OK;
}

typedef struct PrefixHead { u32 at, end, row; } PrefixHead;

static void sift_prefix(PrefixHead *heap, u32 count, u32 at, PrefixHead head) {
    for (u32 child = at * 2 + 1; child < count; child = at * 2 + 1) {
        if (child + 1 < count && heap[child + 1].row < heap[child].row) child++;
        if (head.row <= heap[child].row) break;
        heap[at] = heap[child];
        at = child;
    }
    heap[at] = head;
}

static __attribute__((noinline)) u32 prefix_page(const Index *idx, Group *group, u32 after,
                                                 u32 limit, Hits *out) {
    PrefixHead heap[PREFIX_LISTS];
    u32 count = 0, budget = 100000;
    for (u32 i = 0; i < group->count; i++) {
        Range range = group->ranges[i];
        u32 lo = after ? seek_row(idx, range.lo, range.end, after) : range.lo;
        if (lo == range.end) continue;
        u32 row = le32(idx->postings + (usize)lo * 4);
        if (row >= idx->count || row < after) return GND_CORRUPT;
        heap[count++] = (PrefixHead){lo, range.end, row};
    }
    for (u32 i = count / 2; i; i--) sift_prefix(heap, count, i - 1, heap[i - 1]);
    while (count) {
        if (!budget--) return GND_BROAD;
        PrefixHead head = heap[0];
        if (head.row >= after) {
            if (out->count == limit) { out->next = after; break; }
            out->rows[out->count++] = head.row;
            after = head.row + 1;
        }
        if (++head.at == head.end) head = heap[--count];
        else {
            u32 row = le32(idx->postings + (usize)head.at * 4);
            if (row >= idx->count || row <= head.row) return GND_CORRUPT;
            head.row = row;
        }
        if (count) sift_prefix(heap, count, 0, head);
    }
    return GND_OK;
}

u32 index_find(const Index *idx, const Words *words, u64 after, u64 id, u32 limit, bool prefix, Hits *out) {
    out->count = out->next = 0;
    if (after >= idx->count) return GND_OK;
    if (id && !after && !prefix) {
        u32 row = id_lookup(idx, id);
        if (row < idx->count) { out->rows[out->count++] = row; return GND_OK; }
    }
    Range ranges[PREFIX_LISTS + MAX_TERMS];
    Group groups[MAX_TERMS] = {0};
    u32 count = words->count, used = 0;
    for (u32 i = 0; i < count; i++) {
        Group next = {.ranges = ranges + used};
        Str word = {words->text[i], words->length[i]};
        u32 status = group(idx, word, prefix && i + 1 == count, &next);
        if (status) return status;
        if (!next.count) return GND_OK;
        used += next.count;
        u32 j = i;
        while (j && groups[j - 1].weight > next.weight) { groups[j] = groups[j - 1]; j--; }
        groups[j] = next;
    }
    if (count == 1)
        return groups[0].count == 1 ? single_range(idx, ranges[0], (u32)after, limit, out) :
            prefix_page(idx, &groups[0], (u32)after, limit, out);
    u32 sought = (u32)after, budget = 100000;
    while (sought < idx->count) {
        u32 candidate = next_row(idx, &groups[0], sought, &budget);
        if (!budget) return GND_BROAD;
        if (candidate == idx->count) break;
        sought = candidate;
        for (u32 i = 1; i < count && sought == candidate; i++) {
            sought = next_row(idx, &groups[i], candidate, &budget);
            if (!budget) return GND_BROAD;
        }
        if (sought != candidate) continue;
        if (out->count == limit) { out->next = out->rows[out->count - 1] + 1; break; }
        out->rows[out->count++] = candidate;
        sought++;
    }
    return GND_OK;
}

u32 index_search(const Index *idx, const Query *query, Hits *out) {
    u64 id = 0;
    if (!query->after && !query->prefix) (void)id_read(query->text, &id);
    return index_find(idx, &query->words, query->after, id, query->limit, query->prefix, out);
}
