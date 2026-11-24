ENTRY(boot_entry)

PHDRS {
    boot   PT_LOAD FLAGS(5);
    text   PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data   PT_LOAD FLAGS(6);
    images PT_LOAD FLAGS(4);
    zero   PT_LOAD FLAGS(6);
}

SECTIONS {
    . = DEFINED(kernel_load_base) ? kernel_load_base : 1M;
    __image_start = .;
    .boot : { KEEP(*(.multiboot)) *(.boot.text .boot.rodata) } :boot

    . = ALIGN(4K);
    __text_start = .;
    .text : { *(.text .text.*) } :text
    __text_end = .;

    . = ALIGN(4K);
    __rodata_start = .;
    .rodata : { *(.rodata .rodata.*) } :rodata
    __rodata_end = .;

    . = ALIGN(4K);
    __data_start = .;
    .data : { *(.data .data.*) } :data
    __data_end = .;

    . = ALIGN(4K);
    __images_start = .;
    .boot_images : { *(.boot_images) } :images
    __load_end = .;

    . = ALIGN(4K);
    __bss_start = .;
    .bss (NOLOAD) : {
        __rtl_dma_start = .;
        *(.dma.rtl)
        . = ALIGN(4K);
        __rtl_dma_end = .;
        __rtl_tx_start = .;
        *(.dma.rtl.tx)
        . = ALIGN(4K);
        __rtl_tx_end = .;
        __xhci_dma_start = .;
        *(.dma.xhci)
        . = ALIGN(4K);
        __xhci_dma_end = .;
        *(.bss .bss.*) *(COMMON)
    } :zero
    __bss_end = .;

    . = ALIGN(4K) + 4K;
    .kernel_stack (NOLOAD) : {
        __kernel_stack = .;
        . += 16K;
        __kernel_stack_top = .;
    } :zero
    . += 4K;
    .trap_stack (NOLOAD) : {
        __trap_stack = .;
        . += 16K;
        __trap_stack_top = .;
    } :zero
    __image_end = .;

    /DISCARD/ : { *(.comment .note.GNU-stack) }
}

ASSERT(multiboot_header == __image_start, "flat image must start with the Multiboot header")
ASSERT(__image_end - __image_start <= (DEFINED(kernel_load_base) ? 2M : 3M),
       "image must fit the UEFI loader or Multiboot mapping")
