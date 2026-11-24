crypto_probe:
    mov %cr0, %rax
    and $~0xc, %rax
    mov %rax, %cr0
    mov %cr4, %rax
    or $0x600, %rax
    mov %rax, %cr4
    mov $1, %eax
    cpuid
    and $0x42000002, %ecx
    cmp $0x42000002, %ecx
    jne .Lfail64
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    and $0x200c0100, %ebx
    cmp $0x200c0100, %ebx
    jne .Lfail64
    mov $64, %ecx
.Lrandom_retry:
    rdrand %r9
    jc .Lseed
    dec %ecx
    jnz .Lrandom_retry
    jmp .Lfail64
.Lseed:
    mov $64, %ecx
.Lseed_retry:
    rdseed %r10d
    jc .Lvectors
    dec %ecx
    jnz .Lseed_retry
    jmp .Lfail64
.Lvectors:
    movdqu crypto_a(%rip), %xmm0
    movdqu crypto_b(%rip), %xmm2
    .macro crypto_vec insn
    movdqu crypto_a(%rip), %xmm1
    \insn %xmm2, %xmm1
    call emit_xmm
    .endm
    crypto_vec aesenc
    crypto_vec aesenclast
    crypto_vec aesdec
    crypto_vec aesdeclast
    crypto_vec aesimc
    crypto_vec sha1nexte
    crypto_vec sha1msg1
    crypto_vec sha1msg2
    crypto_vec sha256msg1
    crypto_vec sha256msg2
    crypto_vec sha256rnds2
    movdqu crypto_a(%rip), %xmm1
    sha1rnds4 $2, %xmm2, %xmm1
    call emit_xmm
    aeskeygenassist $0x1b, %xmm2, %xmm1
    call emit_xmm
    movdqu crypto_a(%rip), %xmm1
    pclmulqdq $0x10, %xmm2, %xmm1
    call emit_xmm
    movabs $0x8123456789abcdef, %rbx
    mov $19, %ecx
    movabs $0xa001f023a7781234, %rdx
    mulx %rbx, %r8, %r9
    mov %r8, %rax
    call emit_word
    mov %r9, %rax
    call emit_word
    shlx %rcx, %rbx, %rax
    call emit_word
    shrx %rcx, %rbx, %rax
    call emit_word
    sarx %rcx, %rbx, %rax
    call emit_word
    pext %r8, %rbx, %rax
    call emit_word
    pdep %r8, %rbx, %rax
    call emit_word
    bzhi %rcx, %rbx, %rax
    call emit_word
    rorx $13, %rbx, %rax
    call emit_word
    mov $-1, %rax
    stc
    adcx %rbx, %rax
    jnc .Lfail64
    call emit_word
    mov $0x7fffffff, %eax
    add $1, %eax
    mov $-1, %rax
    adox %rbx, %rax
    jno .Lfail64
    call emit_word
    ret

emit_xmm:
    movq %xmm1, %rax
    call emit_word
    psrldq $8, %xmm1
    movq %xmm1, %rax
emit_word:
    push %rdx
    push %rcx
    mov %rax, %r10
    mov $16, %ecx
    mov $0x3f8, %dx
.Lhex:
    rol $4, %r10
    mov %r10b, %al
    and $15, %al
    add $'0', %al
    cmp $'9', %al
    jbe .Lhex_digit
    add $39, %al
.Lhex_digit:
    out %al, %dx
    dec %ecx
    jne .Lhex
    mov $10, %al
    out %al, %dx
    pop %rcx
    pop %rdx
    ret

.balign 16
crypto_a: .quad 0x0011223344556677, 0x8899aabbccddeeff
crypto_b: .quad 0x8123456789abcdef, 0x76fedcba98765432
