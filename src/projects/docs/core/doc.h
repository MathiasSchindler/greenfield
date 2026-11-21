#ifndef GREENFIELD_DOC_H
#define GREENFIELD_DOC_H

typedef __UINT8_TYPE__ D8;
typedef __UINT16_TYPE__ D16;
typedef __UINT32_TYPE__ D32;

enum {
    DOC_ATOMS = 16384, DOC_OPS = 32768, DOC_ID = 16, DOC_KEY = 12,
    DOC_HEADER = 32, DOC_TEXT = 4 * DOC_ATOMS,
    DOC_INSERT_BYTES = 65535,
    DOC_PACKET = DOC_HEADER + DOC_ID * DOC_ATOMS + DOC_INSERT_BYTES
};
enum { DOC_OK, DOC_DUP, DOC_BAD, DOC_MISSING, DOC_LIMIT };

typedef struct DocId { D32 tick, hi, lo, part; } DocId;
typedef struct DocAtom {
    DocId id;
    D16 parent, child, next;
    D8 bytes[4], len, dead;
} DocAtom;
typedef struct Doc {
    DocAtom atom[DOC_ATOMS + 1];  /* Index zero is the root. */
    DocId operations[DOC_OPS];
    D16 atom_index[2 * DOC_ATOMS], op_index[2 * DOC_OPS];
    D32 used, count, clock;
} Doc;
_Static_assert(DOC_ATOMS + 1 < 65536 && DOC_OPS < 65536, "document indexes fit in D16");

static inline D32 doc_u16(const D8 *p) { return (D32)p[0] << 8 | p[1]; }
static inline D32 doc_u32(const D8 *p) { return doc_u16(p) << 16 | doc_u16(p + 2); }
static inline void doc_put16(D8 *p, D32 n) { p[0] = (D8)(n >> 8); p[1] = (D8)n; }
static inline void doc_put32(D8 *p, D32 n) { doc_put16(p, n >> 16); doc_put16(p + 2, n); }

D32 doc_seen(const Doc *d, const D8 *key);
D32 doc_apply(Doc *d, const D8 *op, D32 len, int commit);
D32 doc_render(const Doc *d, D8 *utf8, D8 *ids);
D32 doc_position(const Doc *d, const D8 *id);

#endif
