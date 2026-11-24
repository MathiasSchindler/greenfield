#ifndef GREENFIELD_BOOT_IMAGE_H
#define GREENFIELD_BOOT_IMAGE_H

#define IMAGE_INITIAL 1
#define IMAGE_INIT_CHILD 2
#define IMAGE_NO_ARGS 4
#define IMAGE_SHUTDOWN 8
#define IMAGE_NET 16
#define IMAGE_NET_CONFIG 32
#define IMAGE_AP 64
#define IMAGE_BACKGROUND 128
#define IMAGE_QUERY_OWNER 256
#define IMAGE_QUERY_WORKER 512
#define IMAGE_BLOCK 1024
#define IMAGE_INPUT 2048
#define IMAGE_SCHED_BENCH 4096
#define IMAGE_RTL8168_TEST 8192
#define IMAGE_SSH_SERVER 16384
#define IMAGE_REMOTE 32768

#ifndef __ASSEMBLER__
#include "base.h"

typedef struct BootImage {
    const char *name;
    const u8 *start, *end;
    u64 flags;
} BootImage;

_Static_assert(sizeof(BootImage) == 32, "boot catalog entry layout");
extern const BootImage boot_images[], boot_images_end[];
#endif

#endif
