.section .text,"ax",@progbits
.globl _start
_start:
    mov $1, %eax
    mov $1, %edi
    lea marker(%rip), %rsi
    mov $marker_end - marker, %edx
    syscall
.Lprompt:
    mov $1, %eax
    mov $1, %edi
    lea prompt(%rip), %rsi
    mov $prompt_end - prompt, %edx
    syscall
    lea input(%rip), %r12
    xor %r13d, %r13d
.Lread:
    xor %eax, %eax
    xor %edi, %edi
    lea (%r12,%r13), %rsi
    mov $1, %edx
    syscall
    cmp $1, %rax
    jne .Lhalt
    cmpb $10, (%r12,%r13)
    je .Lcommand
    inc %r13
    cmp $127, %r13
    jb .Lread
    jmp .Lunknown
.Lcommand:
    cmp $5, %r13
    jb .Lunknown
    cmpl $0x6f686365, (%r12) // "echo"
    jne .Lunknown
    cmpb $32, 4(%r12)
    jne .Lunknown
    mov $1, %eax
    mov $1, %edi
    lea 5(%r12), %rsi
    lea -4(%r13), %rdx
    syscall
    jmp .Lprompt
.Lunknown:
    mov $1, %eax
    mov $1, %edi
    lea unknown(%rip), %rsi
    mov $unknown_end - unknown, %edx
    syscall
    jmp .Lprompt
.Lhalt:
    mov $34, %eax // pause
    syscall
    jmp .Lhalt

.section .rodata,"a",@progbits
marker: .ascii "greenfield-init: Linux userspace ready\n"
marker_end:
prompt: .ascii "emu-init> "
prompt_end:
unknown: .ascii "expected: echo TEXT\n"
unknown_end:

.section .bss,"aw",@nobits
input: .space 128
