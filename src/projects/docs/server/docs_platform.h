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
#ifdef GREENFIELD_DOCS_BENCH_TRACE
void docs_platform_dispatch(u64 received_at);
void docs_platform_probe_header(Out *out, u64 handle, u32 id, u64 received_at, u64 dispatched_at);
#endif

#endif
