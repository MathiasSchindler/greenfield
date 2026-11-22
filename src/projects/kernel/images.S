#include "boot_image.h"

.macro program name, build, flags:vararg
    .pushsection .boot_images,"a",@progbits
    .balign 8
.Limage\@:
    .incbin "\name\().user.elf"
.Lend\@:
    .popsection
    .pushsection .rodata.boot_names,"a",@progbits
.Lname\@:
    .asciz "\name"
    .popsection
    .quad .Lname\@, .Limage\@, .Lend\@, (\flags)
.endm

.section .rodata.boot_catalog,"a",@progbits
.balign 8
.globl boot_images, boot_images_end
boot_images:
#define PROGRAM(name, build, flags, usage) program name, build, flags
#include "programs.inc"
#undef PROGRAM
boot_images_end:

.section .note.GNU-stack,"",@progbits
