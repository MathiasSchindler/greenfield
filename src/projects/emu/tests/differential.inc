.macro idt_gate vector, handler, ist=0
    mov $\handler, %eax
    mov %ax, irq_table + \vector * 16
    movw $8, irq_table + \vector * 16 + 2
    movw $(0x8e00 | \ist), irq_table + \vector * 16 + 4
    shr $16, %eax
    mov %ax, irq_table + \vector * 16 + 6
.endm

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
    call scalar_extensions

    lea gdt(%rip), %rsi
    mov $event_gdt, %edi
    mov $5, %ecx
    rep movsq
    movq $ring0_stack, task_state + 4
    movq $ist_stack, task_state + 36
    movabs $((task_state << 16) | 0x890000000067), %rax
    mov %rax, event_gdt + 40
    lgdt event_gdt_descriptor(%rip)
    mov $0x28, %eax
    ltr %ax
    idt_gate 0, divide_fault
    idt_gate 6, invalid_opcode, 1
    idt_gate 13, privilege_fault
    idt_gate 14, page_fault
    idt_gate 32, timer_irq
    lidt irq_descriptor(%rip)

    mov %rsp, %r15
ud_site:
    ud2
after_ud:
    cmp %r15, %rsp
    jne .Lfail64
    xor %ecx, %ecx
de_site:
    div %ecx
after_de:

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
    call program_pit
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
    mov $0x00100008, %edx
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
    mov %cs, %eax
    cmp $0x23, %eax
    jne ring3_failure
gp_site:
    cli
pf_site:
    mov irq_table, %rax
after_pf:
    cmpq $1, tick_seen
    jne after_pf
    mov $1, %edi
    syscall
done_return:
    ud2
ring3_failure:
    xor %edi, %edi
    syscall
    ud2
from_user:
    mov %rsp, %r14
    mov %r15, %rsp
    cmp $done_return, %rcx
    je .Ldone_user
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
    mov %rcx, %r12
    mov %r11, %r13
    lea ring_line(%rip), %rsi
    call record
    call program_pit
    mov %r12, %rcx
    mov %r13, %r11
    mov %r14, %rsp
    sysretq
.Ldone_user:
    cmp $1, %edi
    jne .Lfail64
    lea events_line(%rip), %rsi
    call record
    jmp .Lsuccess

program_pit:
    mov $0x30, %al
    out %al, $0x43
    mov $0x80, %al
    out %al, $0x40
    mov $0x25, %al
    out %al, $0x40
    mov $0xfe, %al
    out %al, $0x21
    ret

timer_irq:
    mov 8(%rsp), %r10
    cmp $0x23, %r10
    je .Luser_timer
    mov (%rsp), %r12
    mov 16(%rsp), %r14
    mov 24(%rsp), %r13
    mov 32(%rsp), %r9
    pushfq
    pop %r8
    mov $0x20, %al
    out %al, $0x20
    iretq
.Luser_timer:
    cmp $(ring0_stack - 40), %rsp
    jne .Lfail64
    cmpq $ring3_stack, 24(%rsp)
    jne .Lfail64
    cmpq $0x1b, 32(%rsp)
    jne .Lfail64
    movq $1, tick_seen
    mov $0x20, %al
    out %al, $0x20
    iretq

divide_fault:
    cmpq $de_site, (%rsp)
    jne .Lfail64
    movq $after_de, (%rsp)
    iretq

invalid_opcode:
    cmp $(ist_stack - 40), %rsp
    jne .Lfail64
    cmpq $ud_site, (%rsp)
    jne .Lfail64
    movq $after_ud, (%rsp)
    iretq

privilege_fault:
    cmp $(ring0_stack - 48), %rsp
    jne .Lfail64
    cmpq $0, (%rsp)
    jne .Lfail64
    cmpq $gp_site, 8(%rsp)
    jne .Lfail64
    movq $pf_site, 8(%rsp)
    add $8, %rsp
    iretq

page_fault:
    cmpq $5, (%rsp)
    jne .Lfail64
    cmpq $pf_site, 8(%rsp)
    jne .Lfail64
    mov %cr2, %rax
    cmp $irq_table, %rax
    jne .Lfail64
    movq $after_pf, 8(%rsp)
    add $8, %rsp
    iretq

scalar_extensions:
    mov $0x7fffffff, %eax
    stc
    adc $0, %eax
    jno .Lfail64
    cmp $0x80000000, %eax
    jne .Lfail64
    stc
    sbb $0, %eax
    jno .Lfail64
    cmp $0x7fffffff, %eax
    jne .Lfail64
    mov $-7, %eax
    cdq
    mov $3, %ecx
    idiv %ecx
    cmp $-1, %edx
    jne .Lfail64
    movslq %eax, %rax
    cmp $-2, %rax
    jne .Lfail64
    cqo
    idiv %rcx
    cmp $-2, %rdx
    jne .Lfail64

    mov $0x80, %al
    rol %al
    jnc .Lfail64
    jno .Lfail64
    ror %al
    jnc .Lfail64
    jno .Lfail64
    rcl %al
    jnc .Lfail64
    rcr %al
    jnc .Lfail64
    cmp $0x80, %al
    jne .Lfail64
    mov $0x10080, %eax
    bsf %eax, %ecx
    bsr %eax, %edx
    cmp $7, %ecx
    jne .Lfail64
    cmp $16, %edx
    jne .Lfail64

    mov $0x107010, %edi
    movl $7, (%rdi)
    mov $2, %eax
    lock xadd %eax, (%rdi)
    cmp $7, %eax
    jne .Lfail64
    mov $20, %ecx
    lock cmpxchg %ecx, (%rdi)
    je .Lfail64
    cmp $9, %eax
    jne .Lfail64
    lock cmpxchg %ecx, (%rdi)
    jne .Lfail64
    xchg %eax, (%rdi)
    cmp $20, %eax
    jne .Lfail64
    cmpl $9, (%rdi)
    jne .Lfail64
    invlpg (%rdi)
    mov $1, %edi
    lea scalar_line(%rip), %rsi
    call record
    ret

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
event_gdt_descriptor:
    .word 55
    .quad event_gdt
digits: .ascii "0123456789abcdef"
flags_line: .asciz "arithmetic-carry="
overflow_line: .asciz "arithmetic-overflow="
page_line: .asciz "cross-page="
irq_line: .asciz "interrupt-rflags="
ring_line: .asciz "userspace-cs="
scalar_line: .asciz "scalar-extensions="
events_line: .asciz "guest-events="
