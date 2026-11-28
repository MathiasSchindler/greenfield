#ifndef GREENFIELD_VIRTIO_BLK_H
#define GREENFIELD_VIRTIO_BLK_H

#include "base.h"

i64 virtio_blk_size(void);
int virtio_blk_slot(void);
struct VmSpace;
i64 virtio_blk_read(const struct VmSpace *vm, usize offset, usize dst, usize size);

#endif
