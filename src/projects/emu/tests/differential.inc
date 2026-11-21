differential:
    mov $0x10, %ax
    mov %ax, %ss
    mov %ax, %ds
    mov %ax, %es

    mov $-1, %rax
    add $1, %rax
    pushfq
    pop %rdi
    and $0x8d7, %edi
    lea flags_line(%rip), %rsi
    call record

    mov $0x7fffffff, %eax
    add $1, %eax
    pushfq
    pop %rdi
    and $0x8d7, %edi
    lea overflow_line(%rip), %rsi
    call record

    movabs $0x0123456789abcdef, %rax
    mov %rax, 0x107ffc
    mov 0x107ffc, %rdi
    cmpl $0x89abcdef, 0x109ffc
    jne .Lfail64
    cmpl $0x01234567, 0x10b000
    jne .Lfail64
    lea page_line(%rip), %rsi
    call record

    mov $timer_irq, %eax
    mov %ax, irq0_gate
    movw $8, irq0_gate + 2
    movw $0x8e00, irq0_gate + 4
    shr $16, %eax
    mov %ax, irq0_gate + 6
    lidt irq_descriptor(%rip)

    mov $0x11, %al
    out %al, $0x20
    out %al, $0xa0
    mov $0x20, %al
    out %al, $0x21
    mov $0x28, %al
    out %al, $0xa1
    mov $4, %al
    out %al, $0x21
    mov $2, %al
    out %al, $0xa1
    mov $1, %al
    out %al, $0x21
    out %al, $0xa1
    mov $0xff, %al
    out %al, $0xa1
    mov $0x30, %al
    out %al, $0x43
    mov $0x80, %al
    out %al, $0x40
    mov $0x25, %al
    out %al, $0x40
    mov $0xfe, %al
    out %al, $0x21
    sub $8, %rsp
    mov %rsp, %r15
    pushq $2
    popfq
    sti
    hlt
after_halt:
    cli
    cmp %r15, %rsp
    jne .Lfail64
    cmp %r15, %r13
    jne .Lfail64
    cmp $after_halt, %r12
    jne .Lfail64
    cmp $8, %r10
    jne .Lfail64
    cmp $0x10, %r9
    jne .Lfail64
    test $0x200, %r8d
    jnz .Lfail64
    mov $0xff, %al
    out %al, $0x21
    mov %r14, %rdi
    and $~0x10000, %edi  # QEMU TCG can set RF after HLT; debug resumption is outside this probe.
    lea irq_line(%rip), %rsi
    call record

    mov $0xc0000080, %ecx
    rdmsr
    or $1, %eax
    wrmsr
    mov $0xc0000081, %ecx
    xor %eax, %eax
    mov $8, %edx
    wrmsr
    mov $0xc0000082, %ecx
    mov $from_user, %eax
    xor %edx, %edx
    wrmsr
    mov $0xc0000084, %ecx
    mov $0x200, %eax
    wrmsr
    mov %rsp, %r15
    pushq $0x1b
    pushq $ring3_stack
    pushq $0x202
    pushq $0x23
    pushq $ring3
    iretq
ring3:
    mov %cs, %edi
    syscall
ring3_return:
    ud2
from_user:
    mov %rsp, %r14
    mov %r15, %rsp
    cmp $ring3_stack, %r14
    jne .Lfail64
    cmp $ring3_return, %rcx
    jne .Lfail64
    cmp $0x202, %r11
    jne .Lfail64
    mov %cs, %eax
    cmp $8, %eax
    jne .Lfail64
    pushfq
    pop %rax
    test $0x200, %eax
    jnz .Lfail64
    lea ring_line(%rip), %rsi
    call record
    jmp .Lsuccess

timer_irq:
    mov (%rsp), %r12
    mov 8(%rsp), %r10
    mov 16(%rsp), %r14
    mov 24(%rsp), %r13
    mov 32(%rsp), %r9
    pushfq
    pop %r8
    mov $0x20, %al
    out %al, $0x20
    iretq

record:
    call print
    mov $16, %ecx
.Ldigit:
    mov %rdi, %rax
    shr $60, %rax
    mov digits(%rax), %al
    out %al, %dx
    shl $4, %rdi
    dec %ecx
    jnz .Ldigit
    mov $10, %al
    out %al, %dx
    ret

irq_descriptor:
    .word 32 * 16 + 15
    .quad irq_table
digits: .ascii "0123456789abcdef"
flags_line: .asciz "arithmetic-carry="
overflow_line: .asciz "arithmetic-overflow="
page_line: .asciz "cross-page="
irq_line: .asciz "interrupt-rflags="
ring_line: .asciz "userspace-cs="
