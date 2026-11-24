#ifndef GREENFIELD_VIRTIO_BLK_H
#define GREENFIELD_VIRTIO_BLK_H

#include "base.h"

i64 virtio_blk_size(void);
int virtio_blk_slot(void);
i64 virtio_blk_read(usize offset, u8 *dst, usize size);

#endif
