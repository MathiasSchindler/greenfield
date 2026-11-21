#ifndef GREENFIELD_DIAGNOSTICS_FORMAT_H
#define GREENFIELD_DIAGNOSTICS_FORMAT_H
#include "base.h"

#define DIAG_MAGIC 0x31474149444647ull
#define DIAG_VERSION 1u
#define DIAG_WORKER 0x574f524bu
#define DIAG_FINISH 0x444f4e45u
#define DIAG_BUCKETS 64u
#define DIAG_NO_RECORD 0xffffffffu
enum { DIAG_SYSCALL = 1, DIAG_SCOPE = 2 };
enum {
    DS_PAR_FOR, DS_PAR_BODY, DS_BOARD_RETIRE, DS_STREAM,
    DS_SOURCE, DS_MAP, DS_SINK, DS_COUNT
};
enum {
    DC_ARENA_ALLOC, DC_ARENA_RESET, DC_POOL_ALLOC, DC_POOL_FREE,
    DC_HEAP_ALLOC, DC_HEAP_FREE, DC_ALLOC_FAIL, DC_PAR_CLAIM,
    DC_CLAIM_MISS, DC_STREAM_CAS_MISS, DC_BOARD_SCAN, DC_COUNT
};

typedef struct DiagHeader {
    u64 magic;
    u32 version, record_size;
    u64 start_ns;
    u32 capacity, counters;
} DiagHeader;
typedef struct DiagCounter { u64 calls, units; } DiagCounter;
typedef struct DiagBlock {
    u32 magic, worker;
    u64 thread;
    u32 buckets, records;
    u64 dropped;
} DiagBlock;
typedef struct DiagBucket {
    u32 kind, code;
    u64 tag, calls, completed, units, errors, total_ns, max_ns;
} DiagBucket;
typedef struct DiagRecord {
    u64 start_ns, elapsed_ns, args[7];
    i64 result;
    u32 kind, code, complete, reserved;
} DiagRecord;
typedef struct DiagFooter {
    u32 magic;
    i32 status;
    u64 end_ns, workers;
} DiagFooter;

_Static_assert(sizeof(DiagHeader) == 32 && sizeof(DiagBlock) == 32, "diagnostic headers");
_Static_assert(sizeof(DiagRecord) == 96 && sizeof(DiagBucket) == 64, "diagnostic records");
_Static_assert(sizeof(DiagFooter) == 24, "diagnostic footer");
#endif
