#include "docs_platform.h"

const char docs_usage[] = "usage: docs_server EXISTING_LOG [PORT] [--batch|--adaptive] [--tls CHAIN.der KEY.der]";
const char *const docs_journal_warning = 0;
const bool docs_tls_timing = false;

void docs_tls_paths(int argc, char **argv, int *index, const char **chain, const char **key) {
    if (argc - *index <= 2) die(docs_usage);
    *chain = argv[++*index];
    *key = argv[++*index];
}

void docs_prepare_tls(Ctx *ctx) { (void)ctx; }
void docs_platform_health(Out *out) { (void)out; }

bool docs_platform_net_metrics(Out *out, const u8 *path, usize size) {
    (void)out; (void)path; (void)size;
    return false;
}
