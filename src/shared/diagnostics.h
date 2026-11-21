#ifndef GREENFIELD_DIAGNOSTICS_H
#define GREENFIELD_DIAGNOSTICS_H
#include "diagnostics_format.h"

#ifdef RT_DIAGNOSTICS
typedef struct DiagSpan {
    u64 start;
    u32 worker, bucket, record;
} DiagSpan;
__attribute__((noinline)) void diagnostics_init(char **env);
void diagnostics_worker(u32 worker);
__attribute__((noinline)) void diagnostics_finish(i32 status);
DiagSpan diagnostics_begin(u32 code, u32 worker, usize units, u64 tag);
void diagnostics_end(DiagSpan span, i64 result);
void diagnostics_count(u32 code, const void *owner, usize units);
#define DIAG_BEGIN(name, code, worker, units, tag) DiagSpan name = diagnostics_begin(code, worker, units, tag)
#define DIAG_END(name, result) diagnostics_end(name, result)
#define DIAG_COUNT(code, owner, units) diagnostics_count(code, owner, units)
#else
#define diagnostics_init(env) ((void)0)
#define diagnostics_worker(worker) ((void)0)
#define diagnostics_finish(status) ((void)0)
#define DIAG_BEGIN(name, code, worker, units, tag) ((void)0)
#define DIAG_END(name, result) ((void)0)
#define DIAG_COUNT(code, owner, units) ((void)0)
#endif
#define DIAG_CALLBACK(fn) ((u64)(usize)(fn) - (u64)(usize)tool_main)
#endif
