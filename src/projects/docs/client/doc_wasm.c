#include "doc.h"

static Doc doc;
static D8 input[DOC_PACKET], text[DOC_TEXT], ids[DOC_ATOMS * DOC_ID];

D8 *edit_input(void) { return input; }
D8 *edit_text(void) { return text; }
D8 *edit_ids(void) { return ids; }
D32 edit_max(void) { return DOC_PACKET; }
D32 edit_clock(void) { return doc.clock; }
D32 edit_render(void) { return doc_render(&doc, text, ids); }
D32 edit_apply(D32 size) { return doc_apply(&doc, input, size, 1); }
D32 edit_position(void) { return doc_position(&doc, input); }
