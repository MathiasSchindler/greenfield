.section .rdata,"dr"
.balign 8
.globl payload_base, payload_size
payload_base:
    # Give firmware a PE base relocation for the embedded ELF pointer.
    .quad .Lpayload
payload_size:
    .quad .Lpayload_end - .Lpayload
.Lpayload:
    .incbin "kernel-uefi.elf"
.Lpayload_end:
