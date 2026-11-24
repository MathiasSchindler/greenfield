.section .rodata.ssh_keys,"a",@progbits
.globl ssh_host_der, ssh_host_der_end
ssh_host_der:
    .incbin "host.der"
ssh_host_der_end:
.globl ssh_host_blob, ssh_host_blob_end
ssh_host_blob:
    .incbin "host.blob"
ssh_host_blob_end:
.globl ssh_authorized_blob, ssh_authorized_blob_end
ssh_authorized_blob:
    .incbin "authorized.blob"
ssh_authorized_blob_end:
.section .note.GNU-stack,"",@progbits
