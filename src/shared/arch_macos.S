.section __TEXT,__text,regular,pure_instructions
.globl __start
.p2align 2
__start:
    hint #34
    mov x29, #0
    add x2, x1, x0, lsl #3
    add x2, x2, #8
    bl _runtime_entry
    brk #1

.globl _darwin_thread_entry
.p2align 2
_darwin_thread_entry:
    hint #34
    mov x29, #0
    mov x0, x3
    blr x2
    brk #1

.globl _darwin_workqueue_entry
_darwin_workqueue_entry:
    hint #34
    brk #1

.globl _recover_save
.p2align 2
_recover_save:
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

.globl _recover_jump
.p2align 2
_recover_jump:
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

.globl _memcpy
.p2align 2
_memcpy:
    hint #34
    add x4, x1, x2
    add x5, x0, x2
    cmp x2, #16
    b.lo Lcopy_small
    cmp x2, #32
    b.hi Lcopy_over32
    ldr q0, [x1]
    ldur q1, [x4, #-16]
    str q0, [x0]
    stur q1, [x5, #-16]
    ret
Lcopy_over32:
    cmp x2, #64
    b.hi Lcopy_over64
    ldp q0, q1, [x1]
    ldp q2, q3, [x4, #-32]
    stp q0, q1, [x0]
    stp q2, q3, [x5, #-32]
    ret
Lcopy_over64:
    cmp x2, #128
    b.hi Lcopy_large
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    ldp q4, q5, [x4, #-64]
    ldp q6, q7, [x4, #-32]
    stp q0, q1, [x0]
    stp q2, q3, [x0, #32]
    stp q4, q5, [x5, #-64]
    stp q6, q7, [x5, #-32]
    ret
Lcopy_small:
    cmp x2, #8
    b.lo Lcopy_under8
    ldr x6, [x1]
    ldur x7, [x4, #-8]
    str x6, [x0]
    stur x7, [x5, #-8]
    ret
Lcopy_under8:
    cmp x2, #4
    b.lo Lcopy_under4
    ldr w6, [x1]
    ldur w7, [x4, #-4]
    str w6, [x0]
    stur w7, [x5, #-4]
    ret
Lcopy_under4:
    cbz x2, Lcopy_done
    lsr x3, x2, #1
    ldrb w6, [x1]
    ldrb w7, [x1, x3]
    ldurb w8, [x4, #-1]
    strb w6, [x0]
    strb w7, [x0, x3]
    sturb w8, [x5, #-1]
Lcopy_done:
    ret
Lcopy_large:
    // Keep the tail before overlapping forward moves can overwrite its source.
    mov x7, x2
    ldp q16, q17, [x4, #-64]
    ldp q18, q19, [x4, #-32]
    ldr q20, [x1]
    neg x6, x0
    and x6, x6, #15
    add x3, x0, x6
    add x1, x1, x6
    sub x2, x2, x6
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    str q20, [x0]
    stp q0, q1, [x3]
    stp q2, q3, [x3, #32]
    add x1, x1, #64
    add x3, x3, #64
    sub x2, x2, #64
    cmp x2, #128
    b.ls Lcopy_remainder
    sub x6, x4, x5
    cmp x6, x7
    b.lo Lcopy_loop
    cmp x7, #20, lsl #12
    b.ls Lcopy_temporal
    cmp x7, #32, lsl #12
    b.hs Lcopy_stream
    b Lcopy_loop
Lcopy_temporal:
    cmp x2, #256
    b.lo Lcopy_loop
.p2align 4
Lcopy_bulk:
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    ldp q4, q5, [x1, #64]
    ldp q6, q7, [x1, #96]
    ldp q20, q21, [x1, #128]
    ldp q22, q23, [x1, #160]
    ldp q24, q25, [x1, #192]
    ldp q26, q27, [x1, #224]
    stp q0, q1, [x3]
    stp q2, q3, [x3, #32]
    stp q4, q5, [x3, #64]
    stp q6, q7, [x3, #96]
    stp q20, q21, [x3, #128]
    stp q22, q23, [x3, #160]
    stp q24, q25, [x3, #192]
    stp q26, q27, [x3, #224]
    add x1, x1, #256
    add x3, x3, #256
    sub x2, x2, #256
    cmp x2, #256
    b.hs Lcopy_bulk
    cmp x2, #128
    b.ls Lcopy_remainder
.p2align 4
Lcopy_loop:
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    stp q0, q1, [x3]
    stp q2, q3, [x3, #32]
    add x1, x1, #64
    add x3, x3, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hi Lcopy_loop
    b Lcopy_last
Lcopy_remainder:
    cmp x2, #64
    b.ls Lcopy_last
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    stp q0, q1, [x3]
    stp q2, q3, [x3, #32]
Lcopy_last:
    stp q16, q17, [x5, #-64]
    stp q18, q19, [x5, #-32]
    ret
.p2align 4
Lcopy_stream:
    ldnp q0, q1, [x1]
    ldnp q2, q3, [x1, #32]
    ldnp q4, q5, [x1, #64]
    ldnp q6, q7, [x1, #96]
    stnp q0, q1, [x3]
    stnp q2, q3, [x3, #32]
    stnp q4, q5, [x3, #64]
    stnp q6, q7, [x3, #96]
    add x1, x1, #128
    add x3, x3, #128
    sub x2, x2, #128
    cmp x2, #128
    b.hi Lcopy_stream
    b Lcopy_remainder

.globl _memmove
.p2align 2
_memmove:
    hint #34
    cmp x2, #128
    b.ls Lmove_copy
    cmp x0, x1
    b.eq Lmove_done
    sub x3, x0, x1
    cmp x3, x2
    b.hs Lmove_copy
    ldp q16, q17, [x1]
    ldp q18, q19, [x1, #32]
    add x3, x0, x2
    add x1, x1, x2
    cmp x2, #256
    b.lo Lmove_loop
    ldur q20, [x1, #-16]
    mov x4, x3
    and x6, x3, #15
    sub x3, x3, x6
    sub x1, x1, x6
    sub x2, x2, x6
    // Capture the aligned block before the tail store for sub-vector overlap.
    ldp q0, q1, [x1, #-128]
    ldp q2, q3, [x1, #-96]
    ldp q4, q5, [x1, #-64]
    ldp q6, q7, [x1, #-32]
    stur q20, [x4, #-16]
    stp q0, q1, [x3, #-128]
    stp q2, q3, [x3, #-96]
    stp q4, q5, [x3, #-64]
    stp q6, q7, [x3, #-32]
    sub x1, x1, #128
    sub x3, x3, #128
    sub x2, x2, #128
    cmp x2, #128
    b.ls Lmove_tail
.p2align 4
Lmove_loop:
    ldp q6, q7, [x1, #-32]
    ldp q4, q5, [x1, #-64]
    ldp q2, q3, [x1, #-96]
    ldp q0, q1, [x1, #-128]
    stp q6, q7, [x3, #-32]
    stp q4, q5, [x3, #-64]
    stp q2, q3, [x3, #-96]
    stp q0, q1, [x3, #-128]
    sub x1, x1, #128
    sub x3, x3, #128
    sub x2, x2, #128
    cmp x2, #128
    b.hi Lmove_loop
Lmove_tail:
    cmp x2, #64
    b.ls Lmove_first
    ldp q0, q1, [x1, #-64]
    ldp q2, q3, [x1, #-32]
    stp q0, q1, [x3, #-64]
    stp q2, q3, [x3, #-32]
Lmove_first:
    stp q16, q17, [x0]
    stp q18, q19, [x0, #32]
Lmove_done:
    ret
Lmove_copy:
    b _memcpy

.globl _bzero
.p2align 2
_bzero:
    hint #34
    mov x2, x1
    mov x1, #0
    b _memset

.globl _memset
.p2align 2
_memset:
    hint #34
    add x5, x0, x2
    dup v0.16b, w1
    cmp x2, #16
    b.lo Lset_small
    cmp x2, #32
    b.hi Lset_over32
    str q0, [x0]
    stur q0, [x5, #-16]
    ret
Lset_over32:
    cmp x2, #64
    b.hi Lset_over64
    stp q0, q0, [x0]
    stp q0, q0, [x5, #-32]
    ret
Lset_over64:
    cmp x2, #128
    b.hi Lset_large
    stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    stp q0, q0, [x5, #-64]
    stp q0, q0, [x5, #-32]
    ret
Lset_small:
    fmov x4, d0
    cmp x2, #8
    b.lo Lset_under8
    str x4, [x0]
    stur x4, [x5, #-8]
    ret
Lset_under8:
    cmp x2, #4
    b.lo Lset_under4
    str w4, [x0]
    stur w4, [x5, #-4]
    ret
Lset_under4:
    cbz x2, Lset_done
    lsr x3, x2, #1
    strb w1, [x0]
    strb w1, [x0, x3]
    sturb w1, [x5, #-1]
Lset_done:
    ret
Lset_large:
    mov x3, x0
    and w4, w1, #255
    cbnz w4, Lset_temporal
    cmp x2, #48, lsl #12
    b.lo Lset_temporal
    mrs x4, dczid_el0
    tbnz x4, #4, Lset_temporal
    and w4, w4, #15
    cmp w4, #4
    b.eq Lset_zva64
    cmp w4, #5
    b.ne Lset_temporal
    mov x4, #128
    b Lset_zva
Lset_zva64:
    mov x4, #64
Lset_zva:
    stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    stp q0, q0, [x0, #64]
    stp q0, q0, [x0, #96]
    sub x6, x4, #1
    add x3, x0, x4
    bic x3, x3, x6
    sub x2, x5, x3
Lset_zva_loop:
    dc zva, x3
    add x3, x3, x4
    sub x2, x2, x4
    cmp x2, x4
    b.hs Lset_zva_loop
    b Lset_last
Lset_temporal:
    cmp x2, #1024
    b.lo Lset_loop
    stp q0, q0, [x0]
    stp q0, q0, [x0, #32]
    stp q0, q0, [x0, #64]
    stp q0, q0, [x0, #96]
    add x3, x0, #128
    and x3, x3, #-128
    sub x2, x5, x3
    cmp x2, #48, lsl #12
    b.hs Lset_loop
.p2align 4
Lset_bulk:
    stp q0, q0, [x3]
    stp q0, q0, [x3, #32]
    stp q0, q0, [x3, #64]
    stp q0, q0, [x3, #96]
    stp q0, q0, [x3, #128]
    stp q0, q0, [x3, #160]
    stp q0, q0, [x3, #192]
    stp q0, q0, [x3, #224]
    add x3, x3, #256
    sub x2, x2, #256
    cmp x2, #256
    b.hs Lset_bulk
    cmp x2, #128
    b.ls Lset_last
Lset_loop:
    stp q0, q0, [x3]
    stp q0, q0, [x3, #32]
    stp q0, q0, [x3, #64]
    stp q0, q0, [x3, #96]
    add x3, x3, #128
    sub x2, x2, #128
    cmp x2, #128
    b.hi Lset_loop
Lset_last:
    stp q0, q0, [x5, #-128]
    stp q0, q0, [x5, #-96]
    stp q0, q0, [x5, #-64]
    stp q0, q0, [x5, #-32]
    ret

.globl _memcmp
.p2align 2
_memcmp:
    hint #34
    mov x3, x0
    mov w0, #0
    cbz x2, Lcomp_done
    cmp x3, x1
    b.eq Lcomp_done
    cmp x2, #64
    b.lo Lcomp_words
Lcomp_vectors:
    ldp q0, q1, [x3]
    ldp q2, q3, [x3, #32]
    ldp q4, q5, [x1]
    ldp q6, q7, [x1, #32]
    eor v0.16b, v0.16b, v4.16b
    eor v1.16b, v1.16b, v5.16b
    eor v2.16b, v2.16b, v6.16b
    eor v3.16b, v3.16b, v7.16b
    orr v0.16b, v0.16b, v1.16b
    orr v2.16b, v2.16b, v3.16b
    orr v0.16b, v0.16b, v2.16b
    umaxv b0, v0.16b
    umov w6, v0.b[0]
    cbnz w6, Lcomp_words
    add x3, x3, #64
    add x1, x1, #64
    sub x2, x2, #64
    cmp x2, #64
    b.hs Lcomp_vectors
Lcomp_words:
    cmp x2, #8
    b.lo Lcomp_tail
Lcomp_word_loop:
    ldr x4, [x3], #8
    ldr x5, [x1], #8
    eor x6, x4, x5
    cbnz x6, Lcomp_different
    sub x2, x2, #8
    cmp x2, #8
    b.hs Lcomp_word_loop
Lcomp_tail:
    cbz x2, Lcomp_done
Lcomp_loop:
    ldrb w4, [x3], #1
    ldrb w5, [x1], #1
    subs w0, w4, w5
    b.ne Lcomp_done
    subs x2, x2, #1
    b.ne Lcomp_loop
    mov w0, #0
Lcomp_done:
    ret
Lcomp_different:
    rbit x6, x6
    clz x6, x6
    and x6, x6, #-8
    lsr x4, x4, x6
    lsr x5, x5, x6
    and w4, w4, #255
    and w5, w5, #255
    sub w0, w4, w5
    ret

.subsections_via_symbols
