.section .text,"ax",@progbits
.set load, 0x100000
.set pml4, 0x101000
.set pdpt, 0x102000
.set pd, 0x103000
.set pt, 0x104000
.set stack_top, 0x106000
.set ram_end, stack_top
#if defined(EMU_BENCH_PAGES) || defined(EMU_BENCH_REP)
.set ram_end, 0x10a000
#endif
#ifdef EMU_DIFFERENTIAL
.set irq_table, 0x106000
.set ring3_stack, 0x108ff0
.set ring0_stack, 0x10b000
.set ist_stack, 0x10d000
.set task_state, irq_table + 0x300
.set event_gdt, irq_table + 0x400
.set tick_seen, 0x107080
.set code_alias, 0x10d000
.set copy_boundary, 0x10f000
.set pt_alias, 0x110000
.set rep_base, 0x200000
.set rep_bytes, 16 * 1024 * 1024
.set ram_end, pt_alias
#endif
.set flags, 0x10002
.long 0x1badb002, flags, -(0x1badb002 + flags), load, load, image_end, ram_end, entry

.code32
.globl entry
entry:
    cli
    cmp $0x2badb002, %eax
    jne .Lbad
    lgdt gdtr
#ifdef EMU_DIFFERENTIAL
    movl $(pdpt + 7), pml4
    movl $(pd + 7), pdpt
    movl $(pt + 7), pd
    movl $(load + 5), pt + 256 * 8
    movl $(irq_table + 3), pt + 262 * 8
    movl $0x109007, pt + 263 * 8
    movl $0x10b007, pt + 264 * 8
    movl $0x109003, pt + 265 * 8
    movl $0x10a003, pt + 266 * 8
    movl $0x10b003, pt + 267 * 8
    movl $0x10c003, pt + 268 * 8
    movl $(load + 3), pt + 269 * 8
    movl $0x10e003, pt + 270 * 8
    movl $(pt + 3), pt + 272 * 8
    .set i, 1
    .rept 8
    movl $(i * 0x200000 + 0x83), pd + i * 8
    .set i, i + 1
    .endr
#else
    movl $(pdpt + 3), pml4
    movl $(pd + 3), pdpt
    movl $(pt + 3), pd
    movl $(load + 1), pt + 256 * 8
#endif
    movl $(stack_top - 4096 + 3), pt + 261 * 8
#if defined(EMU_BENCH_PAGES) || defined(EMU_BENCH_REP)
    movl $0x106003, pt + 262 * 8
    movl $0x107003, pt + 263 * 8
    movl $0x108003, pt + 264 * 8
    movl $0x109003, pt + 265 * 8
#endif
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
#ifdef EMU_BENCH_PAGES
    mov $0x106000, %edx
    mov %rdx, %rdi
    mov $ram_end, %esi
    mov $1000000, %ecx
.Lpages:
    mov (%rdi), %rax
    add $1, %rax
    mov %rax, (%rdi)
    add $4096, %rdi
    cmp %rsi, %rdi
    cmove %rdx, %rdi
    dec %ecx
    jne .Lpages
    cmpq $250000, 0x106000
    jne .Lfail64
    cmpq $250000, 0x107000
    jne .Lfail64
    cmpq $250000, 0x108000
    jne .Lfail64
    cmpq $250000, 0x109000
    jne .Lfail64
#endif
#ifdef EMU_BENCH_REP
    movabs $0x123456789abcdef0, %rax
    mov $32768, %edx
.Lrep:
    mov $0x106000, %edi
    mov $512, %ecx
    rep stosq
    mov $0x106000, %esi
    mov $0x107000, %edi
    mov $512, %ecx
    rep movsq
    dec %edx
    jne .Lrep
    cmp %rax, 0x107000
    jne .Lfail64
    cmp %rax, 0x107ff8
    jne .Lfail64
#endif
    movabs $0xffffffffffffffff, %rax
    add $1, %rax
    jnc .Lfail64
    jnz .Lfail64
    mov $0x3fb, %dx
    mov $3, %al
    out %al, %dx
#ifdef EMU_DIFFERENTIAL
    jmp differential
.Lsuccess:
#endif
#ifdef EMU_CRYPTO
    call crypto_probe
#endif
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

#ifdef EMU_DIFFERENTIAL
#include "differential.inc"
#endif
#ifdef EMU_CRYPTO
#include "crypto.inc"
#endif
message: .asciz "mini-guest: x86-64 ok\n"
.balign 8
gdt:
    .quad 0, 0x00af9b000000ffff, 0x00cf93000000ffff
#ifdef EMU_DIFFERENTIAL
    .quad 0x00cff3000000ffff, 0x00affb000000ffff
#endif
gdtr:
    .word gdtr - gdt - 1
    .long gdt
image_end:
