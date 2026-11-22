.section .text,"ax",@progbits
.globl _start
_start:
    // Read the guest's eligible mask; run one verified worker per online vCPU.
    mov $204, %eax
    xor %edi, %edi
    mov $8, %esi
    lea affinity(%rip), %rdx
    syscall
    test %rax, %rax
    jle fail
    mov affinity(%rip), %rbx
    mov $1, %r12d
    cmp $1, %rbx
    je configured
    mov $2, %r12d
    cmp $3, %rbx
    je configured
    mov $4, %r12d
    cmp $15, %rbx
    jne fail
configured:
    mov %r12b, %al
    add $'0', %al
    mov %al, online_count(%rip)
    mov $12000000, %eax
    xor %edx, %edx
    div %r12d
    mov %eax, %r14d
    lea start_message(%rip), %rsi
    mov $start_end - start_message, %edx
    call write
    xor %r13d, %r13d
fork_next:
    mov $57, %eax
    syscall
    test %rax, %rax
    js fail
    jz worker
    inc %r13d
    cmp %r12d, %r13d
    jb fork_next
wait_next:
    mov $61, %eax
    mov $-1, %rdi
    lea status(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    syscall
    test %rax, %rax
    jle fail
    cmpl $0, status(%rip)
    jne fail
    dec %r13d
    jne wait_next
    lea finish_message(%rip), %rsi
    mov $finish_end - finish_message, %edx
    call write
idle:
    mov $34, %eax
    syscall
    jmp idle

worker:
    mov %r13b, %cl
    mov $1, %eax
    shl %cl, %rax
    mov %rax, affinity(%rip)
    mov $203, %eax
    xor %edi, %edi
    mov $8, %esi
    lea affinity(%rip), %rdx
    syscall
    test %rax, %rax
    jne worker_fail
    mov $309, %eax
    lea observed_cpu(%rip), %rdi
    xor %esi, %esi
    xor %edx, %edx
    syscall
    test %rax, %rax
    jne worker_fail
    cmp %r13d, observed_cpu(%rip)
    jne worker_fail
    mov %r14d, %ecx
    xor %eax, %eax
    xor %edx, %edx
    .balign 16
work:
    add $1, %eax
    add $7, %edx
    add $2, %eax
    add $11, %edx
    dec %ecx
    jne work
    imul $3, %r14d, %r8d
    cmp %r8d, %eax
    jne worker_fail
    imul $18, %r14d, %r8d
    cmp %r8d, %edx
    jne worker_fail

    // Touch a private 16 KiB table as well as doing register-only work.
    mov %r14d, %r9d
    shr $3, %r9d
    mov %r9d, %ecx
    lea table(%rip), %r8
    xor %eax, %eax
memory_work:
    addl $1, (%r8,%rax,4)
    inc %eax
    and $4095, %eax
    dec %ecx
    jne memory_work
    xor %eax, %eax
    mov $4096, %ecx
sum_table:
    add -4(%r8,%rcx,4), %eax
    dec %ecx
    jne sum_table
    cmp %r9d, %eax
    jne worker_fail
    xor %edi, %edi
    jmp worker_exit
worker_fail:
    mov $1, %edi
worker_exit:
    mov $60, %eax
    syscall
    ud2
fail:
    lea failed_message(%rip), %rsi
    mov $failed_end - failed_message, %edx
    call write
    jmp idle
write:
    mov $1, %eax
    mov $1, %edi
    syscall
    ret

.section .data,"aw",@progbits
finish_message: .ascii "smp-bench: verified "
online_count: .ascii "?"
    .ascii " pinned workers\n"
finish_end:

.section .rodata,"a",@progbits
start_message: .ascii "smp-bench: start\n"
start_end:
failed_message: .ascii "smp-bench: failed\n"
failed_end:

.section .bss,"aw",@nobits
.balign 8
affinity: .space 8
status: .space 4
observed_cpu: .space 4
.balign 64
table: .space 16384
