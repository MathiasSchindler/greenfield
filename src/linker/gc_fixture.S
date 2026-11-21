.section __TEXT,__text,regular,pure_instructions
.p2align 2
.globl _fixture_dead_code
_fixture_dead_code:
    ret
    .asciz "GC_DISCARD_CODE_SENTINEL"
.p2align 2
.globl _fixture_native_entry
_fixture_native_entry:
    adrp x8, _fixture_native_value@PAGE
    add x8, x8, _fixture_native_value@PAGEOFF
    ldr x8, [x8]
    add x0, x0, x8
    b _fixture_native_helper
.p2align 2
_fixture_keep_code:
    adrp x0, _fixture_edge_keep@PAGE
    add x0, x0, _fixture_edge_keep@PAGEOFF
    ret

.globl _fixture_alt_base
_fixture_alt_base:
    nop
.globl _fixture_alt_entry
.alt_entry _fixture_alt_entry
_fixture_alt_entry:
    mov w0, #77
    ret

.section __TEXT,__const
_fixture_symbol_keep:
    .asciz "GC_SYMBOL_KEEP_SENTINEL"
.no_dead_strip _fixture_symbol_keep
_fixture_edge_keep:
    .asciz "GC_EDGE_KEEP_SENTINEL"

.section __DATA,__data
.p2align 3
_fixture_keep_pointer:
    .quad _fixture_keep_code
.no_dead_strip _fixture_keep_pointer

.subsections_via_symbols
