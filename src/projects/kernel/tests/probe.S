#include "kernel_boot.h"

.section .text.start,"ax",@progbits
.globl _start
_start:
    mov %cs, %ax
    and $3, %eax
    cmp $3, %eax
    jne .Lfail

    # Init still has a live stack at these same virtual addresses.
    mov %rsp, %rdi
    and $-4096, %rdi
    mov $512, %ecx
    xor %eax, %eax
    repe scasq
    jne .Lfail
    movq $7, (%rsp)

    cmpq $27, .Ldata(%rip)
    jne .Lfail
    cmpq $0, .Lzero(%rip)
    jne .Lfail
    movq $8, .Ldata(%rip)
    movq $9, .Lzero(%rip)

    mov $BOOT_VM_RESERVE, %eax
    xor %edi, %edi
    mov $0x2010000, %esi
    syscall
    test %rax, %rax
    jle .Lfail
    mov %rax, %r12
    mov $BOOT_VM_COMMIT, %eax
    mov %r12, %rdi
    mov $0x2000000, %esi
    syscall
    test %rax, %rax
    jne .Lfail
    movb $42, 0x1ffffff(%r12)
    mov $BOOT_VM_DECOMMIT, %eax
    lea 0x1ff0000(%r12), %rdi
    mov $0x10000, %esi
    syscall
    test %rax, %rax
    jne .Lfail
    mov $BOOT_VM_COMMIT, %eax
    lea 0x1ff0000(%r12), %rdi
    mov $0x10000, %esi
    syscall
    test %rax, %rax
    jne .Lfail
    cmpb $0, 0x1ffffff(%r12)
    jne .Lfail
    mov $BOOT_VM_RELEASE, %eax
    mov %r12, %rdi
    mov $0x2010000, %esi
    syscall
    test %rax, %rax
    jne .Lfail

    mov $BOOT_WRITE, %eax
    xor %edi, %edi
    mov $1, %esi
    syscall
    cmp $-1, %rax
    jne .Lfail

    mov $BOOT_SHUTDOWN, %eax
    xor %edi, %edi
    xor %esi, %esi
    syscall
    cmp $-1, %rax
    jne .Lfail

    mov $BOOT_RUN, %eax
    lea .Lname(%rip), %rdi
    mov $5, %esi
    syscall
    cmp $-1, %rax
    jne .Lfail

    mov $BOOT_CPU_ID, %eax
    xor %edi, %edi
    xor %esi, %esi
    syscall
    cmp $3, %rax
    ja .Lfail
    add $'0', %al
    mov %al, .Lcpu(%rip)

    mov $BOOT_WRITE, %eax
    lea .Lmessage(%rip), %rdi
    mov $(.Lend - .Lmessage), %esi
    syscall
    cmp $(.Lend - .Lmessage), %rax
    jne .Lfail
    mov $7, %edi
    jmp .Lexit
.Lfail:
    mov $1, %edi
.Lexit:
    mov $BOOT_EXIT, %eax
    syscall
    ud2
.Lname:
    .ascii "probe"

.data
.Lmessage:
    .ascii "probe: hello from ring 3 on CPU "
.Lcpu:
    .ascii "?\n"
.Lend:
.Ldata: .quad 27
.bss
.balign 8
.Lzero: .skip 8

.section .note.GNU-stack,"",@progbits
