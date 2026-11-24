.section .text.recover_save,"ax",@progbits
.globl recover_save
.hidden recover_save
recover_save:
    endbr64
    mov %rbx, 0(%rdi)
    mov %rbp, 8(%rdi)
    mov %r12, 16(%rdi)
    mov %r13, 24(%rdi)
    mov %r14, 32(%rdi)
    mov %r15, 40(%rdi)
    lea 8(%rsp), %rax
    mov %rax, 48(%rdi)
    mov (%rsp), %rax
    mov %rax, 56(%rdi)
    xor %eax, %eax
    rdsspq %rax
    test %rax, %rax
    jnz .Lunsupported_shadow
    ret
.Lunsupported_shadow:
    sub $8, %rsp
    call recover_shadow_unsupported
    ud2

.section .text.recover_jump,"ax",@progbits
.globl recover_jump
.hidden recover_jump
recover_jump:
    endbr64
    mov 0(%rdi), %rbx
    mov 8(%rdi), %rbp
    mov 16(%rdi), %r12
    mov 24(%rdi), %r13
    mov 32(%rdi), %r14
    mov 40(%rdi), %r15
    mov 48(%rdi), %rsp
    pushq 56(%rdi)
    mov $1, %eax
    ret

.section .text.memcpy,"ax",@progbits
.globl memcpy
.hidden memcpy
memcpy:
    endbr64
    mov %rdi, %rax
    mov %rdx, %rcx
    rep movsb
    ret

.section .text.memmove,"ax",@progbits
.globl memmove
.hidden memmove
memmove:
    endbr64
    cmp %rsi, %rdi
    jbe memcpy
    mov %rdi, %rcx
    sub %rsi, %rcx
    cmp %rdx, %rcx
    jae memcpy
    mov %rdi, %rax
    lea -1(%rdi,%rdx), %rdi
    lea -1(%rsi,%rdx), %rsi
    mov %rdx, %rcx
    std
    rep movsb
    cld
    ret

.section .text.memset,"ax",@progbits
.globl memset
.hidden memset
memset:
    endbr64
    mov %rdi, %r8
    mov %rdx, %rcx
    mov %esi, %eax
    rep stosb
    mov %r8, %rax
    ret

.section .text.memcmp,"ax",@progbits
.globl memcmp
.hidden memcmp
memcmp:
    endbr64
    xor %eax, %eax
    test %rdx, %rdx
    jz .Lcomp_done
.Lcomp_loop:
    movzbl (%rdi), %eax
    movzbl (%rsi), %ecx
    sub %ecx, %eax
    jnz .Lcomp_done
    inc %rdi
    inc %rsi
    dec %rdx
    jnz .Lcomp_loop
.Lcomp_done:
    ret

.section .note.gnu.property,"a",@note
.p2align 3
.long 4, 16, 5
.asciz "GNU"
.long 0xc0000002, 4, 1, 0
.section .note.GNU-stack,"",@progbits
