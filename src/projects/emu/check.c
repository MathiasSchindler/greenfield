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
    x.ticks = 12;
    pc_tick(&pc);
    CHECK(!x.irq_pending && pc.pic[0].pending == 1 && x.event_at == 16);
    CHECK(x.out(x.bus, 0x20, 1, 0x20) == X86_IO_OK && x.irq_pending && !pc.pic[0].active);
    CHECK(!pc_deliver(&pc) && pc.delivered[IRQ_PIT] == 1); // IF is clear inside the handler.
    CHECK(x.out(x.bus, 0x43, 1, 0x30) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK);
    CHECK(x.out(x.bus, 0x40, 1, 0) == X86_IO_OK && x.event_at == 12 + 65536);
    x.ticks = x.event_at;
    pc_tick(&pc);
    CHECK(x.event_at == USIZE_MAX);
}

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
    ram[0] = 0xcc;
    x86_init(&x, ram, 16, 0);
    CHECK(x86_run(&x, 1, 0) == X86_UNSUPPORTED && x.opcode == 0xcc && x.retired == 0);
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
    CHECK(text_equal(x.why, "write to read-only page") && little_get(ram + 0x4008, 8) == 0x4001);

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

static void (*const tests[])(Arena *) = {
    execution, arithmetic, paging, task_register, user_entry, repeat_bounds, interrupt_wake, timer_pic, divide,
    decoder_bounds, fetch_boundary, page_memo, loader, elf_loader,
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
