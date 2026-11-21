.section .rdata,"dr"
.balign 8
.globl payload, payload_end
payload:
    .incbin "kernel-uefi.elf"
payload_end:
