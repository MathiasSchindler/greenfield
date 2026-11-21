#include "doc.h"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static Doc left, right;
static D8 op[DOC_HEADER + DOC_ID + 8], left_text[DOC_TEXT], right_text[DOC_TEXT];
static D8 ids[DOC_ATOMS * DOC_ID];

static void header(D32 tick, D32 replica, D32 anchor, D32 removed, D32 bytes) {
    for (D32 i = 0; i < DOC_HEADER; i++) op[i] = 0;
    doc_put32(op, tick);
    doc_put32(op + 8, replica);
    if (anchor) {
        doc_put32(op + 12, 1);
        doc_put32(op + 20, 1);
        doc_put32(op + 24, anchor);
    }
    doc_put16(op + 28, removed);
    doc_put16(op + 30, bytes);
}

int check_core(void) {
    header(2, 1, 1, 0, 1);
    op[DOC_HEADER] = 'x';
    CHECK(doc_apply(&left, op, DOC_HEADER + 1, 1) == DOC_MISSING);

    static const D8 base[] = {'A', 0xf0, 0x9f, 0x99, 0x82, 0xe6, 0xbc, 0xa2};
    header(1, 1, 0, 0, sizeof base);
    for (D32 i = 0; i < sizeof base; i++) op[DOC_HEADER + i] = base[i];
    CHECK(doc_apply(&left, op, DOC_HEADER + sizeof base, 0) == DOC_OK && left.count == 0);
    CHECK(doc_apply(&left, op, DOC_HEADER + sizeof base, 1) == DOC_OK);
    CHECK(doc_apply(&right, op, DOC_HEADER + sizeof base, 1) == DOC_OK);
    CHECK(doc_render(&left, left_text, ids) == sizeof base);
    CHECK(doc_position(&left, ids + DOC_ID) == 3);

    header(2, 1, 1, 0, 1);
    op[DOC_HEADER] = 'x';
    CHECK(doc_apply(&left, op, DOC_HEADER + 1, 1) == DOC_OK);
    header(2, 2, 1, 0, 1);
    op[DOC_HEADER] = 'y';
    CHECK(doc_apply(&right, op, DOC_HEADER + 1, 1) == DOC_OK);
    CHECK(doc_apply(&left, op, DOC_HEADER + 1, 1) == DOC_OK);
    CHECK(doc_apply(&left, op, DOC_HEADER + 1, 1) == DOC_DUP);
    header(2, 1, 1, 0, 1);
    op[DOC_HEADER] = 'x';
    CHECK(doc_apply(&right, op, DOC_HEADER + 1, 1) == DOC_OK);

    header(3, 1, 0, 1, 0);
    for (D32 i = 0; i < DOC_ID; i++) op[DOC_HEADER + i] = ids[DOC_ID + i];
    CHECK(doc_apply(&left, op, DOC_HEADER + DOC_ID, 1) == DOC_OK);
    CHECK(doc_apply(&right, op, DOC_HEADER + DOC_ID, 1) == DOC_OK);
    CHECK(doc_position(&left, ids + DOC_ID) == 3);
    CHECK(doc_render(&left, left_text, 0) == 6 && doc_render(&right, right_text, 0) == 6);
    static const D8 merged[] = {'A', 'y', 'x', 0xe6, 0xbc, 0xa2};
    for (D32 i = 0; i < sizeof merged; i++)
        CHECK(left_text[i] == merged[i] && right_text[i] == merged[i]);

    header(4, 1, 0, 0, 1);
    op[DOC_HEADER] = 0xc0;
    CHECK(doc_apply(&left, op, DOC_HEADER + 1, 1) == DOC_BAD && left.count == 4);
    for (D32 i = 0; i < DOC_ID; i++) op[DOC_HEADER + i] = ids[DOC_ID + i];
    for (D32 i = left.count + 1; i <= DOC_OPS; i++) {
        header(i, 1, 0, 1, 0);
        CHECK(doc_apply(&left, op, DOC_HEADER + DOC_ID, 1) == DOC_OK);
    }
    CHECK(doc_apply(&left, op, DOC_HEADER + DOC_ID, 1) == DOC_DUP);
    header(DOC_OPS + 1, 1, 0, 1, 0);
    CHECK(doc_apply(&left, op, DOC_HEADER + DOC_ID, 1) == DOC_LIMIT);
    CHECK(doc_render(&left, left_text, 0) == sizeof merged);
    for (D32 i = 0; i < sizeof merged; i++) CHECK(left_text[i] == merged[i]);
    return 0;
}

#ifndef __wasm__
#include "base.h"
int tool_main(Ctx *c, int argc, char **argv) {
    (void)c; (void)argc; (void)argv;
    int n = check_core();
    if (n) {
        Out out = {0};
        out_text(&out, "docs core check failed at line ");
        out_u64(&out, (u32)n);
        out_char(&out, '\n');
        out_flush(&out, 2);
    }
    return n != 0;
}
#endif
