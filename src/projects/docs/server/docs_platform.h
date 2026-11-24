#ifndef GREENFIELD_DOCS_PLATFORM_H
#define GREENFIELD_DOCS_PLATFORM_H

#include "base.h"

extern const char docs_usage[];
extern const char *const docs_journal_warning;
extern const bool docs_tls_timing;

void docs_tls_paths(int argc, char **argv, int *index, const char **chain, const char **key);
void docs_prepare_tls(Ctx *ctx);
void docs_platform_health(Out *out);
bool docs_platform_net_metrics(Out *out, const u8 *path, usize size);

#endif
