.section __TEXT,__text,regular,pure_instructions
.globl __start
__start:
.quad _fixture_value - _fixture_bss
