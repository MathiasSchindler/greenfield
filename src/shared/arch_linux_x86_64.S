.section .text._start,"ax",@progbits
.globl _start
.hidden _start
_start:
    endbr64
    xor %ebp, %ebp
    mov %rsp, %r12
    and $-16, %rsp
    call runtime_relocate
    test %al, %al
    jnz .Lstart_ready
    call runtime_bootstrap_failure
    ud2
.Lstart_ready:
    mov %r12, %rdi
    call runtime_entry
    ud2

.section .text.thread_clone,"ax",@progbits
.globl thread_clone
.hidden thread_clone
thread_clone:
    endbr64
    mov $435, %eax
    syscall
    test %rax, %rax
    jz .Lchild
    ret
.Lchild:
    xor %ebp, %ebp
    pop %r12
    pop %rdi
    call *%r12
    ud2

#include "arch_x86_64.S"
