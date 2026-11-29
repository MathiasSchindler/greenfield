#include "dma.h"
#include "kernel.h"
#include "vm.h"
#include "pci.h"
#ifdef UEFI_AMDVI
#include "drivers/amdvi.h"
#endif

bool dma_alloc(DmaBuffer *buffer, usize size) {
    if (buffer->cpu || !size || size > PHYS_LOW_LIMIT) panic("invalid DMA allocation");
    usize pages = (size + PAGE - 1) / PAGE;
    u64 *cpu = vm_alloc_dma_pages(pages);
    if (!cpu) return false;
    *buffer = (DmaBuffer){.cpu = (u8 *)cpu, .physical = (usize)cpu, .size = size, .pages = pages};
    return true;
}

bool dma_map(DmaBuffer *buffer, const PciDevice *dev, DmaDirection direction) {
    if (!buffer->cpu || buffer->direction != DMA_UNMAPPED ||
        direction < DMA_TO_DEVICE || direction > DMA_BIDIRECTIONAL)
        panic("invalid DMA mapping request");
#ifdef UEFI_AMDVI
    u16 requester = pci_requester(dev);
    if (!amdvi_map(requester, buffer->physical, buffer->pages, direction)) return false;
    buffer->requester = requester;
#else
    (void)dev;
#endif
    buffer->device = buffer->physical;
    buffer->direction = direction;
    return true;
}

u64 dma_address(const DmaBuffer *buffer, usize offset, usize size) {
    if (buffer->direction == DMA_UNMAPPED || !size || offset > buffer->size || size > buffer->size - offset)
        panic("invalid DMA address range");
    return buffer->device + offset;
}

void dma_unmap(DmaBuffer *buffer, bool stopped) {
    if (buffer->direction == DMA_UNMAPPED) panic("DMA buffer is not mapped");
#ifdef UEFI_AMDVI
    amdvi_unmap(buffer->requester, buffer->physical, buffer->pages);
#endif
    if (!stopped) {
        vm_release_dma_pages((u64 *)buffer->cpu, buffer->pages, false);
        *buffer = (DmaBuffer){0};
    } else {
        buffer->device = 0;
        buffer->direction = DMA_UNMAPPED;
    }
}

void dma_free(DmaBuffer *buffer) {
    if (!buffer->cpu || buffer->direction != DMA_UNMAPPED) panic("invalid DMA buffer release");
    vm_release_dma_pages((u64 *)buffer->cpu, buffer->pages, true);
    *buffer = (DmaBuffer){0};
}

void dma_release(DmaBuffer *buffer, bool stopped) {
    if (buffer->direction != DMA_UNMAPPED) dma_unmap(buffer, stopped);
    if (buffer->cpu) dma_free(buffer);
}
