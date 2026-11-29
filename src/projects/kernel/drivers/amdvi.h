#ifndef GREENFIELD_AMDVI_H
#define GREENFIELD_AMDVI_H

#include "dma.h"

enum { AMDVI_MAX_DOMAINS = 4 };

typedef struct AmdDmaRegion {
    const u8 *start, *end;
    DmaDirection direction;
} AmdDmaRegion;

typedef struct AmdDmaDevice {
    u16 requester;
    usize regions;
    AmdDmaRegion region[2];
} AmdDmaDevice;

const char *amdvi_preflight(volatile u8 *mmio);
const char *amdvi_start(volatile u8 *mmio, u8 flags, const AmdDmaDevice *devices, usize count);
void amdvi_report_events(void);

#endif
