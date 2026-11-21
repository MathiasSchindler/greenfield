.section __TEXT,__text,regular,pure_instructions
.globl _fixture_whole
.p2align 2
_fixture_whole:
    b Lwhole_result
_fixture_not_an_atom:
    nop
Lwhole_result:
    mov w0, #113
    ret

.section __DATA,__data
.p2align 3
.globl _fixture_local_pointer
_fixture_local_pointer:
    .quad Lwhole_value
Lwhole_value:
    .quad 91
