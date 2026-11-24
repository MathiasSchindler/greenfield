#include "threading.h"
#include "pc.h"

#define CHECK(test) do { if (!(test)) die("emu check: " #test); } while (0)

static void execution(Arena *a) {
    static const u8 code[] = {
        0xb8, 0xef, 0xcd, 0xab, 0x89,       // mov eax, 0x89abcdef
        0xb4, 0x12,                         // mov ah, 0x12
        0x66, 0x89, 0x44, 0x8b, 0xfc,       // mov [ebx + ecx*4 - 4], ax
        0x66, 0x8b, 0x53, 0x04,             // mov dx, [ebx + 4]
        0x66, 0x81, 0xfa, 0xef, 0x12,       // cmp dx, 0x12ef
        0x75, 0x06,                         // jne ud2
        0xe8, 0x03, 0x00, 0x00, 0x00,       // call subroutine
        0xf4,                               // hlt
        0x0f, 0x0b,                         // ud2
        0x51, 0x5e, 0xc3,                   // push ecx; pop esi; ret
    };
    u8 *ram = new_array(a, u8, 4096);
    memcpy(ram, code, sizeof code);
    X86 x;
    x86_init(&x, ram, 4096, 0);
    x.gpr[X86_BX] = 0x100; x.gpr[X86_CX] = 2; x.gpr[X86_SP] = 4096;
    CHECK(x86_run(&x, 3, 0) == X86_LIMIT && x.retired == 3 && x.rip == 12);
    CHECK(x86_run(&x, 10, 0) == X86_HALTED && x.retired == 11);
    CHECK(x.gpr[X86_AX] == 0x89ab12ef && x.gpr[X86_DX] == 0x12ef);
    CHECK(little_get(ram + 0x104, 2) == 0x12ef);
    CHECK(x.gpr[X86_SP] == 4096 && x.gpr[X86_SI] == 2 && little_get(ram + 4092, 4) == sizeof code - 6);
}

static void arithmetic(Arena *a) {
    static const u8 code[] = {
        0xb8, 0xff, 0xff, 0xff, 0x7f,       // mov eax, 0x7fffffff
        0x83, 0xc0, 1,                      // add eax, 1
        0x0f, 0x90, 0xc3,                   // seto bl
        0x0f, 0x98, 0xc7,                   // sets bh
        0x83, 0xe8, 1,                      // sub eax, 1
        0x0f, 0x93, 0xc1,                   // setae cl
        0x31, 0xc0,                         // xor eax, eax
        0x83, 0xe8, 1,                      // sub eax, 1
        0xff, 0xc0,                         // inc eax (preserve carry)
        0x0f, 0x92, 0xc2,                   // setb dl
        0x0f, 0x94, 0xc6,                   // sete dh
        0xc1, 0xe0, 32,                     // shl eax, 32 (masked to zero)
        0x0f, 0x82, 2, 0, 0, 0,            // jb past ud2
        0x0f, 0x0b,                         // ud2
        0xf4,                               // hlt
    };
    u8 *ram = arena_alloc(a, sizeof code, 1);
    memcpy(ram, code, sizeof code);
    X86 x;
    x86_init(&x, ram, sizeof code, 0);
    CHECK(x86_run(&x, 30, 0) == X86_HALTED && x.retired == 14);
    CHECK(x.gpr[X86_AX] == 0 && x.gpr[X86_BX] == 0x101 && x.gpr[X86_CX] == 1 && x.gpr[X86_DX] == 0x101);
}

static void paged(X86 *x, u8 *ram) {
    x86_init(x, ram, 0x8000, 0x400000);
    x->mode64 = true;
    x->cr0 |= (1ull << 31) | (1ull << 16);
    x->cr4 = 1ull << 5;
    x->efer = (1ull << 8) | (1ull << 10) | (1ull << 11);
    x->cr3 = 0x1000;
    little_put(ram + 0x1000, 8, 0x2003);
    little_put(ram + 0x2000, 8, 0x3003);
    little_put(ram + 0x3010, 8, 0x4003);
    little_put(ram + 0x4000, 8, 0x5003);
    little_put(ram + 0x4008, 8, 0x6003);
}

static void address_override(Arena *a) {
    static const u8 code[] = {
        0x67, 0x48, 0x8b, 0x03,       // mov rax, [ebx]
        0x67, 0xe3, 0x02,             // jecxz past ud2
        0x0f, 0x0b,
        0xf3, 0xc3,                   // rep ret
        0xf4,
    };
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    little_put(ram + 0x6000, 8, 0x1122334455667788ull);
    little_put(ram + 0x6008, 8, 0x400000 + sizeof code - 1);
    x.gpr[X86_BX] = 0x100401000ull;
    x.gpr[X86_CX] = 0x100000000ull;
    x.gpr[X86_SP] = 0x401008;
    CHECK(x86_run(&x, 8, 0) == X86_HALTED);
    CHECK(x.gpr[X86_AX] == 0x1122334455667788ull && x.gpr[X86_SP] == 0x401010);
}

static void xmm_integer(Arena *a) {
    static const u8 code[] = {
        0x66, 0x0f, 0x6e, 0xc0,       // movd xmm0, eax
        0x66, 0x48, 0x0f, 0x6e, 0xcb, // movq xmm1, rbx
        0x66, 0x0f, 0x6c, 0xc1,       // punpcklqdq xmm0, xmm1
        0xf3, 0x0f, 0x7e, 0xc8,       // movq xmm1, xmm0
        0x66, 0x0f, 0x7e, 0xca,       // movd edx, xmm1
        0x66, 0x0f, 0x70, 0xd0, 0x00, // pshufd xmm2, xmm0, 0
        0x0f, 0xc6, 0xd0, 0xe4,       // shufps xmm2, xmm0, 0xe4
        0x66, 0x0f, 0x72, 0xd2, 0x08, // psrld xmm2, 8
        0x66, 0x0f, 0x73, 0xfa, 0x08, // pslldq xmm2, 8
        0x66, 0x0f, 0xd4, 0xd9,       // paddq xmm3, xmm1
        0x66, 0x0f, 0x76, 0xd9,       // pcmpeqd xmm3, xmm1
        0x66, 0x0f, 0xd7, 0xcb,       // pmovmskb ecx, xmm3
        0xf3, 0x0f, 0x70, 0xe0, 0x1b, // pshufhw xmm4, xmm0, 0x1b
        0xf4,
    };
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    x.cr4 |= 1u << 9;
    x.gpr[X86_AX] = 0x1111222233334444ull;
    x.gpr[X86_BX] = 0xaaaabbbbccccddddull;
    x.gpr[X86_DX] = USIZE_MAX;
    x.fpu.xmm[0][1] = USIZE_MAX;
    x.fpu.xmm[3][0] = USIZE_MAX;
    CHECK(x86_run(&x, 15, 0) == X86_HALTED);
    CHECK(x.fpu.xmm[0][0] == 0x33334444 && x.fpu.xmm[0][1] == x.gpr[X86_BX]);
    CHECK(x.fpu.xmm[1][0] == 0x33334444 && !x.fpu.xmm[1][1] && x.gpr[X86_DX] == 0x33334444);
    CHECK(!x.fpu.xmm[2][0] && x.fpu.xmm[2][1] == 0x0033334400333344ull);
    CHECK(x.gpr[X86_CX] == 0xfff0);
    CHECK(x.fpu.xmm[4][0] == 0x33334444 && x.fpu.xmm[4][1] == 0xddddccccbbbbaaaaull);
}

static void xmm_scalar_double(Arena *a) {
    static const u8 code[] = {
        0xf2, 0x48, 0x0f, 0x2a, 0xc0, // cvtsi2sd xmm0, rax
        0xf2, 0x0f, 0x2a, 0xcb,       // cvtsi2sd xmm1, ebx
        0xf2, 0x0f, 0x5e, 0xc1,       // divsd xmm0, xmm1
        0x66, 0x0f, 0x2f, 0xc1,       // comisd xmm0, xmm1
        0x41, 0x0f, 0x92, 0xc0,       // setb r8b
        0xf2, 0x0f, 0x2c, 0xd0,       // cvttsd2si edx, xmm0
        0xf2, 0x0f, 0x2c, 0xf2,       // cvttsd2si esi, xmm2
        0xf3, 0x0f, 0x2a, 0xe1,       // cvtsi2ss xmm4, ecx
        0xf3, 0x0f, 0x2c, 0xfc,       // cvttss2si edi, xmm4
        0x0f, 0x2f, 0xe5,             // comiss xmm4, xmm5
        0xf4,
    };
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    x.cr4 |= 1u << 9;
    x.gpr[X86_AX] = (u64)-9;
    x.gpr[X86_BX] = 2;
    x.gpr[X86_CX] = (1u << 24) + 1;
    x.fpu.xmm[0][1] = USIZE_MAX;
    x.fpu.xmm[2][0] = 0xc1e0000000100000ull; // -2147483648.5
    x.fpu.xmm[4][0] = 0xabcdef0100000000ull;
    x.fpu.xmm[5][0] = 0x4b800000;
    CHECK(x86_run(&x, 15, 0) == X86_HALTED);
    CHECK(x.fpu.xmm[0][0] == 0xc012000000000000ull && x.fpu.xmm[0][1] == USIZE_MAX);
    CHECK(x.gpr[X86_DX] == 0xfffffffcu && x.gpr[X86_SI] == 0x80000000u && x.gpr[8] == 1);
    CHECK(x.fpu.xmm[4][0] == 0xabcdef014b800000ull && x.gpr[X86_DI] == (1u << 24));
    CHECK((x.flags & 0x8d5) == 0x40 && x.fpu.mxcsr == 0x1fa0);
}

static void simd_environment(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    static const u8 add[] = {0xf3, 0x0f, 0x58, 0xc1}; // addss xmm0, xmm1
    static const u8 divide[] = {0xf3, 0x0f, 0x5e, 0xc1}; // divss xmm0, xmm1
    memcpy(ram + 0x5000, add, sizeof add);
    static const u32 expected[] = {0x3f800000, 0x3f800000, 0x3f800001, 0x3f800000};
    for (u32 i = 0; i < 4; i++) {
        paged(&x, ram);
        x.cr4 |= 0x600;
        x.fpu.mxcsr = 0x1f80 | (i << 13);
        x.fpu.xmm[0][0] = 0xdeadbeef3f800000ull;
        x.fpu.xmm[1][0] = 0x33800000; // Half an ULP of 1.
        CHECK(x86_run(&x, 1, 0) == X86_LIMIT);
        if (x.fpu.xmm[0][0] != (0xdeadbeef00000000ull | expected[i]) || (x.fpu.mxcsr & 63) != 32) {
            Out detail = {0};
            out_text(&detail, "SIMD rounding mode "); out_u64(&detail, i);
            out_text(&detail, ": low lane="); out_u64(&detail, (u32)x.fpu.xmm[0][0]);
            out_text(&detail, " MXCSR="); out_u64(&detail, x.fpu.mxcsr);
            out_char(&detail, '\n'); out_flush(&detail, 2);
            die("unexpected SIMD rounding result or exception status");
        }
    }
    paged(&x, ram);
    x.cr4 |= 0x600;
    x.fpu.xmm[0][0] = 0x7f800123;
    x.fpu.xmm[1][0] = 0x3f800000;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT);
    CHECK(x.fpu.xmm[0][0] == 0x7fc00123 && (x.fpu.mxcsr & 63) == 1);
    for (u32 mode = 0; mode < 3; mode++) {
        paged(&x, ram);
        x.cr4 |= 0x600;
        x.fpu.mxcsr |= mode == 1 ? 0x40 : mode == 2 ? 0x8000 : 0;
        x.fpu.xmm[0][0] = x.fpu.xmm[1][0] = 1;
        CHECK(x86_run(&x, 1, 0) == X86_LIMIT);
        CHECK(x.fpu.xmm[0][0] == (mode ? 0u : 2u));
        CHECK((x.fpu.mxcsr & 63) == (mode == 0 ? 2u : mode == 1 ? 0u : 0x32u));
    }
    memcpy(ram + 0x5000, divide, sizeof divide);
    for (u32 enable = 0; enable < 2; enable++) {
        paged(&x, ram);
        x.cr4 |= 0x200 | (enable << 10);
        x.fpu.mxcsr &= ~(1u << 9); // Unmask divide-by-zero.
        x.fpu.xmm[0][0] = 0x3f800000;
        CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == (enable ? 19 : 6));
        CHECK(x.rip == 0x400000 && !x.retired && x.fpu.xmm[0][0] == 0x3f800000 && (x.fpu.mxcsr & 63) == 4);
    }
}

static void debug_setup(X86 *x, u8 *ram) {
    paged(x, ram);
    x->gdt = 0x401000; x->gdt_limit = 23;
    x->idt = 0x401100; x->idt_limit = 31;
    x->gpr[X86_SP] = 0x401f00;
    little_put(ram + 0x6008, 8, 0x00af9b000000ffffull);
    little_put(ram + 0x6110, 8, 0x00408e0000080080ull);
}

static void debug_exceptions(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    static const u8 code[] = {0x9d, 0x90, 0x48, 0x89, 0x03, 0xf4}; // popfq; nop; mov [rbx], rax; hlt
    memcpy(ram + 0x5000, code, sizeof code);
    u64 handler = 0x400080;
    debug_setup(&x, ram);
    little_put(ram + 0x6f00, 8, 0x102);
    CHECK(x86_run(&x, 2, &handler) == X86_REACHED && x.retired == 2 && (x.dr[6] & 0x4000));
    CHECK(little_get(ram + 0x6ed8, 8) == 0x400002 && little_get(ram + 0x6ee8, 8) == 0x102);

    debug_setup(&x, ram);
    x.rip = x.dr[0] = 0x400001; x.dr[7] |= 1;
    CHECK(x86_run(&x, 1, &handler) == X86_REACHED && !x.retired && (x.dr[6] & 1));
    CHECK(little_get(ram + 0x6ed8, 8) == 0x400001 && (little_get(ram + 0x6ee8, 8) & 0x10000));

    debug_setup(&x, ram);
    x.rip = x.dr[0] = 0x400001; x.dr[7] |= 1; x.flags |= 0x10000;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.rip == 0x400002 && !(x.dr[6] & 1));

    debug_setup(&x, ram);
    x.rip = 0x400002; x.dr[0] = 0x401084; x.dr[7] |= 0xd0001;
    x.gpr[X86_AX] = 0x88776655; x.gpr[X86_BX] = 0x401080;
    CHECK(x86_run(&x, 1, &handler) == X86_REACHED && x.retired == 1 && (x.dr[6] & 1));
    CHECK(little_get(ram + 0x6080, 8) == 0x88776655 && little_get(ram + 0x6ed8, 8) == 0x400005);

    static const u8 load_ss[] = {0x8e, 0xd0, 0x90}; // mov ss, ax; nop
    debug_setup(&x, ram);
    CHECK(x86_dma_write(&x, 0x5000, load_ss, sizeof load_ss));
    x.flags = 0x302;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.rip == 0x400002 && !x86_irq_ready(&x));
    CHECK(!(x.dr[6] & 0x4000));
    CHECK(x86_run(&x, 1, &handler) == X86_REACHED && (x.dr[6] & 0x4000));
    CHECK(little_get(ram + 0x6ed8, 8) == 0x400003);
}

static void atomic_pair_faults(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    static const u8 code[] = {0xf0, 0x48, 0x0f, 0xc7, 0x0b}; // lock cmpxchg16b [rbx]
    memcpy(ram + 0x5000, code, sizeof code);
    paged(&x, ram);
    x.gpr[X86_BX] = 0x401001;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 13 && !x.retired);
    paged(&x, ram);
    x.gpr[X86_BX] = 0x401000;
    little_put(ram + 0x4008, 8, 0x6001);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 14 && x.fault_error == 3);
    CHECK(x.cr2 == 0x401000 && x.gpr[X86_AX] == 0 && x.gpr[X86_DX] == 0 && !x.retired);
}

static void x87_binary80(Arena *a) {
    static const u8 code[] = {
        0xdb, 0x03,                   // fildl [rbx]
        0xdf, 0x6b, 0x08,             // fildll [rbx+8]
        0xde, 0xc9,                   // fmulp st(1), st(0)
        0x0f, 0xae, 0x43, 0x20,       // fxsave [rbx+32]
        0xdb, 0xe3,                   // fninit
        0x0f, 0xae, 0x4b, 0x20,       // fxrstor [rbx+32]
        0xdd, 0x5b, 0x18,             // fstpl [rbx+24]
        0xd9, 0xe8,                   // fld1
        0xdb, 0x03,                   // fildl [rbx]
        0xde, 0xf9,                   // fdivp st(1), st(0)
        0xdd, 0x5b, 0x10,             // fstpl [rbx+16]
        0xdb, 0x03,                   // fildl [rbx]
        0xdb, 0x83, 0x00, 0x02, 0x00, 0x00, // fildl [rbx+512]
        0xde, 0xf9,                   // fdivp st(1), st(0)
        0xd9, 0xc0,                   // fld st(0)
        0xdf, 0x4b, 0x04,             // fisttpw [rbx+4]
        0xdf, 0x7b, 0x08,             // fistpll [rbx+8]
        0xf4,
    };
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    x.gpr[X86_BX] = 0x401000;
    x.cr4 |= 1u << 9;
    little_put(ram + 0x6000, 4, 3);
    little_put(ram + 0x6008, 8, (1ull << 53) + 1);
    little_put(ram + 0x6200, 4, 2);
    CHECK(x86_run(&x, 7, 0) == X86_LIMIT);
    CHECK(little_get(ram + 0x6040, 8) == (3 * ((1ull << 53) + 1)) << 9);
    CHECK(little_get(ram + 0x6048, 2) == 16383 + 54);
    CHECK(little_get(ram + 0x6018, 8) == 0x4358000000000001ull);
    CHECK(!x.fpu.tags && (x.fpu.status & 0x3a3f) == 0x220);
    CHECK(x86_run(&x, 4, 0) == X86_LIMIT);
    CHECK(little_get(ram + 0x6010, 8) == 0x3fd5555555555555ull);
    CHECK(!x.fpu.tags && (x.fpu.status & 0x3a3f) == 0x20);
    CHECK(x86_run(&x, 8, 0) == X86_HALTED);
    CHECK(little_get(ram + 0x6004, 2) == 1 && little_get(ram + 0x6008, 8) == 2);
    CHECK(!x.fpu.tags && (x.fpu.status & 0x3a3f) == 0x220);
}

static void paging(Arena *a) {
    // RIP-relative store ends in the next page; the immediate is part of RIP's base.
    static const u8 code[] = {0x48, 0xc7, 0x05, 0xf1, 0x1f, 0, 0, 0x78, 0x56, 0x34, 0x92, 0xf4};
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.rip == 0x400000 && x.retired == 0);
    CHECK(x.fault_address == 0x402000 && little_get(ram + 0x6ffc, 4) == 0);
    paged(&x, ram);
    little_put(ram + 0x4010, 8, 0x7003);
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.retired == 2);
    CHECK(little_get(ram + 0x6ffc, 4) == 0x92345678 && little_get(ram + 0x7000, 4) == 0xffffffff);
    paged(&x, ram);
    little_put(ram + 0x4008, 8, 0x6001);
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.fault_address == 0x401ffc);
    CHECK(text_equal(x.why, "write to read-only page"));
    paged(&x, ram);
    little_put(ram + 0x4000, 8, 0x8000000000005003ull);
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && text_equal(x.why, "fetch from non-executable page"));

    // A false CMOVNE still reads its unmapped source, without changing RAX.
    static const u8 cmov[] = {0x48, 0x0f, 0x45, 0x05, 0xf8, 0x1f, 0, 0};
    memcpy(ram + 0x5000, cmov, sizeof cmov);
    paged(&x, ram);
    little_put(ram + 0x4010, 8, 0);
    x.flags |= 1u << 6;
    x.gpr[X86_AX] = 57;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_address == 0x402000 && x.gpr[X86_AX] == 57);
}

static void task_register(Arena *a) {
    static const u8 code[] = {
        0x0f, 0x00, 0xd8,                 // ltr ax
        0x0f, 0x01, 0x1d, 0x76, 0x10, 0, 0, // lidt [rip + 0x1076]
        0xf4,
    };
    const u64 tss = (0x4010a0ull << 16) | 0x890000000067ull;
    u8 *ram = new_array(a, u8, 0x8000);
    memcpy(ram + 0x5000, code, sizeof code);
    little_put(ram + 0x6028, 8, tss);
    little_put(ram + 0x6080, 2, 0xfff);
    little_put(ram + 0x6082, 8, 0x401200);
    X86 x;
    paged(&x, ram);
    x.gdt = 0x401000; x.gdt_limit = 0x37;
    x.gpr[X86_AX] = 0x28;
    const X86 initial = x;
    CHECK(x86_run(&x, 3, 0) == X86_HALTED);
    CHECK(x.tr == 0x28 && x.tss == 0x4010a0 && x.tr_limit == 103 && ram[0x602d] == 0x8b);
    CHECK(x.idt == 0x401200 && x.idt_limit == 0xfff);
    x = initial;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && !x.tr && ram[0x602d] == 0x8b);
    little_put(ram + 0x6028, 8, tss);
    little_put(ram + 0x4008, 8, 0x6001);
    x = initial;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && !x.tr && ram[0x602d] == 0x89);
    CHECK(text_equal(x.why, "write to read-only page"));
}

static void user_entry(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    ram[0x5000] = 0x48; ram[0x5001] = 0xcf; // iretq
    ram[0x6000] = 0x0f; ram[0x6001] = 5;    // syscall
    little_put(ram + 0x5198, 8, 0x00cff3000000ffffull);
    little_put(ram + 0x51a0, 8, 0x00affb000000ffffull);
    little_put(ram + 0x5100, 8, 0x401000);
    little_put(ram + 0x5108, 8, 0x23);
    little_put(ram + 0x5110, 8, 0x202);
    little_put(ram + 0x5118, 8, 0x402ff8);
    little_put(ram + 0x5120, 8, 0x1b);
    X86 x;
    paged(&x, ram);
    little_put(ram + 0x1000, 8, 0x2007);
    little_put(ram + 0x2000, 8, 0x3007);
    little_put(ram + 0x3010, 8, 0x4007);
    little_put(ram + 0x4008, 8, 0x6007);
    x.gdt = 0x400180; x.gdt_limit = 0x27;
    x.gpr[X86_SP] = 0x400100;
    x.efer |= 1; x.star = 8ull << 32; x.lstar = 0x400060; x.fmask = 1u << 9;
    const X86 initial = x;
    u64 user = 0x401000, kernel = 0x400060;
    CHECK(x86_run(&x, 1, &user) == X86_REACHED && x.cpl == 3 && x.gpr[X86_SP] == 0x402ff8);
    CHECK(x.seg[X86_CS] == 0x23 && x.seg[X86_SS] == 0x1b && x.flags == 0x202);
    CHECK(x86_run(&x, 1, &kernel) == X86_REACHED && x.cpl == 0 && x.gpr[X86_SP] == 0x402ff8);
    CHECK(x.gpr[X86_CX] == 0x401002 && x.gpr[11] == 0x202 && x.flags == 2 && x.seg[X86_CS] == 8);
    x = initial;
    little_put(ram + 0x3010, 8, 0x4003);
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.cpl == 3 && x.fault_address == user);
    CHECK(text_equal(x.why, "user access to supervisor page"));
    x = initial;
    little_put(ram + 0x3010, 8, 0x4007);
    ram[0x6000] = 0xfa; // User CLI must not clear IF.
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.cpl == 3 && x.flags == 0x202);
    CHECK(text_equal(x.why, "privileged instruction in user mode"));

    x = initial;
    little_put(ram + 0x5100, 8, 0x400002); // Return to the same page fetched by the kernel.
    ram[0x5002] = 0xfa;
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.cpl == 3 && x.fault_address == 0x400002);
    CHECK(text_equal(x.why, "user access to supervisor page"));

    static const u8 sysret[] = {0x48, 0x0f, 0x07};
    memcpy(ram + 0x5000, sysret, sizeof sysret);
    x = initial;
    x.star |= 0x10ull << 48;
    x.gpr[X86_CX] = 1ull << 47;
    x.gpr[11] = 0x202;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 13 && x.fault_error == 0);
    CHECK(!x.cpl && x.seg[X86_CS] == initial.seg[X86_CS] && x.gpr[X86_SP] == initial.gpr[X86_SP]);
}

static void repeat_bounds(Arena *a) {
    u8 *ram = new_array(a, u8, 32);
    ram[0] = 0xf3; ram[1] = 0xaa; // rep stosb
    X86 x;
    x86_init(&x, ram, 32, 0);
    x.gpr[X86_AX] = 0x5a; x.gpr[X86_CX] = 3; x.gpr[X86_DI] = 30;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.rip == 0 && x.retired == 0 && x.ticks == 1);
    CHECK(x.gpr[X86_CX] == 2 && x.gpr[X86_DI] == 31 && ram[30] == 0x5a && ram[31] == 0);
    CHECK(x86_run(&x, 2, 0) == X86_FAULT && x.fault_address == 32 && x.rip == 0);
    CHECK(x.gpr[X86_CX] == 1 && x.gpr[X86_DI] == 32 && ram[31] == 0x5a && x.ticks == 2);
}

static void repeat_bulk(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    static const u8 copy[] = {0xf3, 0x48, 0xa5, 0xf4}; // rep movsq; hlt
    memcpy(ram + 0x5000, copy, sizeof copy);
    little_put(ram + 0x4010, 8, 0x7003);
    for (u32 i = 0; i < 7; i++) little_put(ram + 0x6000 + 8 * i, 8, 0x1234567800000000ull + i);
    x.gpr[X86_SI] = 0x401000;
    x.gpr[X86_DI] = 0x402000;
    x.gpr[X86_CX] = 7;
    x.flags = 0x203;
    x86_set_bus_deadline(&x, 4);
    CHECK(x86_run(&x, 12, 0) == X86_EVENT && x.ticks == 4 && !x.retired);
    CHECK(x.rip == 0x400000 && x.in_repeat && x.flags == 0x203);
    CHECK(x.gpr[X86_CX] == 3 && x.gpr[X86_DI] == 0x402020 && x.gpr[X86_SI] == 0x401020);
    CHECK(!memcmp(ram + 0x6000, ram + 0x7000, 32) && !little_get(ram + 0x7020, 8));
    x86_set_bus_deadline(&x, USIZE_MAX);
    CHECK(x86_run(&x, 2, 0) == X86_LIMIT && x.ticks == 6 && x.gpr[X86_CX] == 1);
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.ticks == 8 && x.retired == 2 && !x.in_repeat);
    CHECK(!memcmp(ram + 0x6000, ram + 0x7000, 56));

    paged(&x, ram);
    little_put(ram + 0x4010, 8, 0x6003);
    x.gpr[X86_SI] = 0x401000;
    x.gpr[X86_DI] = 0x402008;
    x.gpr[X86_CX] = 4;
    CHECK(x86_run(&x, 5, 0) == X86_HALTED);
    CHECK(little_get(ram + 0x6020, 8) == little_get(ram + 0x6000, 8)); // Forward overlap copies the new bytes.

    paged(&x, ram);
    static const u8 fill[] = {0xf3, 0x48, 0xab, 0xf4}; // rep stosq; hlt
    memcpy(ram + 0x5000, fill, sizeof fill);
    little_put(ram + 0x4010, 8, 0);
    x.gpr[X86_AX] = 0x1122334455667788ull;
    x.gpr[X86_DI] = 0x401fe0;
    x.gpr[X86_CX] = 6;
    CHECK(x86_run(&x, 10, 0) == X86_FAULT && x.cr2 == 0x402000);
    CHECK(x.ticks == 4 && !x.retired && x.gpr[X86_CX] == 2 && x.gpr[X86_DI] == 0x402000);
    for (u32 i = 0x6fe0; i < 0x7000; i += 8)
        CHECK(little_get(ram + i, 8) == 0x1122334455667788ull);

    paged(&x, ram);
    static const u8 self[] = {0xf3, 0xaa, 0xf4}; // rep stosb; hlt
    memcpy(ram + 0x5100, self, sizeof self);
    little_put(ram + 0x4008, 8, 0x5003);
    x.rip = 0x400100;
    x.gpr[X86_AX] = 0xf4;
    x.gpr[X86_DI] = 0x4010ff;
    x.gpr[X86_CX] = 8;
    CHECK(x86_run(&x, 10, 0) == X86_HALTED && x.ticks == 3 && x.gpr[X86_CX] == 6);
    CHECK(ram[0x5100] == 0xf4 && ram[0x5101] == 0xaa);
}

static void string_compare(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 scan[] = {0xf2, 0xae, 0xf4}; // repne scasb; hlt
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, scan, sizeof scan);
    ram[0x6001] = 3;
    x.gpr[X86_DI] = 0x401004; x.gpr[X86_CX] = 5; x.gpr[X86_AX] = 3;
    x.flags |= 1u << 10;
    CHECK(x86_run(&x, 5, 0) == X86_HALTED && x.gpr[X86_DI] == 0x401000 && x.gpr[X86_CX] == 1);
    CHECK(x.flags & (1u << 6));

    paged(&x, ram);
    x.gpr[X86_DI] = 0x402000;
    x.flags = 0x83;
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.gpr[X86_DI] == 0x402000 && x.flags == 0x83);

    static const u8 compare[] = {0xf3, 0xa6, 0xf4}; // repe cmpsb; hlt
    paged(&x, ram);
    memcpy(ram + 0x5000, compare, sizeof compare);
    x.gpr[X86_SI] = 0x401fff; x.gpr[X86_DI] = 0x401004; x.gpr[X86_CX] = 2;
    x.flags = 0x83;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.gpr[X86_CX] == 1 && (x.flags & (1u << 6)));
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.cr2 == 0x402000 && x.rip == 0x400000);
    CHECK(x.gpr[X86_CX] == 1 && x.gpr[X86_SI] == 0x402000 && x.gpr[X86_DI] == 0x401005 && x.flags == 0x83);

    paged(&x, ram);
    ram[0x6011] = 4; ram[0x6021] = 3;
    x.gpr[X86_SI] = 0x401010; x.gpr[X86_DI] = 0x401020; x.gpr[X86_CX] = 3;
    CHECK(x86_run(&x, 3, 0) == X86_HALTED && x.gpr[X86_CX] == 1 && !(x.flags & 0x41));
    CHECK(x.gpr[X86_SI] == 0x401012 && x.gpr[X86_DI] == 0x401022);
}

static void interrupt_wake(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 code[] = {0xfb, 0xf4, 0xfa, 0xf4}; // sti; hlt; cli; hlt
    static const u8 handler[] = {0xff, 0xc0, 0x48, 0xcf}; // inc eax; iretq
    memcpy(ram + 0x5000, code, sizeof code);
    memcpy(ram + 0x5080, handler, sizeof handler);
    X86 x;
    paged(&x, ram);
    x.gdt = 0x401000; x.gdt_limit = 23;
    x.idt = 0x401100; x.idt_limit = 0x24f;
    little_put(ram + 0x6008, 8, 0x00af9b000000ffffull);
    little_put(ram + 0x6010, 8, 0x00cf93000000ffffull);
    little_put(ram + 0x6340, 8, 0x00408e0000080080ull);
    x.gpr[X86_SP] = 0x401fa8;
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x86_irq_ready(&x) && x.rip == 0x400002);
    const X86 halted = x;
    CHECK(x86_deliver_irq(&x, 36) && x.rip == 0x400080 && x.gpr[X86_SP] == 0x401f78);
    CHECK(little_get(ram + 0x6f78, 8) == 0x400002 && little_get(ram + 0x6f90, 8) == 0x401fa8);
    CHECK(x86_run(&x, 4, 0) == X86_HALTED && x.gpr[X86_AX] == 1 && x.gpr[X86_SP] == 0x401fa8);
    CHECK(!x86_irq_ready(&x) && !x86_deliver_irq(&x, 36));
    x = halted;
    x.gpr[X86_SP] = 0x402010;
    CHECK(!x86_deliver_irq(&x, 36) && x.stop == X86_FAULT && x.fault_address == 0x402000);
    CHECK(little_get(ram + 0x6fe8, 8) == 0 && x.gpr[X86_SP] == 0x402010 && x.rip == 0x400002);
}

static void timer_pic(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    Pc pc;
    pc_init(&pc, &x);
    ram[0x5000] = 0xfb; ram[0x5001] = 0xf4; // sti; hlt
    x.gdt = 0x401000; x.gdt_limit = 23;
    x.idt = 0x401100; x.idt_limit = 0x20f;
    x.gpr[X86_SP] = 0x401fa8;
    little_put(ram + 0x6008, 8, 0x00af9b000000ffffull);
    little_put(ram + 0x6300, 8, 0x00408e0000080080ull);
    CHECK(x.out(x.bus, 0x20, 1, 0x11) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x21, 1, 0x20) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x21, 1, 4) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x21, 1, 1) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x21, 1, 0xff) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x43, 1, 0x36) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 4) == X86_IO_OK && x.event_at == USIZE_MAX);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK && x.event_at == 4);
    x.ticks = 9;
    pc_tick(&pc);
    CHECK(pc.pic[0].pending == 1 && !x.irq_pending && x.event_at == 12);
    CHECK(x.out(x.bus, 0x21, 1, 0xfe) == X86_IO_OK && x.irq_pending);
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.ticks == 11 && x.rip == 0x400002);
    CHECK(pc_deliver(&pc) && pc.delivered[IRQ_PIT] == 1 && pc.pic[0].active == 1 && x.rip == 0x400080);
    u32 pic;
    CHECK(x.out(x.bus, 0x20, 1, 0x0b) == X86_IO_OK && x.in(x.bus, 0x20, 1, &pic) && pic == 1);
    x.ticks = 12;
    pc_tick(&pc);
    CHECK(!x.irq_pending && pc.pic[0].pending == 1 && x.event_at == 16);
    CHECK(x.out(x.bus, 0x20, 1, 0x61) == X86_IO_OK && !x.irq_pending && pc.pic[0].active == 1);
    CHECK(x.out(x.bus, 0x20, 1, 0x60) == X86_IO_OK && x.irq_pending && !pc.pic[0].active);
    CHECK(x.out(x.bus, 0x20, 1, 0x0a) == X86_IO_OK && x.in(x.bus, 0x20, 1, &pic) && pic == 1);
    CHECK(!pc_deliver(&pc) && pc.delivered[IRQ_PIT] == 1); // IF is clear inside the handler.
    CHECK(x.out(x.bus, 0x43, 1, 0x30) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK && x.event_at == 12 + 65536);
    x.ticks = x.event_at;
    pc_tick(&pc);
    CHECK(x.event_at == USIZE_MAX);
    CHECK(x.out(x.bus, 0x20, 1, 0x11) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x43, 1, 0x38) == X86_IO_OK && x.event_at == USIZE_MAX);
    CHECK(x.out(x.bus, 0x40, 1, 4) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK && x.event_at == x.ticks + 5);
    x.ticks += 4;
    pc_tick(&pc);
    CHECK(!pc.pic[0].pending);
    x.ticks++;
    pc_tick(&pc);
    CHECK(pc.pic[0].pending == 1 && x.event_at == USIZE_MAX);

    pc_init(&pc, &x);
    CHECK(x.out(x.bus, 0x4d1, 1, 0xff) == X86_IO_OK && x.in(x.bus, 0x4d1, 1, &pic) && pic == 0xde);
    CHECK(x.out(x.bus, 0x21, 1, 0xfb) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xa1, 1, 0xf7) == X86_IO_OK);
    pc_irq_line(&pc, IRQ_NET, true);
    CHECK(x.irq_pending);
    pc.pic[0].active = 1u << 2;
    pc.pic[1].active = 1u << (IRQ_NET - 8);
    CHECK(x.out(x.bus, 0xa0, 1, 0x20) == X86_IO_OK && !x.irq_pending);
    CHECK(x.out(x.bus, 0x20, 1, 0x20) == X86_IO_OK && x.irq_pending);
    pc_irq_line(&pc, IRQ_NET, false);
    CHECK(!x.irq_pending && !pc.pic[1].pending);
}

static void apic_store(X86 *x, u64 address, u32 value) {
    static const u8 code[] = {0x89, 0x03}; // mov [rbx], eax
    CHECK(x86_dma_write(x, 0x5000, code, sizeof code));
    x->rip = 0x400000;
    x->gpr[X86_BX] = address; x->gpr[X86_AX] = value;
    CHECK(x86_run(x, 1, 0) == X86_LIMIT);
}

static u32 apic_read(X86 *x, u64 address) {
    static const u8 code[] = {0x8b, 0x03}; // mov eax, [rbx]
    CHECK(x86_dma_write(x, 0x5000, code, sizeof code));
    x->rip = 0x400000;
    x->gpr[X86_BX] = address;
    CHECK(x86_run(x, 1, 0) == X86_LIMIT);
    return (u32)x->gpr[X86_AX];
}

static void apic_interrupts(Arena *a) {
    enum { LOCAL = 0x402000, ROUTER = 0x403000 };
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    debug_setup(&x, ram);
    Pc pc;
    pc_init(&pc, &x);
    x.idt_limit = 0x44f;
    pc.pic[0].mask = pc.pic[1].mask = 0xff;
    little_put(ram + 0x4010, 8, 0xfee00003);
    little_put(ram + 0x4018, 8, X86_IOAPIC_BASE | 3);
    little_put(ram + 0x6510, 8, 0x00408e0000080080ull);
    little_put(ram + 0x6540, 8, 0x00408e0000080090ull);
    apic_store(&x, LOCAL + 0xf0, 0x1ff);
    apic_store(&x, LOCAL + 0x3e0, 0xb); // Divide by one.
    apic_store(&x, LOCAL + 0x320, 0x41);
    u64 start = x.ticks;
    apic_store(&x, LOCAL + 0x380, 8);
    CHECK(x.apic.timer_at == start + 8 && apic_read(&x, LOCAL + 0x390) == 7);
    x86_set_bus_deadline(&x, start + 5);
    CHECK(x.event_at == start + 5);
    x.ticks = start + 5;
    CHECK(x86_run(&x, 1, 0) == X86_EVENT);
    pc_tick(&pc);
    CHECK(x.event_at == start + 8 && !x.apic.ready);
    x.ticks = start + 8;
    CHECK(x86_run(&x, 1, 0) == X86_EVENT);
    pc_tick(&pc);
    CHECK(x.apic.ready && x.apic.timer_at == USIZE_MAX);
    apic_store(&x, LOCAL + 0x80, 0x40);
    CHECK(!x.apic.ready);
    apic_store(&x, LOCAL + 0x80, 0);
    x.flags |= 0x200;
    CHECK(pc_deliver(&pc) && x.rip == 0x400080 && x.apic.delivered == 1);
    CHECK(apic_read(&x, LOCAL + 0xa0) == 0x40);
    apic_store(&x, LOCAL + 0xb0, 0);
    CHECK(apic_read(&x, LOCAL + 0xa0) == 0);

    apic_store(&x, LOCAL + 0x320, 0x20041);
    start = x.ticks;
    apic_store(&x, LOCAL + 0x380, 5);
    x.ticks = start + 17;
    pc_tick(&pc);
    CHECK(x.apic.ready && x.apic.timer_at == start + 20);
    x.flags |= 0x200;
    CHECK(pc_deliver(&pc) && x.apic.delivered == 2);
    apic_store(&x, LOCAL + 0xb0, 0);
    x86_set_bus_deadline(&x, start + 100);
    CHECK(x.event_at == start + 20);
    apic_store(&x, LOCAL + 0x380, 0);
    CHECK(x.event_at == start + 100);
    x86_set_bus_deadline(&x, USIZE_MAX);

    apic_store(&x, ROUTER, 0x10 + 2 * IRQ_DISK);
    apic_store(&x, ROUTER + 0x10, 0x8044); // Level-triggered vector 0x44.
    pc_irq_line(&pc, IRQ_DISK, true);
    CHECK(x.apic.ready && apic_read(&x, ROUTER + 0x10) == 0xc044);
    x.flags |= 0x200;
    CHECK(pc_deliver(&pc) && x.rip == 0x400090 && !x.apic.ready);
    apic_store(&x, LOCAL + 0xb0, 0);
    CHECK(x.apic.ready); // EOI while the device holds its line resubmits the interrupt.
    x.flags |= 0x200;
    CHECK(pc_deliver(&pc));
    pc_irq_line(&pc, IRQ_DISK, false);
    apic_store(&x, LOCAL + 0xb0, 0);
    CHECK(apic_read(&x, ROUTER + 0x10) == 0x8044 && !x.apic.ready);

    static const u8 wrmsr[] = {0x0f, 0x30};
    apic_store(&x, LOCAL + 0x320, 0x40041);
    CHECK(x86_dma_write(&x, 0x5000, wrmsr, sizeof wrmsr));
    x.rip = 0x400000;
    x.gpr[X86_CX] = 0x6e0; x.gpr[X86_DX] = 0;
    x.gpr[X86_AX] = start = x.ticks + 7;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.apic.timer_at == start);
    x.ticks = start - 1;
    pc_tick(&pc);
    CHECK(!x.apic.ready);
    x.ticks++;
    pc_tick(&pc);
    CHECK(x.apic.ready && x.apic.deadline_raised == 1 && !x.apic.tsc_deadline && x.apic.timer_at == USIZE_MAX);
}

static void smp_shared_memory(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 *cpus = new_array(a, X86, 2), *bsp = cpus, *ap = cpus + 1;
    debug_setup(bsp, ram);
    Pc pc;
    pc_init_cpus(&pc, cpus, 2, 1);
    CHECK(ap->wait_sipi && ap->apic_id == 1 && bsp->ram == ap->ram);
    little_put(ram + 0x4010, 8, 0xfee00003);
    little_put(ram + 0x4020, 8, 0x4003);
    little_put(ram + 0x6000, 8, 41);
    little_put(ram + 0x7000, 8, 42);
    static const u8 read[] = {0x48, 0x8b, 0x03}, write[] = {0x48, 0x89, 0x03}, halt[] = {0xf4};
    memcpy(ram + 0x5000, read, sizeof read);
    memcpy(ram + 0x5010, write, sizeof write);
    ram[0x5020] = halt[0];

    const u64 lapic = 0x402000;
    apic_store(bsp, lapic + 0x310, 1u << 24);
    apic_store(bsp, lapic + 0x300, 0xc500); // INIT assert.
    CHECK(ap->wait_sipi && !ap->mode64);
    apic_store(bsp, lapic + 0x300, 0x4607);
    CHECK(!ap->wait_sipi && ap->bootstrap16 && ap->rip == 0x7000 && ap->seg[X86_CS] == 0x700);
    apic_store(bsp, lapic + 0x300, 0x4608);
    CHECK(ap->rip == 0x7000); // An AP that left wait-for-SIPI ignores a retry.

    // Start the protected-mode fixture directly; the guest integration checks the real trampoline.
    ap->mode64 = true; ap->bootstrap16 = false;
    ap->cr0 = bsp->cr0; ap->cr3 = bsp->cr3; ap->cr4 = bsp->cr4; ap->efer = bsp->efer;
    memcpy(ap->seg, bsp->seg, sizeof ap->seg);
    CHECK(x86_dma_write(bsp, 0x5000, read, sizeof read));
    ap->rip = 0x400000; ap->gpr[X86_BX] = 0x401000;
    CHECK(x86_run(ap, 1, 0) == X86_LIMIT && ap->gpr[X86_AX] == 41);
    bsp->rip = 0x400010; bsp->gpr[X86_BX] = 0x404008; bsp->gpr[X86_AX] = 0x7003;
    CHECK(x86_run(bsp, 1, 0) == X86_LIMIT);
    ap->rip = 0x400000;
    CHECK(x86_run(ap, 1, 0) == X86_LIMIT && ap->gpr[X86_AX] == 42);
    u8 pte[8];
    little_put(pte, 8, 0x6003);
    CHECK(x86_dma_write(bsp, 0x4008, pte, sizeof pte));
    ap->rip = 0x400000;
    CHECK(x86_run(ap, 1, 0) == X86_LIMIT && ap->gpr[X86_AX] == 41);

    ap->gdt = bsp->gdt; ap->gdt_limit = bsp->gdt_limit;
    ap->idt = 0x401100; ap->idt_limit = 0x41f;
    ap->gpr[X86_SP] = 0x401f00;
    little_put(ram + 0x6500, 8, 0x00408e0000080080ull);
    apic_store(ap, lapic + 0xf0, 0x1ff);
    ap->flags |= 0x200; ap->rip = 0x400020;
    CHECK(x86_run(ap, 1, 0) == X86_HALTED);
    apic_store(bsp, lapic + 0x300, 0x40);
    CHECK(!bsp->apic.ready && ap->apic.ready);
    bsp->stop = X86_HALTED;
    pc_advance(&pc, max_size(bsp->ticks, ap->ticks));
    u64 handler = 0x400080;
    CHECK(pc_run_cpus(&pc, 1, &handler) == X86_REACHED && pc.last == ap && ap->apic.delivered == 1);
    CHECK(little_get(ram + 0x6ed8, 8) == 0x400021);
}

static void ap_bootstrap_stack(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 entry[] = {0x0f, 0x09, 0xea, 0x30, 0, 0, 6}; // wbinvd; ljmp 0x600:0x30
    static const u8 code[] = {
        0xb8, 0, 7,          // mov ax, 0x700
        0x8e, 0xd0,          // mov ss, ax
        0xbc, 0, 1,          // mov sp, 0x100
        0xe8, 2, 0,          // call near
        0xf4, 0x90,          // hlt; nop
        0x9c, 0x5b,          // pushf; pop bx
        0x66, 0x50,          // push eax
        0x66, 0x5a,          // pop edx
        0xc3,                // ret
    };
    memcpy(ram + 0x5000, entry, sizeof entry);
    memcpy(ram + 0x6030, code, sizeof code);
    X86 x;
    x86_init(&x, ram, 0x8000, 0x5000);
    x.bootstrap16 = true;
    x.cr0 = 16;
    x.seg[X86_CS] = 0x500;
    x.gpr[X86_AX] = 0xbeef0000;
    CHECK(x86_run(&x, 16, 0) == X86_HALTED);
    CHECK(x.rip == 0x603c && x.seg[X86_CS] == 0x600 && x.seg[X86_SS] == 0x700);
    CHECK(x.gpr[X86_SP] == 0x100 && x.gpr[X86_BX] == 2 && x.gpr[X86_DX] == 0xbeef0700);
    CHECK(little_get(ram + 0x70fe, 2) == 0x3b);
}

static void smp_clock(Arena *a) {
    u8 *ram = new_array(a, u8, 4096);
    X86 *cpus = new_array(a, X86, 4);
    static const u8 code[] = {0x0f, 0xa2, 0x0f, 0x31}; // cpuid; rdtsc
    memcpy(ram, code, sizeof code);
    x86_init(cpus, ram, 4096, 0);
    Pc pc;
    pc_init_cpus(&pc, cpus, 4, 1);
    for (u32 i = 0; i < 4; i++) {
        X86 *cpu = &cpus[i];
        cpu->wait_sipi = cpu->bootstrap16 = false;
        cpu->gpr[X86_AX] = 0xb;
        cpu->gpr[X86_CX] = 1;
        CHECK(pc_run_cpus(&pc, 1, 0) == X86_LIMIT && pc.last == cpu);
        CHECK(cpu->gpr[X86_AX] == 2 && cpu->gpr[X86_BX] == 4 &&
            cpu->gpr[X86_CX] == 0x201 && cpu->gpr[X86_DX] == i);
    }
    for (u32 i = 0; i < 4; i++) {
        CHECK(pc_run_cpus(&pc, 1, 0) == X86_LIMIT && pc.last == &cpus[i]);
        CHECK(cpus[i].gpr[X86_AX] == 4 + i);
    }
}

static void smp_locked_counter(Arena *a) {
    u8 *ram = new_array(a, u8, 4096);
    X86 *cpus = new_array(a, X86, 2);
    static const u8 code[] = {0xf0, 0xff, 0x03, 0xff, 0xc9, 0x75, 0xf9, 0xf4}; // lock inc [ebx]; dec ecx; jnz; hlt
    memcpy(ram, code, sizeof code);
    x86_init(cpus, ram, 4096, 0);
    Pc pc;
    pc_init_cpus(&pc, cpus, 2, 1);
    cpus[1].wait_sipi = cpus[1].bootstrap16 = false;
    cpus[1].cr0 = cpus[0].cr0;
    for (u32 i = 0; i < 2; i++) {
        cpus[i].gpr[X86_BX] = 0x200;
        cpus[i].gpr[X86_CX] = 512;
    }
    X86Stop state = X86_LIMIT;
    for (u32 i = 0; state == X86_LIMIT && i < 20; i++) state = pc_run_cpus(&pc, PC_CPU_SLICE, 0);
    CHECK(state == X86_HALTED && little_get(ram + 0x200, 4) == 1024);
    CHECK(cpus[0].retired == 1537 && cpus[1].retired == 1537 && pc_now(&pc) == 3074);
}

#ifdef __APPLE__
static void worker_register_boundary(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 code[] = {
        0x90,                    // nop, to warm the validated execute mapping
        0x83, 0xc0, 0x03,        // add eax, 3
        0x89, 0x03,              // mov [rbx], eax
        0x0f, 0x31,              // rdtsc
    };
    memcpy(ram + 0x5000, code, sizeof code);
    X86 x;
    paged(&x, ram);
    const u32 tables[] = {0x1000, 0x2000, 0x3010, 0x4000, 0x4008};
    for (u32 i = 0; i < sizeof tables / sizeof *tables; i++) ram[tables[i]] |= 4;
    x.cpl = 3;
    x.gpr[X86_BX] = 0x401000;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x86_register_candidate(&x));
    CHECK(x86_run_registers(&x, 4) == 1 && x.ticks == 2 && x.retired == 2 && x.rip == 0x400004);
    CHECK(!little_get(ram + 0x6000, 4) && !x86_register_candidate(&x));
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && little_get(ram + 0x6000, 4) == 3);
    CHECK(!x86_register_candidate(&x));
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.gpr[X86_AX] == 3);
}
#endif

static void divide(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    static const u8 code[] = {0x48, 0xf7, 0xf1, 0xf4}; // div rcx; hlt
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    x.gpr[X86_DX] = 1; x.gpr[X86_CX] = 3;
    const X86 initial = x;
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.gpr[X86_AX] == 0x5555555555555555ull && x.gpr[X86_DX] == 1);
    x = initial;
    x.gpr[X86_CX] = 1;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.rip == initial.rip && x.gpr[X86_DX] == 1 && !x.gpr[X86_AX]);

    ram[0x5002] = 0xf9; // idiv rcx
    x = initial;
    x.gpr[X86_AX] = 0x8000000000000000ull; x.gpr[X86_DX] = USIZE_MAX; x.gpr[X86_CX] = USIZE_MAX;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 0 && x.gpr[X86_AX] == 0x8000000000000000ull);
    x = initial;
    x.gpr[X86_AX] = 0x8000000000000000ull; x.gpr[X86_DX] = USIZE_MAX; x.gpr[X86_CX] = 1;
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.gpr[X86_AX] == 0x8000000000000000ull && !x.gpr[X86_DX]);
}

static void atomics(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 code[] = {0xf0, 0x0f, 0xb1, 0x0f, 0xf4}; // lock cmpxchg [rdi], ecx; hlt
    memcpy(ram + 0x5000, code, sizeof code);
    little_put(ram + 0x6000, 4, 42);
    X86 x;
    paged(&x, ram);
    x.gpr[X86_DI] = 0x401000;
    x.gpr[X86_AX] = 13; x.gpr[X86_CX] = 17; x.flags = 0x42;
    const X86 initial = x;
    little_put(ram + 0x4008, 8, 0x6001);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_error == 3 && x.gpr[X86_AX] == 13 && x.flags == 0x42);
    CHECK(little_get(ram + 0x6000, 4) == 42);
    x = initial;
    little_put(ram + 0x4008, 8, 0);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_error == 2 && x.cr2 == 0x401000);
    x = initial;
    little_put(ram + 0x4008, 8, 0x6003);
    ram[0x5003] = 0xc8; // Same operation with a register destination: invalid LOCK.
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 6 && x.gpr[X86_AX] == 13);
}

static void segment_base(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 code[] = {
        0xf3, 0x48, 0x0f, 0xae, 0xd0, // wrfsbase rax
        0xf3, 0x48, 0x0f, 0xae, 0xc1, // rdfsbase rcx
        0x64, 0x8b, 0x14, 0x25, 0, 0, 0, 0, // mov edx, fs:[0]
        0x0f, 0x01, 0x3f, 0xf4, // invlpg [rdi]; hlt
    };
    memcpy(ram + 0x5000, code, sizeof code);
    little_put(ram + 0x6000, 4, 42);
    X86 x;
    paged(&x, ram);
    x.gpr[X86_AX] = 0x401000;
    x.gpr[X86_DI] = 0x402000; // An unmapped INVLPG operand is not dereferenced.
    const X86 initial = x;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 6 && !x.fs_base);
    x = initial;
    x.cr4 |= 1ull << 16;
    CHECK(x86_run(&x, 5, 0) == X86_HALTED && x.gpr[X86_CX] == 0x401000 && x.gpr[X86_DX] == 42);

    static const u8 msr[] = {0x0f, 0x30, 0x0f, 0x32, 0xf4}; // wrmsr; rdmsr; hlt
    memcpy(ram + 0x5000, msr, sizeof msr);
    x = initial;
    x.gpr[X86_CX] = 0xc0000100;
    CHECK(x86_run(&x, 3, 0) == X86_HALTED && x.fs_base == 0x401000 && x.gpr[X86_AX] == 0x401000);
}

static void decoder_bounds(Arena *a) {
    u8 *ram = new_array(a, u8, 16);
    X86 x;
    x86_init(&x, ram, 16, 15);
    ram[15] = 0xb8;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.rip == 15 && x.fault_address == 16);
    CHECK(x.gpr[X86_AX] == 0 && x.retired == 0);
    memset(ram, 0x66, 16);
    x86_init(&x, ram, 16, 0);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && text_equal(x.why, "instruction exceeds 15 bytes"));
    ram[0] = 0xf1;
    x86_init(&x, ram, 16, 0);
    CHECK(x86_run(&x, 1, 0) == X86_UNSUPPORTED && x.opcode == 0xf1 && x.retired == 0);
    ram[0] = 0x0f; ram[1] = 0x0b;
    x86_init(&x, ram, 16, 0);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.opcode == 0x0f0b && x.retired == 0);
}

static void fetch_boundary(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 head[] = {0x48, 0xb8, 0x88, 0x77}; // movabs rax, imm64
    static const u8 tail[] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0xf4};
    memcpy(ram + 0x5ffc, head, sizeof head);
    memcpy(ram + 0x7000, tail, sizeof tail);
    X86 x;
    paged(&x, ram);
    x.rip = 0x400ffc;
    x.gpr[X86_AX] = 57;
    little_put(ram + 0x4008, 8, 0x8000000000007003ull);
    const X86 at = x;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.rip == at.rip && x.fault_address == 0x401000);
    CHECK(x.gpr[X86_AX] == 57 && x.retired == 0 && text_equal(x.why, "fetch from non-executable page"));
    little_put(ram + 0x4008, 8, 0x7003);
    x = at;
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.gpr[X86_AX] == 0x1122334455667788ull);
}

static void page_memo(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 remap_data[] = {
        0x48, 0x8b, 0x04, 0x25, 0x20, 0x10, 0x40, 0,             // mov rax, [0x401020]
        0x48, 0xc7, 0x04, 0x25, 0x08, 0x10, 0x40, 0, 3, 0x60, 0, 0, // map page via its own alias
        0x48, 0x8b, 0x14, 0x25, 0x20, 0x10, 0x40, 0,             // mov rdx, [0x401020]
        0xf4,
    };
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, remap_data, sizeof remap_data);
    little_put(ram + 0x4008, 8, 0x4003);
    little_put(ram + 0x4020, 8, 41);
    little_put(ram + 0x6020, 8, 42);
    CHECK(x86_run(&x, 4, 0) == X86_HALTED && x.gpr[X86_AX] == 41 && x.gpr[X86_DX] == 42);

    // A read memo must not authorize a subsequent write.
    paged(&x, ram);
    little_put(ram + 0x4008, 8, 0x4001);
    CHECK(x86_run(&x, 4, 0) == X86_FAULT && x.retired == 1 && x.fault_address == 0x401008);
    CHECK(text_equal(x.why, "write to read-only page") && little_get(ram + 0x4008, 8) == 0x4021);

    static const u8 remap_code[] = {
        0x48, 0xb8, 3, 0x50, 0, 0, 0, 0, 0, 0x80,                // movabs rax, NX | 0x5003
        0x48, 0x89, 0x04, 0x25, 0x00, 0x10, 0x40, 0,              // mov [0x401000], rax
        0xf4,
    };
    paged(&x, ram);
    memcpy(ram + 0x5000, remap_code, sizeof remap_code);
    little_put(ram + 0x4008, 8, 0x4003);
    CHECK(x86_run(&x, 3, 0) == X86_FAULT && x.retired == 2 && x.fault_address == 0x400012);
    CHECK(text_equal(x.why, "fetch from non-executable page"));

    static const u8 switch_root[] = {
        0xb8, 0, 0x70, 0, 0, // mov eax, replacement CR3
        0x0f, 0x22, 0xd8,    // mov cr3, rax
        0xf4,
    };
    paged(&x, ram);
    memcpy(ram + 0x5000, switch_root, sizeof switch_root);
    CHECK(x86_run(&x, 3, 0) == X86_FAULT && x.retired == 2 && x.cr3 == 0x7000);
    CHECK(x.fault_address == 0x400008 && text_equal(x.why, "page not present"));

    paged(&x, ram);
    static const u8 reread[] = {0x48, 0x8b, 0x03, 0xeb, 0xfb}; // mov rax, [rbx]; jmp back
    memcpy(ram + 0x5000, reread, sizeof reread);
    little_put(ram + 0x6000, 8, 41);
    little_put(ram + 0x7000, 8, 42);
    x.gpr[X86_BX] = 0x401000;
    CHECK(x86_run(&x, 2, 0) == X86_LIMIT && x.gpr[X86_AX] == 41);
    u8 pte[8];
    little_put(pte, 8, 0x7003);
    CHECK(x86_dma_write(&x, 0x4008, pte, sizeof pte));
    CHECK(x86_run(&x, 2, 0) == X86_LIMIT && x.gpr[X86_AX] == 42);
    little_put(pte, 8, 0x8000000000005003ull);
    CHECK(x86_dma_write(&x, 0x4000, pte, sizeof pte));
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.cr2 == 0x400000);
}

static void decoded_coherence(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    X86 x;
    paged(&x, ram);
    static const u8 code[] = {0x48, 0x8b, 0x43, 8, 0xeb, 0xfa}; // mov rax, [rbx+8]; jmp back
    static const u8 patch[] = {0xc6, 0x41, 3, 0x18, 0xeb, 0xea}; // mov byte [rcx+3], 24; jmp loop
    memcpy(ram + 0x5000, code, sizeof code);
    memcpy(ram + 0x5010, patch, sizeof patch);
    little_put(ram + 0x4008, 8, 0x5003);
    for (u32 i = 1; i <= 4; i++) little_put(ram + 0x5100 + 8 * i, 8, 40 + i);
    x.gpr[X86_BX] = 0x401100;
    x.gpr[X86_CX] = 0x401000;
    CHECK(x86_run(&x, 6, 0) == X86_LIMIT && x.gpr[X86_AX] == 41);
    x.gpr[X86_BX] += 8;
    CHECK(x86_run(&x, 2, 0) == X86_LIMIT && x.gpr[X86_AX] == 42);
    u8 displacement = 16;
    CHECK(x86_dma_write(&x, 0x5003, &displacement, 1));
    CHECK(x86_run(&x, 2, 0) == X86_LIMIT && x.gpr[X86_AX] == 43);
    x.rip = 0x400010;
    CHECK(x86_run(&x, 3, 0) == X86_LIMIT && x.gpr[X86_AX] == 44);
}

static void large_page_bits(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000);
    static const u8 code[] = {0x48, 0x8b, 0x03, 0x48, 0x89, 0x03}; // mov rax, [rbx]; mov [rbx], rax
    X86 x;
    paged(&x, ram);
    memcpy(ram + 0x5000, code, sizeof code);
    little_put(ram + 0x3018, 8, 0x83);
    little_put(ram + 0x700, 8, 42);
    x.gpr[X86_BX] = 0x600700;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.gpr[X86_AX] == 42);
    CHECK(little_get(ram + 0x1000, 8) == 0x2023 && little_get(ram + 0x2000, 8) == 0x3023);
    CHECK(little_get(ram + 0x3018, 8) == 0xa3);
    x.gpr[X86_AX] = 43;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && little_get(ram + 0x700, 8) == 43);
    CHECK(little_get(ram + 0x3018, 8) == 0xe3);

    u8 entry[8];
    little_put(entry, 8, 0x81);
    CHECK(x86_dma_write(&x, 0x3018, entry, sizeof entry));
    x.rip = 0x400003;
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_error == 3 && x.cr2 == 0x600700);
    CHECK(!(little_get(ram + 0x3018, 8) & 0x40) && little_get(ram + 0x700, 8) == 43);
}

static void loader(Arena *a) {
    enum { RAM = 2 * MiB };
    u8 *ram = new_array(a, u8, RAM);
    u8 image[41] = {0};
    u8 *h = image + 8;
    u32 flags = 0x10002, magic = 0x1badb002;
    little_put(h, 4, magic); little_put(h + 4, 4, flags); little_put(h + 8, 4, 0u - magic - flags);
    little_put(h + 12, 4, MiB + 8); little_put(h + 16, 4, MiB);
    little_put(h + 20, 4, MiB + sizeof image); little_put(h + 24, 4, MiB + 4096);
    little_put(h + 28, 4, MiB + 40); image[40] = 0xf4;
    X86 x;
    CHECK(multiboot_load(&x, ram, RAM, image, sizeof image - 1));
    CHECK(ram[MiB + 8] == 0);
    little_put(h + 24, 4, RAM + 1);
    CHECK(multiboot_load(&x, ram, RAM, image, sizeof image));
    little_put(h + 24, 4, MiB + 4096);
    ram[MiB + sizeof image] = 0xff;
    CHECK(!multiboot_load(&x, ram, RAM, image, sizeof image));
    CHECK(x.rip == MiB + 40 && x.gpr[X86_AX] == 0x2badb002 && x.gpr[X86_BX] == 0x5000);
    CHECK(ram[MiB + 40] == 0xf4 && !ram[MiB + sizeof image]);
    CHECK(little_get(ram + 0x5000 + 44, 4) == 72 && little_get(ram + 0x5000 + 48, 4) == 0x5100);
    CHECK(x86_run(&x, 1, 0) == X86_HALTED);
}

static void elf_loader(Arena *a) {
    enum { RAM = 2 * MiB, LOAD = 0x5000 };
    u8 *ram = new_array(a, u8, RAM), image[0x220] = {0};
    memcpy(image, "\x7f" "ELF\2\1\1", 7);
    little_put(image + 16, 2, 2); little_put(image + 18, 2, 62); little_put(image + 20, 4, 1);
    little_put(image + 24, 8, LOAD + 0x10); little_put(image + 32, 8, 64);
    little_put(image + 52, 2, 64); little_put(image + 54, 2, 56); little_put(image + 56, 2, 1);
    u8 *ph = image + 64;
    little_put(ph, 4, 1); little_put(ph + 4, 4, 5); little_put(ph + 8, 8, 0x100);
    little_put(ph + 16, 8, LOAD); little_put(ph + 24, 8, LOAD);
    little_put(ph + 32, 8, 0x11); little_put(ph + 40, 8, 0x80); little_put(ph + 48, 8, 0x100);
    image[0x110] = 0xf4;
    u8 *mb = image + 0x200;
    little_put(mb, 4, 0xe85250d6); little_put(mb + 8, 4, 24);
    little_put(mb + 12, 4, 0u - 0xe85250d6u - 24u); little_put(mb + 20, 4, 8);

    X86 x;
    ram[LOAD + 0x11] = 0xa5;
    CHECK(text_equal(multiboot2_load(&x, ram, RAM, image, 0x217), "invalid Multiboot 2 x86 header"));
    little_put(mb + 16, 2, 5);
    CHECK(text_equal(multiboot2_load(&x, ram, RAM, image, sizeof image), "unsupported required Multiboot 2 header tag"));
    little_put(mb + 16, 2, 0);
    little_put(ph + 4, 4, 4);
    CHECK(text_equal(multiboot2_load(&x, ram, RAM, image, sizeof image), "ELF entry is not in an executable file-backed segment"));
    little_put(ph + 4, 4, 5);
    memcpy(ph + 56, ph, 56);
    little_put(image + 56, 2, 2);
    CHECK(text_equal(multiboot2_load(&x, ram, RAM, image, sizeof image), "overlapping ELF load segments"));
    little_put(image + 56, 2, 1);
    CHECK(ram[LOAD + 0x11] == 0xa5);
    CHECK(!multiboot2_load(&x, ram, RAM, image, sizeof image));
    CHECK(ram[LOAD + 0x10] == 0xf4 && !ram[LOAD + 0x11] && x.rip == LOAD + 0x10);
    CHECK(x.gpr[X86_AX] == 0x36d76289 && x.gpr[X86_BX] == LOAD + 0x1000);
    const u8 *info = ram + x.gpr[X86_BX];
    CHECK(little_get(info, 4) == 120 && little_get(info + 24, 4) == 6 &&
        little_get(info + 28, 4) == 88 && little_get(info + 116, 4) == 8);
    CHECK(x86_run(&x, 1, 0) == X86_HALTED);
}

static void linux_loader(Arena *a) {
    enum { RAM = 64 * MiB, KERNEL = 16 * MiB, PARAM = 0x9000, SETUP = 1024, CODE = 0x200 };
    u8 *ram = arena_alloc(a, RAM, 1), image[SETUP + CODE + 15] = {0};
    static const u8 initrd[] = {1, 2, 3};
    static const u8 code[] = {
        0x6a, 0x10,                             // push 0x10
        0x48, 0x8d, 5, 5, 0, 0, 0,             // lea rax, [rip + 5]
        0x50, 0x48, 0xcb, 0x0f, 0x0b, 0xf4,    // push rax; lretq; ud2; hlt
    };
    image[0x1f1] = 1; image[0x201] = 0x66; image[0x211] = 1; image[0x234] = 1;
    little_put(image + 0x1fe, 2, 0xaa55);
    memcpy(image + 0x202, "HdrS", 4);
    little_put(image + 0x206, 2, 0x20f);
    little_put(image + 0x22c, 4, RAM - 1);
    little_put(image + 0x230, 4, 2 * MiB);
    little_put(image + 0x236, 2, 1);
    little_put(image + 0x238, 4, 32);
    little_put(image + 0x258, 8, KERNEL);
    little_put(image + 0x260, 4, 2 * MiB);
    memcpy(image + SETUP + CODE, code, sizeof code);

    X86 x;
    ram[PARAM] = 91;
    CHECK(linux_bzimage(image, sizeof image));
    CHECK(text_equal(linux_load(&x, ram, RAM, image, SETUP + CODE, 0, 0, ""),
        "truncated Linux protected-mode payload"));
    CHECK(text_equal(linux_load(&x, ram, KERNEL, image, sizeof image, 0, 0, ""),
        "Linux preferred load and initialization range does not fit guest RAM"));
    little_put(image + 0x22c, 4, KERNEL + MiB - 1);
    CHECK(text_equal(linux_load(&x, ram, RAM, image, sizeof image, initrd, sizeof initrd, ""),
        "Linux initrd overlaps the kernel initialization range"));
    CHECK(ram[PARAM] == 91);
    little_put(image + 0x22c, 4, RAM - 1);
    CHECK(!linux_load(&x, ram, RAM, image, sizeof image, initrd, sizeof initrd, "console=ttyS0"));
    CHECK(x.rip == KERNEL + CODE && x.gpr[X86_SI] == PARAM && x.mode64 && x.cpl == 0);
    CHECK(!memcmp(ram + KERNEL + CODE, code, sizeof code));
    CHECK(little_get(ram + PARAM + 0x218, 4) == RAM - 4096 &&
        little_get(ram + PARAM + 0x21c, 4) == sizeof initrd && !memcmp(ram + RAM - 4096, initrd, sizeof initrd));
    CHECK(text_equal((const char *)ram + little_get(ram + PARAM + 0x228, 4), "console=ttyS0"));
    CHECK(ram[PARAM + 0x1e8] == 3 && little_get(ram + PARAM + 0x2d0 + 48, 8) == RAM - MiB);
    u64 stack = x.gpr[X86_SP];
    CHECK(x86_run(&x, 5, 0) == X86_HALTED && x.gpr[X86_SP] == stack && x.seg[X86_CS] == 0x10);

    linux_apic_tables(&x, PC_MAX_CPUS);
    const u8 *rsdp = ram + little_get(ram + PARAM + 0x70, 8);
    const u8 *xsdt = ram + little_get(rsdp + 24, 8);
    const u8 *madt = ram + little_get(xsdt + 36, 8);
    const u8 *fadt = ram + little_get(xsdt + 44, 8);
    const u8 *dsdt = ram + little_get(fadt + 140, 8);
    CHECK(!memcmp(madt, "APIC", 4) && little_get(madt + 4, 4) == 56 + 8 * PC_MAX_CPUS);
    CHECK(!memcmp(fadt, "FACP", 4) && !memcmp(dsdt, "DSDT", 4));
    for (u8 id = 0; id < PC_MAX_CPUS; id++) {
        const u8 *entry = madt + 44 + 8 * id;
        CHECK(entry[0] == 0 && entry[1] == 8 && entry[3] == id && little_get(entry + 4, 4) == 1);
    }
    const u8 *ioapic = madt + 44 + 8 * PC_MAX_CPUS;
    CHECK(ioapic[0] == 1 && ioapic[1] == 12 && little_get(ioapic + 4, 4) == X86_IOAPIC_BASE);
    CHECK(ioapic[2] >= PC_MAX_CPUS);
    Pc pc;
    pc_init(&pc, &x);
    u64 io_id = (u64)ioapic[2] << 24;
    CHECK(x.ioapic_mmio(x.bus, 0x10, 4, true, &io_id));
    io_id = 0;
    CHECK(x.ioapic_mmio(x.bus, 0x10, 4, false, &io_id) && io_id == (u64)ioapic[2] << 24);
}

static void legacy_ports(Arena *a) {
    u8 *ram = new_array(a, u8, 4096);
    X86 x;
    x86_init(&x, ram, 4096, 0);
    Pc pc;
    pc_init(&pc, &x);
    u32 value;
    CHECK(x.out(x.bus, 0xcf8, 4, 0x80001234) == X86_IO_OK);
    CHECK(x.in(x.bus, 0xcf8, 4, &value) && value == 0x80001234);
    CHECK(x.in(x.bus, 0xcfc, 4, &value) && value == 0xffffffffu);
    CHECK(x.in(x.bus, 0xcfe, 2, &value) && value == 0xffff);
    CHECK(!x.in(x.bus, 0xcfd, 2, &value));
    CHECK(x.out(x.bus, 0x43, 1, 0xb0) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x42, 1, 10) == X86_IO_OK && x.out(x.bus, 0x42, 1, 1) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x61, 1, 1) == X86_IO_OK);
    x.ticks = 7;
    CHECK(x.out(x.bus, 0x43, 1, 0x80) == X86_IO_OK);
    x.ticks = 20;
    CHECK(x.in(x.bus, 0x42, 1, &value) && value == 3);
    CHECK(x.in(x.bus, 0x42, 1, &value) && value == 1);
    CHECK(x.out(x.bus, 0x61, 1, 0) == X86_IO_OK);
    x.ticks = 500;
    CHECK(x.in(x.bus, 0x61, 1, &value) && !value);
    CHECK(x.out(x.bus, 0x61, 1, 1) == X86_IO_OK);
    x.ticks = 750;
    CHECK(x.in(x.bus, 0x61, 1, &value) && value == 0x21);
}

static void rtc_vga(Arena *a) {
    u8 *ram = new_array(a, u8, 4096);
    X86 x;
    x86_init(&x, ram, 4096, 0);
    Pc pc;
    pc_init(&pc, &x);
    u32 value;
    x.ticks = (59ull * 86400 + 59) * PIT_HZ;
    CHECK(x.out(x.bus, 0x70, 1, 0x87) == X86_IO_OK && x.in(x.bus, 0x70, 1, &value) && value == 0x87);
    CHECK(x.in(x.bus, 0x71, 1, &value) && value == 0x29); // February 29, 2000.
    CHECK(x.out(x.bus, 0x70, 1, 0) == X86_IO_OK && x.in(x.bus, 0x71, 1, &value) && value == 0x59);
    CHECK(x.out(x.bus, 0x70, 1, 0x0b) == X86_IO_OK && x.out(x.bus, 0x71, 1, 6) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x70, 1, 0) == X86_IO_OK && x.in(x.bus, 0x71, 1, &value) && value == 59);
    CHECK(x.out(x.bus, 0x70, 1, 0x0c) == X86_IO_OK && x.in(x.bus, 0x71, 1, &value) && value == 0x10);
    CHECK(x.in(x.bus, 0x71, 1, &value) && value == 0);

    CHECK(x.out(x.bus, 0x3c0, 1, 4) == X86_IO_OK); // Abandon this index write.
    CHECK(x.in(x.bus, 0x3da, 1, &value));
    CHECK(x.out(x.bus, 0x3c0, 1, 0x21) == X86_IO_OK && x.out(x.bus, 0x3c0, 1, 0x0e) == X86_IO_OK);
    CHECK(x.in(x.bus, 0x3c1, 1, &value) && value == 0x0e);
    CHECK(x.out(x.bus, 0x3c8, 1, 255) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x3c9, 1, 0x7f) == X86_IO_OK && x.out(x.bus, 0x3c9, 1, 24) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x3c9, 1, 0) == X86_IO_OK && x.in(x.bus, 0x3c8, 1, &value) && !value);
    CHECK(x.out(x.bus, 0x3c7, 1, 255) == X86_IO_OK);
    CHECK(x.in(x.bus, 0x3c9, 1, &value) && value == 63);
    CHECK(x.in(x.bus, 0x3c9, 1, &value) && value == 24);
    CHECK(x.out(x.bus, 0x3d4, 2, 0xa50e) == X86_IO_OK && x.in(x.bus, 0x3d5, 1, &value) && value == 0xa5);
}

static void disk_descriptor(u8 *p, u64 address, u32 bytes, u16 flags, u16 next) {
    little_put(p, 8, address); little_put(p + 8, 4, bytes);
    little_put(p + 12, 2, flags); little_put(p + 14, 2, next);
}

static bool reject_net_send(void *arg, const u8 *frame, u32 size) {
    (void)arg;
    (void)frame;
    (void)size;
    die("emu check: invalid virtio-net descriptor reached host send");
}

static u32 empty_net_receive(void *arg, u8 *frame) {
    (void)arg;
    (void)frame;
    return 0;
}

static void virtio_net_bounds(Arena *a) {
    u8 *ram = new_array(a, u8, 0x9000);
    X86 x;
    x86_init(&x, ram, 0x9000, 0);
    Pc pc;
    pc_init(&pc, &x);
    pc_attach_net(&pc, reject_net_send, empty_net_receive, 0);
    u32 value;
    CHECK(x.out(x.bus, 0xcf8, 4, 0x80000800) == X86_IO_OK);
    CHECK(x.in(x.bus, 0xcfc, 4, &value) && value == 0x10001af4);
    CHECK(x.out(x.bus, 0xcf8, 4, 0x80000900) == X86_IO_OK);
    CHECK(x.in(x.bus, 0xcfc, 4, &value) && value == 0xffffffffu);
    CHECK(x.out(x.bus, 0xcf8, 4, 0x80000810) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xcfc, 4, 0xffffffffu) == X86_IO_OK);
    CHECK(x.in(x.bus, 0xcfc, 4, &value) && value == 0xffffffe1u);
    CHECK(x.out(x.bus, 0xcfc, 4, 0xc001) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xcf8, 4, 0x80000804) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xcfc, 2, 5) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xc004, 4, 1u << 5) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xc008, 4, 1) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xc00e, 2, 1) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xc008, 4, 4) == X86_IO_OK);
    CHECK(x.out(x.bus, 0xc012, 1, 7) == X86_IO_OK);
    disk_descriptor(ram + 0x4000, 0x8ff0, 24, 0, 0);
    little_put(ram + 0x5002, 2, 1);
    CHECK(!pc_net_service(&pc));
    CHECK(!little_get(ram + 0x6002, 2) && !pc.net.sent);
}

static void disk_write_register(X86 *x, u32 offset, u32 value) {
    u64 n = value;
    CHECK(x->mmio(x->bus, offset, 4, true, &n));
}

static void readonly_disk(Arena *a) {
    u8 *ram = new_array(a, u8, 0x8000), *image = new_array(a, u8, 1024);
    image[512] = 0x42; image[1023] = 0xff;
    X86 x;
    x86_init(&x, ram, 0x8000, 0);
    Pc pc;
    pc_init(&pc, &x);
    CHECK(!pc_attach_disk(&pc, image, 1023));
    CHECK(pc_attach_disk(&pc, image, 1024));

    static const u8 code[] = {0xa1, 8, 0, 0, 0xd0, 0xf4}; // mov eax, [0xd0000008]; hlt
    memcpy(ram, code, sizeof code);
    CHECK(x86_run(&x, 2, 0) == X86_HALTED && x.gpr[X86_AX] == 2);
    u64 value;
    CHECK(x.mmio(x.bus, 0x010, 4, false, &value) && value == 32);
    CHECK(x.mmio(x.bus, 0x100, 8, false, &value) && value == 2);
    disk_write_register(&x, 0x028, 4096);
    disk_write_register(&x, 0x070, 0); // Linux sets the legacy transport page size before resetting the device.
    disk_write_register(&x, 0x020, 32);
    disk_write_register(&x, 0x038, 8);
    disk_write_register(&x, 0x03c, 4096);
    disk_write_register(&x, 0x040, 1);
    disk_write_register(&x, 0x070, 7);

    disk_descriptor(ram + 0x1000, 0x3000, 16, 1, 1);
    disk_descriptor(ram + 0x1010, 0x4000, 256, 3, 2);
    disk_descriptor(ram + 0x1020, 0x5000, 256, 3, 3);
    disk_descriptor(ram + 0x1030, 0x3100, 1, 2, 0);
    little_put(ram + 0x3008, 8, 1);
    little_put(ram + 0x1082, 2, 1);
    disk_write_register(&x, 0x050, 0);
    CHECK(ram[0x4000] == 0x42 && ram[0x50ff] == 0xff && ram[0x3100] == 0);
    CHECK(little_get(ram + 0x2002, 2) == 1 && little_get(ram + 0x2008, 4) == 513);
    CHECK(pc.disk.requests == 1 && pc.disk.bytes_read == 512 && pc.pic[0].pending == 1u << IRQ_DISK);
    disk_write_register(&x, 0x064, 1);
    CHECK(x.mmio(x.bus, 0x060, 4, false, &value) && value == 0);

    little_put(ram + 0x3000, 4, 1); // Guest write request must fail without modifying the media.
    ram[0x4000] = 7;
    little_put(ram + 0x1082, 2, 2);
    disk_write_register(&x, 0x050, 0);
    CHECK(ram[0x3100] == 1 && image[512] == 0x42 && pc.disk.bytes_read == 512);

    little_put(ram + 0x3000, 4, 0);
    little_put(ram + 0x3008, 8, 2);
    little_put(ram + 0x1082, 2, 3);
    disk_write_register(&x, 0x050, 0);
    CHECK(ram[0x3100] == 1 && ram[0x4000] == 7);

    disk_descriptor(ram + 0x1010, 0x8000, 256, 3, 2);
    little_put(ram + 0x1082, 2, 4);
    value = 0;
    CHECK(!x.mmio(x.bus, 0x050, 4, true, &value) && little_get(ram + 0x2002, 2) == 3);
}

static int fixed_random(u8 *out, usize size) {
    if (size != 2) return -1;
    out[0] = 0x34;
    out[1] = 0x12;
    return 0;
}

static void random_instructions(Arena *a) {
    u8 *ram = new_array(a, u8, 4096);
    static const u8 code[] = {0x66, 0x0f, 0xc7, 0xf0, 0x0f, 0xc7, 0xf9}; // rdrand ax; rdseed ecx.
    memcpy(ram, code, sizeof code);
    X86 x;
    x86_init(&x, ram, 4096, 0);
    CHECK(x86_run(&x, 1, 0) == X86_FAULT && x.fault_vector == 6);
    x86_init(&x, ram, 4096, 0);
    x.random = fixed_random;
    x.gpr[X86_AX] = 0xaaaa5678;
    x.gpr[X86_CX] = 0xbbbbbbbb;
    x.flags = 0x8d6;
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.gpr[X86_AX] == 0xaaaa1234 && x.flags == 3);
    CHECK(x86_run(&x, 1, 0) == X86_LIMIT && x.gpr[X86_CX] == 0 && x.flags == 2);
}

static void (*const tests[])(Arena *) = {
    execution, arithmetic, paging, address_override, xmm_integer, xmm_scalar_double, simd_environment, x87_binary80,
    debug_exceptions, atomic_pair_faults,
    task_register, user_entry, repeat_bounds, repeat_bulk, string_compare,
    interrupt_wake, timer_pic, apic_interrupts, smp_shared_memory, ap_bootstrap_stack, smp_clock, smp_locked_counter,
#ifdef __APPLE__
    worker_register_boundary,
#endif
    divide, atomics, segment_base, random_instructions,
    decoder_bounds, fetch_boundary, page_memo, decoded_coherence, large_page_bits, loader, elf_loader,
    linux_loader, legacy_ports, rtc_vga, readonly_disk, virtio_net_bounds,
};

static bool run_tests(void *arg, usize begin, usize end, Ctx *ctx) {
    (void)arg;
    Scratch scratch = scratch_begin(ctx, 0);
    for (usize i = begin; i < end; i++) {
        usize mark = arena_mark(scratch.arena);
        tests[i](scratch.arena);
        arena_rewind(scratch.arena, mark);
    }
    scratch_end(scratch);
    return true;
}

int tool_main(Ctx *ctx, int argc, char **argv) {
    (void)argc; (void)argv;
    CHECK(par_for(ctx, sizeof tests / sizeof *tests, 1, run_tests, 0));
    static const char ok[] = "PASS: x86 execution, paging and translation coherence, privilege transitions, PIT/PIC wake, repeat budget and Multiboot loaders\n";
    write_all(1, ok, sizeof ok - 1);
    return 0;
}
