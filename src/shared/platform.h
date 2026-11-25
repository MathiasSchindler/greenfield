#ifndef GREENFIELD_PLATFORM_H
#define GREENFIELD_PLATFORM_H
#include "base.h"

void wait32(u32 *addr, u32 expected);
void wake_one(u32 *addr);
void wake_all(u32 *addr);
bool thread_start(void (*entry)(void *), void *arg);
u32 platform_width(void);
u64 platform_thread_id(void);
int platform_random_bytes(u8 *out, usize len);
i64 platform_read_stdin(void *buf, usize size);
bool platform_stdin_ready(void);
#ifdef _WIN32
void platform_require_pipe_stdin(void);
#endif
u64 platform_unix_seconds(void);

#endif
