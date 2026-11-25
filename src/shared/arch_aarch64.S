#ifdef _WIN32
#define AARCH64_ENTRY(name) .text; .p2align 2; .globl name; name:
AARCH64_ENTRY(__chkstk)
    hint #34
    // Windows passes the frame size in 16-byte units in x15.
    mov x16, sp
    lsl x17, x15, #4
.Lprobe_stack:
    cmp x17, #4096
    b.lo .Lprobe_last
    sub x16, x16, #4096
    ldr xzr, [x16]
    sub x17, x17, #4096
    cbnz x17, .Lprobe_stack
    ret
.Lprobe_last:
    sub x16, x16, x17
    ldr xzr, [x16]
    ret
#else
#define AARCH64_ENTRY(name) .section .text.name,"ax",@progbits; .globl name; .hidden name; name:
.section .text._start,"ax",@progbits
.globl _start
.hidden _start
_start:
    hint #34
    mov x29, #0
    mov x30, #0
    mov x19, sp
    bl runtime_relocate
    cbnz w0, .Lstart_ready
    bl runtime_bootstrap_failure
    brk #1
.Lstart_ready:
    mov x0, x19
    bl runtime_entry
    brk #1

.section .text.thread_clone,"ax",@progbits
.globl thread_clone
.hidden thread_clone
thread_clone:
    hint #34
    mov x8, #435
    svc #0
    cbnz x0, .Lclone_return
    mov x29, #0
    ldp x1, x0, [sp], #16
    blr x1
    brk #1
.Lclone_return:
    ret
#endif

AARCH64_ENTRY(recover_save)
    hint #34
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
    stp d8, d9, [x0, #104]
    stp d10, d11, [x0, #120]
    stp d12, d13, [x0, #136]
    stp d14, d15, [x0, #152]
    mov w0, #0
    ret

AARCH64_ENTRY(recover_jump)
    hint #34
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x9, [x0, #96]
    ldp d8, d9, [x0, #104]
    ldp d10, d11, [x0, #120]
    ldp d12, d13, [x0, #136]
    ldp d14, d15, [x0, #152]
    mov sp, x9
    mov w0, #1
    ret

AARCH64_ENTRY(memcpy)
    hint #34
    mov x3, x0
    cmp x2, #32
    b.lo .Lcopy_tail
.Lcopy_loop:
    ldp q0, q1, [x1], #32
    stp q0, q1, [x3], #32
    sub x2, x2, #32
    cmp x2, #32
    b.hs .Lcopy_loop
.Lcopy_tail:
    cbz x2, .Lcopy_done
.Lcopy_byte:
    ldrb w4, [x1], #1
    strb w4, [x3], #1
    subs x2, x2, #1
    b.ne .Lcopy_byte
.Lcopy_done:
    ret

AARCH64_ENTRY(memmove)
    hint #34
    cmp x0, x1
    b.ls memcpy
    sub x3, x0, x1
    cmp x3, x2
    b.hs memcpy
    add x3, x0, x2
    add x1, x1, x2
.Lmove_byte:
    ldrb w4, [x1, #-1]!
    strb w4, [x3, #-1]!
    subs x2, x2, #1
    b.ne .Lmove_byte
    ret

AARCH64_ENTRY(memset)
    hint #34
    mov x3, x0
    dup v0.16b, w1
    cmp x2, #32
    b.lo .Lset_tail
.Lset_loop:
    stp q0, q0, [x3], #32
    sub x2, x2, #32
    cmp x2, #32
    b.hs .Lset_loop
.Lset_tail:
    cbz x2, .Lset_done
.Lset_byte:
    strb w1, [x3], #1
    subs x2, x2, #1
    b.ne .Lset_byte
.Lset_done:
    ret

AARCH64_ENTRY(memcmp)
    hint #34
    mov x3, x0
    mov w0, #0
    cbz x2, .Lcomp_done
.Lcomp_loop:
    ldrb w4, [x3], #1
    ldrb w5, [x1], #1
    subs w0, w4, w5
    b.ne .Lcomp_done
    subs x2, x2, #1
    b.ne .Lcomp_loop
    mov w0, #0
.Lcomp_done:
    ret

#ifndef _WIN32
.section .note.gnu.property,"a",@note
.p2align 3
.long 4, 16, 5
.asciz "GNU"
.long 0xc0000000, 4, 3, 0
.section .note.GNU-stack,"",@progbits
#endif
