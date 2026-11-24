.section .text.crypto_aes128_encrypt_block,"ax",@progbits
.globl crypto_aes128_encrypt_block
.type crypto_aes128_encrypt_block,@function
crypto_aes128_encrypt_block:
    movdqa .Lshuffle(%rip), %xmm2
    movdqu (%rsi), %xmm0
    movdqu (%rdi), %xmm1
    pshufb %xmm2, %xmm1
    pxor %xmm1, %xmm0
    .set offset, 16
    .rept 9
    movdqu offset(%rdi), %xmm1
    pshufb %xmm2, %xmm1
    aesenc %xmm1, %xmm0
    .set offset, offset + 16
    .endr
    movdqu 160(%rdi), %xmm1
    pshufb %xmm2, %xmm1
    aesenclast %xmm1, %xmm0
    movdqu %xmm0, (%rdx)
    ret
.size crypto_aes128_encrypt_block, .-crypto_aes128_encrypt_block
.balign 16
.Lshuffle:
    .byte 3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12

.section .text.crypto_ghash_mul,"ax",@progbits
.globl crypto_ghash_mul
.type crypto_ghash_mul,@function
.macro reverse_bits vector
    movdqa \vector, %xmm4
    psrlw $4, %xmm4
    pand %xmm2, %xmm4
    pand %xmm2, \vector
    movdqa %xmm3, %xmm5
    pshufb \vector, %xmm5
    psllw $4, %xmm5
    movdqa %xmm3, \vector
    pshufb %xmm4, \vector
    por %xmm5, \vector
.endm
crypto_ghash_mul:
    # GHASH's first wire bit is the constant coefficient. Reverse bits within each byte.
    movdqa .Lmask(%rip), %xmm2
    movdqa .Lreverse(%rip), %xmm3
    movdqu (%rdi), %xmm0
    movdqu (%rsi), %xmm1
    reverse_bits %xmm0
    reverse_bits %xmm1
    movdqa %xmm0, %xmm4
    movdqa %xmm0, %xmm5
    movdqa %xmm0, %xmm6
    pclmulqdq $0x00, %xmm1, %xmm0
    pclmulqdq $0x11, %xmm1, %xmm4
    pclmulqdq $0x01, %xmm1, %xmm5
    pclmulqdq $0x10, %xmm1, %xmm6
    pxor %xmm5, %xmm6
    movdqa %xmm6, %xmm5
    pslldq $8, %xmm6
    psrldq $8, %xmm5
    pxor %xmm6, %xmm0
    pxor %xmm5, %xmm4
    # Replace x^128 by x^7+x^2+x+1, folding the overflow once more.
    mov $0x87, %eax
    movd %eax, %xmm1
    movdqa %xmm4, %xmm5
    pclmulqdq $0x00, %xmm1, %xmm4
    pclmulqdq $0x01, %xmm1, %xmm5
    movdqa %xmm5, %xmm6
    pslldq $8, %xmm5
    pclmulqdq $0x01, %xmm1, %xmm6
    pxor %xmm4, %xmm0
    pxor %xmm5, %xmm0
    pxor %xmm6, %xmm0
    reverse_bits %xmm0
    movdqu %xmm0, (%rdi)
    ret
.size crypto_ghash_mul, .-crypto_ghash_mul
.balign 16
.Lmask:
    .fill 16,1,15
.Lreverse:
    .byte 0,8,4,12,2,10,6,14,1,9,5,13,3,11,7,15
.section .note.GNU-stack,"",@progbits
