#ifndef GREENFIELD_KERNEL_BLOCK_H
#define GREENFIELD_KERNEL_BLOCK_H

#include "kernel_boot.h"

i64 block_size(void);
void block_shutdown(void);
u8 block_pci_driver(u8 bus, u8 slot, u8 function);
struct VmSpace;
i64 block_read(const struct VmSpace *vm, usize offset, usize dst, usize size);
i64 block_submit(const struct VmSpace *vm, const BootBlockSubmit *req);
i64 block_collect(const struct VmSpace *vm, const BootBlockCollect *req);
void block_detach(const struct VmSpace *vm);
#ifdef GREENFIELD_DOCS_NVME
bool block_permitted(const struct VmSpace *vm);
i64 block_claim(const struct VmSpace *vm);
#endif

#endif
