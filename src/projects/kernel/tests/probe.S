.section .text.start,"ax",@progbits
.globl _start
_start:
    mov %cs, %ax
    and $3, %eax
    cmp $3, %eax
    jne .Lring

    # Check the initial stack before calling code that can write to it.
    mov %rdi, %r8
    mov %rsp, %rdi
    and $-4096, %rdi
    mov $512, %ecx
    xor %eax, %eax
    repe scasq
    jne .Lstack
    movq $7, (%rsp)
    mov %r8, %rdi
    jmp probe_main

.Lring:
    lea .Lring_name(%rip), %rdi
    mov $(.Lring_end - .Lring_name), %esi
    jmp probe_fail
.Lstack:
    lea .Lstack_name(%rip), %rdi
    mov $(.Lstack_end - .Lstack_name), %esi
    jmp probe_fail

.section .rodata
.Lring_name: .ascii "startup/ring-3"
.Lring_end:
.Lstack_name: .ascii "startup/stack-zero"
.Lstack_end:

#ifdef GREENFIELD_USER_SIMD
.globl probe_xmm_set
probe_xmm_set:
    movq %xmm15, %rax
    movq %rdi, %xmm15
    ret
.globl probe_xmm_get
probe_xmm_get:
    movq %xmm15, %rax
    ret
#endif

.section .note.GNU-stack,"",@progbits
