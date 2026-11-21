.section .text,"ax",@progbits
.set load, 0x100000
.set pml4, 0x101000
.set pdpt, 0x102000
.set pd, 0x103000
.set pt, 0x104000
.set stack_top, 0x106000
.set flags, 0x10002
.long 0x1badb002, flags, -(0x1badb002 + flags), load, load, image_end, stack_top, entry

.code32
.globl entry
entry:
    cli
    cmp $0x2badb002, %eax
    jne .Lbad
    lgdt gdtr
    movl $(pdpt + 3), pml4
    movl $(pd + 3), pdpt
    movl $(pt + 3), pd
    movl $(load + 1), pt + 256 * 8
    movl $(stack_top - 4096 + 3), pt + 261 * 8
    mov $0x20, %eax
    mov %eax, %cr4
    mov $pml4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x100, %eax
    wrmsr
    mov %cr0, %eax
    or $0x80010000, %eax
    mov %eax, %cr0
    ljmpl $8, $long_mode
.Lbad:
    mov $0x11, %eax
    out %eax, $0xf4
    hlt

.code64
long_mode:
    mov $stack_top, %esp
#ifdef EMU_BENCH
    mov $1000000, %ecx
.Lbench:
    push %rax
    mov (%rsp), %rdx
    add $1, %rdx
    pop %rax
    dec %ecx
    jne .Lbench
#endif
    movabs $0xffffffffffffffff, %rax
    add $1, %rax
    jnc .Lfail64
    jnz .Lfail64
    mov $0x3fb, %dx
    mov $3, %al
    out %al, %dx
    lea message(%rip), %rsi
    call print
    mov $0x10, %eax
    out %eax, $0xf4
    hlt
.Lfail64:
    mov $0x11, %eax
    out %eax, $0xf4
    hlt
print:
    mov $0x3f8, %dx
.Lbyte:
    mov (%rsi), %al
    test %al, %al
    jz .Ldone
    out %al, %dx
    inc %rsi
    jmp .Lbyte
.Ldone:
    ret

message: .asciz "mini-guest: x86-64 ok\n"
.balign 8
gdt:
    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff
gdtr:
    .word gdtr - gdt - 1
    .long gdt
image_end:
