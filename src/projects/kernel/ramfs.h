#ifndef GREENFIELD_KERNEL_RAMFS_H
#define GREENFIELD_KERNEL_RAMFS_H

#include "kernel_boot.h"

i64 ram_open(const char name[BOOT_WORD], bool truncate);
i64 ram_list(usize slot, char name[BOOT_WORD]);
i64 ram_read(BootFile *file);
i64 ram_store(const BootFile *file, usize len);
i64 ram_remove(const char name[BOOT_WORD]);
i64 ram_write(u32 file, const u8 *bytes, usize len);

#endif
