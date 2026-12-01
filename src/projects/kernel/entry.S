#include "cpu_offsets.h"

.section .multiboot,"a",@progbits
.set MB_MAGIC, 0x1badb002
.set MB_FLAGS, 0x00010002
.globl multiboot_header
multiboot_header:
    .long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)
    .long multiboot_header, __image_start, __load_end, __image_end, boot_entry

.set KCODE, 0x08
.set KDATA, 0x10
.set UDATA, 0x1b
.set UCODE, 0x23

.section .boot.text,"ax",@progbits
.code32
.globl boot_entry
boot_entry:
    cli
    cld
    mov %eax, %edi
    mov %ebx, %esi
#ifdef BOOT_TIMING
    rdtsc
    mov %eax, boot_entry_tsc
    mov %edx, boot_entry_tsc + 4
#endif
    lgdt boot_gdtr

    # Temporarily identity-map the first 4 MiB for the long-mode transition.
    movl $(boot_pdpt + 3), boot_pml4
    movl $(boot_pd + 3), boot_pdpt
    movl $0x83, boot_pd
    movl $0x200083, boot_pd + 8
    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov $boot_pml4, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax
    wrmsr
    mov %cr0, %eax
    # Keep FP/SIMD disabled until user state can be saved and restored.
    or $0x80010008, %eax
    mov %eax, %cr0
    ljmpl $KCODE, $long_start

.code64
long_start:
    mov $KDATA, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lea __kernel_stack_top(%rip), %rsp
    xor %ebp, %ebp
    call kernel_main
    ud2

#ifdef GREENFIELD_UEFI
.globl uefi_entry
uefi_entry:
    cli
    cld
    lgdt .Luefi_gdtr(%rip)
    pushq $KCODE
    lea .Luefi_start(%rip), %rax
    push %rax
    lretq
.Luefi_start:
    mov $KDATA, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    lea __kernel_stack_top(%rip), %rsp
    xor %ebp, %ebp
    mov $0xc0000080, %ecx
    rdmsr
    or $0x800, %eax
    wrmsr
    mov %cr0, %rax
    or $0x10008, %rax
    mov %rax, %cr0
    mov %cr4, %rax
    and $~0x20080, %rax
    mov %rax, %cr4
    call kernel_uefi_main
    ud2
#endif

.section .boot.rodata,"a",@progbits
boot_gdtr:
    .word gdt_end - gdt - 1
    .long gdt
#ifdef GREENFIELD_UEFI
.Luefi_gdtr:
    .word gdt_end - gdt - 1
    .quad gdt
#endif

.section .data,"aw",@progbits
.balign 8
.globl boot_gdt
gdt:
boot_gdt:
    .quad 0
    .quad 0x00af9b000000ffff
    .quad 0x00cf93000000ffff
    .quad 0x00cff3000000ffff
    .quad 0x00affb000000ffff
    .quad 0, 0
gdt_end:

.section .bss,"aw",@nobits
.balign 4096
boot_pml4: .skip 4096
boot_pdpt: .skip 4096
boot_pd:   .skip 4096

.section .rodata.ap_trampoline,"a",@progbits
.set AP_CODE32, 0x18
.code16
.globl ap_trampoline_start, ap_trampoline_end
.globl ap_pm_target, ap_lm_target, ap_gdt_base
ap_trampoline_start:
    cli
    cld
    mov %cs, %ax
    mov %ax, %ds
    lgdtl .Lap_gdtr - ap_trampoline_start
    mov %cr0, %eax
    or $1, %eax
    mov %eax, %cr0
    .byte 0x66, 0xea                         # ljmpl with a relocated 32-bit target
ap_pm_target:
    .long .Lap32 - ap_trampoline_start
    .word AP_CODE32

.code32
.Lap32:
    mov $KDATA, %ax
    mov %ax, %ds
    mov %ax, %ss
    mov %cr4, %eax
    or $0x20, %eax
    mov %eax, %cr4
    mov ap_boot_cr3, %eax
    mov %eax, %cr3
    mov $0xc0000080, %ecx
    rdmsr
    or $0x900, %eax
    wrmsr
    mov %cr0, %eax
    and $~0x60000000, %eax                    # Enable normal caching after INIT.
    or $0x80010008, %eax
    mov %eax, %cr0
    .byte 0xea
ap_lm_target:
    .long .Lap64 - ap_trampoline_start
    .word KCODE

.code64
.Lap64:
    mov $KDATA, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    movabs $ap_boot_stack, %rax
    mov (%rax), %rsp
    xor %ebp, %ebp
    movabs $ap_boot_cpu, %rax
    mov (%rax), %rdi
    movabs $ap_main, %rax
    call *%rax
    ud2

.balign 8
.Lap_gdt:
    .quad 0
    .quad 0x00af9b000000ffff
    .quad 0x00cf93000000ffff
    .quad 0x00cf9b000000ffff
.Lap_gdtr:
    .word .Lap_gdtr - .Lap_gdt - 1
ap_gdt_base:
    .long .Lap_gdt - ap_trampoline_start
ap_trampoline_end:

.text
.globl memcpy
memcpy:
    mov %rdi, %rax
    mov %rdx, %rcx
    rep movsb
    ret

.globl user_copy_raw
user_copy_raw:
    mov %rdx, %rcx
    cmpb $0, %gs:CPU_SMAP
    je .Lcopy
    stac
.Lcopy:
    rep movsb
    mov $1, %eax
    jmp .Lcopy_return
.Lcopy_fixup:
    xor %eax, %eax
.Lcopy_return:
    cmpb $0, %gs:CPU_SMAP
    je 1f
    clac
1:  ret

.globl user_read_word
user_read_word:
    cmpb $0, %gs:CPU_SMAP
    je .Lread_word
    stac
.Lread_word:
    mov (%rsi), %eax
    mov %eax, (%rdi)
    mov $1, %eax
    jmp .Lcopy_return

.globl smap_test_read
smap_test_read:
.Lsmap_test:
    movb (%rdi), %al
    mov $1, %eax
    ret
.Lsmap_test_fixup:
    xor %eax, %eax
    ret

.globl enter_user
enter_user:
    pushq $UDATA
    push %rsi
    pushq $0x202
    pushq $UCODE
    push %rdi
    mov %rdx, %rdi
    xor %eax, %eax
    xor %ebx, %ebx
    xor %ecx, %ecx
    xor %edx, %edx
    xor %esi, %esi
    xor %ebp, %ebp
    xor %r8d, %r8d
    xor %r9d, %r9d
    xor %r10d, %r10d
    xor %r11d, %r11d
    xor %r12d, %r12d
    xor %r13d, %r13d
    xor %r14d, %r14d
    xor %r15d, %r15d
    swapgs
    iretq

.globl syscall_entry
syscall_entry:
    # SYSCALL saves RIP and flags, but does not switch off the user stack.
    mov %rsp, %r10
    swapgs
    mov %gs:CPU_SYSCALL_STACK, %rsp
    pushq $UDATA
    push %r10
    push %r11
    pushq $UCODE
    push %rcx
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    .rept 8
    pushq $0
    .endr
    push %rax
    mov %rsp, %rdx
    mov %gs:CPU_SELF, %rcx
    call kernel_call
    jmp .Luser_return

.globl resume_user
resume_user:
    mov %rdi, %rax
.Luser_return:
    mov %rax, %rsp
    pop %rax
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    pop %r8
    pop %r9
    pop %r10
    pop %r11
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    swapgs
    iretq

.macro user_irq vector
    swapgs
    push %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    push %r11
    push %r10
    push %r9
    push %r8
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %rax
    mov %rsp, %rdi
    mov %gs:CPU_SELF, %rsi
    mov $\vector, %edx
    cld
    call scheduler_interrupt
    jmp .Luser_return
.endm

.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
trap_\n:
    .if (\n != 8) && (\n != 10) && (\n != 11) && (\n != 12) && (\n != 13) && (\n != 14) && (\n != 17) && (\n != 21) && (\n != 29) && (\n != 30)
        pushq $0
    .endif
    pushq $\n
    jmp trap_common
.endr
trap_common:
    cld
    mov %rsp, %rdi
    testb $3, 24(%rsp)
    jnz .Luser_fault
    push %rax
    mov %cr4, %rax
    bt $21, %rax
    jnc 1f
    clac
1:  cmpq $14, 8(%rsp)
    jne .Lkernel_fault
    push %rcx
    push %rdx
    lea .Lexception_table(%rip), %rax
    lea .Lexception_table_end(%rip), %rcx
2:  cmp %rcx, %rax
    je .Lno_fixup
    mov (%rax), %rdx
    cmp %rdx, 40(%rsp)
    je .Lfixup
    add $16, %rax
    jmp 2b
.Lfixup:
    mov 8(%rax), %rdx
    mov %rdx, 40(%rsp)
    andq $~0x40000, 56(%rsp)
    pop %rdx
    pop %rcx
    pop %rax
    add $16, %rsp
    iretq
.Lno_fixup:
    pop %rdx
    pop %rcx
.Lkernel_fault:
    pop %rax
    and $-16, %rsp
    call kernel_trap
    ud2
.Luser_fault:
    swapgs
    mov %gs:CPU_SELF, %rsi
    and $-16, %rsp
    call kernel_user_fault
    jmp .Luser_return

.altmacro
.macro device_irq vector
.Ldevice_irq_\vector:
    pushq $\vector
    jmp .Ldevice_irq
.endm
.set device_vector, DEVICE_VECTOR_FIRST
.rept DEVICE_VECTOR_END - DEVICE_VECTOR_FIRST
    device_irq %device_vector
    .set device_vector, device_vector + 1
.endr
.noaltmacro

.Ldevice_irq:
    testb $3, 16(%rsp)
    jz 1f
    swapgs
1:
    push %rax
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %r8
    push %r9
    push %r10
    push %r11
    push %rbp
    mov %rsp, %rbp
    and $-16, %rsp
    cld
    mov 80(%rbp), %edi
    mov %gs:CPU_SELF, %rsi
    call device_interrupt
    mov %rbp, %rsp
    pop %rbp
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rax
    testb $3, 16(%rsp)
    jz 2f
    swapgs
2:  add $8, %rsp
    iretq

.globl serial_entry
serial_entry:
    testb $3, 8(%rsp)
    jnz .Lserial_user
    push %rax
    push %rdx
    mov $0x3f9, %dx
    xor %eax, %eax
    outb %al, %dx
    pop %rdx
    pop %rax
    jmp .Llapic_eoi
.Lserial_user:
    user_irq SERIAL_VECTOR

.globl quantum_entry
quantum_entry:
    testb $3, 8(%rsp)
    jnz .Lquantum_user
    cmpl $0, %gs:CPU_ID
    jne .Llapic_eoi
    incq lapic_idle_wakes(%rip)
    jmp .Llapic_eoi
.Lquantum_user:
    user_irq 0xf2

.globl tlb_entry
tlb_entry:
    testb $3, 8(%rsp)
    jz 1f
    swapgs
1:  push %rax
    push %rcx
    movl %gs:CPU_TLB_REQUEST, %ecx
    mov %cr3, %rax
    mov %rax, %cr3
    movl %ecx, %gs:CPU_TLB_ACK
    pop %rcx
    pop %rax
    testb $3, 8(%rsp)
    jz .Llapic_eoi
    swapgs
    jmp .Llapic_eoi

.globl thread_entry
thread_entry:
    testb $3, 8(%rsp)
    jz .Llapic_eoi
    user_irq THREAD_VECTOR

.globl lapic_spurious_entry
lapic_spurious_entry:
    iretq

.globl ap_work_entry
ap_work_entry:
    # Boot-only notification; never use kernel GS on a ring-3 entry.
    testb $3, 8(%rsp)
    jnz .Llapic_eoi
    lock incl %gs:CPU_WORK_IPIS
    jmp .Llapic_eoi
.globl dispatch_entry
dispatch_entry:
#ifdef GREENFIELD_AP_READY
    testb $3, 8(%rsp)
    jnz .Ldispatch_user
#endif
.Llapic_eoi:
    push %rax
    cmpb $0, lapic_x2(%rip)
    jne .Lx2_eoi
    movabs $(LAPIC_BASE + LAPIC_EOI), %rax
    movl $0, (%rax)
    pop %rax
    iretq
.Lx2_eoi:
    push %rcx
    push %rdx
    mov $0x80b, %ecx
    xor %eax, %eax
    xor %edx, %edx
    wrmsr
    pop %rdx
    pop %rcx
    pop %rax
    iretq
#ifdef GREENFIELD_AP_READY
.Ldispatch_user:
    user_irq 0xf1
#endif

.globl ap_resume
ap_resume:
    mov %gs:CPU_SYSCALL_STACK, %rsp
    xor %ebp, %ebp
    call ap_idle
    ud2

.section .rodata,"a",@progbits
.balign 8
.globl device_irq_entries
device_irq_entries:
.altmacro
.macro device_irq_pointer vector
    .quad .Ldevice_irq_\vector
.endm
.set device_vector, DEVICE_VECTOR_FIRST
.rept DEVICE_VECTOR_END - DEVICE_VECTOR_FIRST
    device_irq_pointer %device_vector
    .set device_vector, device_vector + 1
.endr
.noaltmacro
.Lexception_table:
    .quad .Lcopy, .Lcopy_fixup
    .quad .Lread_word, .Lcopy_fixup
    .quad .Lsmap_test, .Lsmap_test_fixup
.Lexception_table_end:
.globl trap_entries
trap_entries:
.irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    .quad trap_\n
.endr

.section .note.GNU-stack,"",@progbits
