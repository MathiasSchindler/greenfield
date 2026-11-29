#ifndef GREENFIELD_KERNEL_DMA_H
#define GREENFIELD_KERNEL_DMA_H

#include "base.h"

typedef enum DmaDirection {
    DMA_UNMAPPED = 0, DMA_TO_DEVICE = 1, DMA_FROM_DEVICE = 2,
    DMA_BIDIRECTIONAL = DMA_TO_DEVICE | DMA_FROM_DEVICE
} DmaDirection;

typedef struct DmaBuffer {
    u8 *cpu;
    u64 physical, device;
    usize size, pages;
    DmaDirection direction;
    u16 requester;
} DmaBuffer;

bool dma_alloc(DmaBuffer *buffer, usize size);
struct PciDevice;
bool dma_map(DmaBuffer *buffer, const struct PciDevice *dev, DmaDirection direction);
u64 dma_address(const DmaBuffer *buffer, usize offset, usize size);
void dma_unmap(DmaBuffer *buffer, bool stopped);
void dma_free(DmaBuffer *buffer);
void dma_release(DmaBuffer *buffer, bool stopped);

#endif
