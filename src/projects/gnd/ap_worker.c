#include "ap.h"

BOOT_MAIN void _start(const BootQuery *command) {
    GndApQuery q;
    memcpy(&q, command->input, sizeof q);
    if (command->operation != GND_AP_SEARCH || command->offset || !q.words.count ||
        q.words.count > MAX_TERMS || !q.limit || q.limit > MAX_HITS || q.prefix > 1 ||
        !q.records || q.records > (1u << 24) || !q.term_count || q.term_count > (1u << 24) ||
        !power_of_two(q.id_count) || q.id_count > (1u << 24) || q.id_count <= q.records ||
        !q.posting_count || q.posting_count > (1u << 28) ||
        q.docs != (((u64)q.posting_count + 1) & ~1ull) * 4 ||
        q.ids != q.docs + (u64)q.records * 24 || q.terms != q.ids + (u64)q.id_count * 4 ||
        q.strings != q.terms + (u64)q.term_count * 16 ||
        (u64)q.strings + q.strings_size > command->length) boot_exit(2);
    for (u32 i = 0; i < q.words.count; i++)
        if (!q.words.length[i] || q.words.length[i] > MAX_TERM_BYTES) boot_exit(2);
    const u8 *t = (const u8 *)(usize)BOOT_QUERY_SNAPSHOT;
    Index idx = {.table = t, .postings = t, .docs = t + q.docs, .ids = t + q.ids,
        .terms = t + q.terms, .strings = t + q.strings, .strings_bytes = q.strings_size,
        .count = q.records, .posting_count = q.posting_count, .id_count = q.id_count,
        .term_count = q.term_count};
    GndApResult result = {0};
    result.status = index_find(&idx, &q.words, q.after, q.id, q.limit, q.prefix != 0, &result.hits);
    boot_call(BOOT_QUERY_DONE, (usize)&result, sizeof result);
    boot_exit(3);
}
