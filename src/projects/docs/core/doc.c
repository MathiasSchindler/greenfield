#include "doc.h"

static DocId id_read(const D8 *p) {
    return (DocId){doc_u32(p), doc_u32(p + 4), doc_u32(p + 8), doc_u32(p + 12)};
}

static void id_write(D8 *p, DocId id) {
    doc_put32(p, id.tick); doc_put32(p + 4, id.hi);
    doc_put32(p + 8, id.lo); doc_put32(p + 12, id.part);
}

static int id_order(DocId a, DocId b) {
    if (a.tick != b.tick) return a.tick > b.tick ? 1 : -1;
    if (a.hi != b.hi) return a.hi > b.hi ? 1 : -1;
    if (a.lo != b.lo) return a.lo > b.lo ? 1 : -1;
    return (a.part > b.part) - (a.part < b.part);
}

static D32 id_hash(DocId id) {
    D32 x = id.tick * 0x9e3779b1u ^ id.hi * 0x85ebca6bu ^ id.lo * 0xc2b2ae35u ^
            id.part * 0x27d4eb2du;
    x ^= x >> 16;
    x *= 0x7feb352du;
    return x ^ (x >> 15);
}

static D32 atom_slot(const Doc *d, DocId id) {
    const D32 mask = 2 * DOC_ATOMS - 1;
    D32 slot = id_hash(id) & mask;
    while (d->atom_index[slot] && id_order(d->atom[d->atom_index[slot]].id, id))
        slot = (slot + 1) & mask;
    return slot;
}

static D16 find(const Doc *d, DocId id) {
    if (!(id.tick || id.hi || id.lo || id.part)) return 0;
    D16 index = d->atom_index[atom_slot(d, id)];
    return index ? index : DOC_ATOMS + 1;
}

static D32 op_slot(const Doc *d, DocId id) {
    const D32 mask = 2 * DOC_OPS - 1;
    D32 slot = id_hash(id) & mask;
    while (d->op_index[slot] && id_order(d->operations[d->op_index[slot] - 1], id))
        slot = (slot + 1) & mask;
    return slot;
}

D32 doc_seen(const Doc *d, const D8 *p) {
    DocId key = {doc_u32(p), doc_u32(p + 4), doc_u32(p + 8), 0};
    return d->op_index[op_slot(d, key)];
}

static D32 scalar(const D8 *p, D32 left) {
    D8 c = p[0];
    if (c < 0x80) return c && c != '\r' ? 1 : 0;
    if (c < 0xc2 || c > 0xf4) return 0;
    D32 n = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (left < n) return 0;
    for (D32 i = 1; i < n; i++)
        if ((p[i] & 0xc0) != 0x80) return 0;
    if ((c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] >= 0xa0) ||
        (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90)) return 0;
    return n;
}

D32 doc_apply(Doc *d, const D8 *p, D32 len, int commit) {
    if (len < DOC_HEADER || len > DOC_PACKET) return DOC_BAD;
    DocId key = {doc_u32(p), doc_u32(p + 4), doc_u32(p + 8), 0};
    if (!key.tick || key.tick == (D32)-1 || !(key.hi || key.lo)) return DOC_BAD;
    D32 del = doc_u16(p + 28), bytes = doc_u16(p + 30);
    if (del > DOC_ATOMS || !(del || bytes) ||
        len != DOC_HEADER + del * DOC_ID + bytes) return DOC_BAD;
    D32 slot = op_slot(d, key);
    if (d->op_index[slot]) return DOC_DUP;
    DocId anchor = id_read(p + DOC_KEY);
    if (anchor.tick >= key.tick || (!bytes && (anchor.tick || anchor.hi || anchor.lo || anchor.part)))
        return DOC_BAD;
    D16 parent = find(d, anchor);
    if (parent > DOC_ATOMS) return DOC_MISSING;
    const D8 *deleted = p + DOC_HEADER;
    const D8 *text = deleted + del * DOC_ID;
    for (D32 i = 0; i < del; i++) {
        DocId id = id_read(deleted + i * DOC_ID);
        if (id.tick >= key.tick || !id.part) return DOC_BAD;
        if (find(d, id) > DOC_ATOMS) return DOC_MISSING;
    }
    D32 added = 0;
    for (D32 i = 0; i < bytes; added++) {
        D32 n = scalar(text + i, bytes - i);
        if (!n) return DOC_BAD;
        i += n;
    }
    if (d->count == DOC_OPS || added > DOC_ATOMS - d->used) return DOC_LIMIT;
    if (!commit) return DOC_OK;
    d->operations[d->count++] = key;
    d->op_index[slot] = (D16)d->count;
    if (d->clock < key.tick) d->clock = key.tick;
    for (D32 i = 0; i < del; i++) d->atom[find(d, id_read(deleted + i * DOC_ID))].dead = 1;
    for (D32 i = 0; i < bytes;) {
        D16 index = (D16)++d->used;
        DocAtom *a = &d->atom[index];
        key.part++;
        a->id = key;
        d->atom_index[atom_slot(d, key)] = index;
        a->parent = parent;
        D32 n = scalar(text + i, bytes - i);
        a->len = (D8)n;
        for (D32 j = 0; j < n; j++) a->bytes[j] = text[i + j];
        /* Newer siblings precede existing successor branches at the anchor. */
        D16 *link = &d->atom[parent].child;
        while (*link && id_order(d->atom[*link].id, key) > 0) link = &d->atom[*link].next;
        a->next = *link;
        *link = index;
        parent = index;
        i += n;
    }
    return DOC_OK;
}

static D16 next(const Doc *d, D16 i) {
    if (d->atom[i].child) return d->atom[i].child;
    for (; i; i = d->atom[i].parent)
        if (d->atom[i].next) return d->atom[i].next;
    return 0;
}

D32 doc_render(const Doc *d, D8 *utf8, D8 *ids) {
    D32 bytes = 0;
    for (D16 i = next(d, 0); i; i = next(d, i)) {
        const DocAtom *a = &d->atom[i];
        if (a->dead) continue;
        for (D32 j = 0; j < a->len; j++) utf8[bytes++] = a->bytes[j];
        if (ids) { id_write(ids, a->id); ids += DOC_ID; }
    }
    return bytes;
}

D32 doc_position(const Doc *d, const D8 *encoded) {
    D16 target = find(d, id_read(encoded));
    if (!target || target > DOC_ATOMS) return 0;
    D32 units = 0;
    for (D16 i = next(d, 0); i; i = next(d, i)) {
        const DocAtom *a = &d->atom[i];
        if (!a->dead) units += a->len == 4 ? 2u : 1u;
        if (i == target) break;
    }
    return units;
}
