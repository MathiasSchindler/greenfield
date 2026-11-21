#include "x86.h"

#define PG (1ull << 31)
#define PE (1ull << 0)
#define WP (1ull << 16)
#define PAE (1ull << 5)
#define LME (1ull << 8)
#define LMA (1ull << 10)
#define NXE (1ull << 11)
#define PAGE_ADDRESS 0x000ffffffffff000ull
#define PAGE_MASK 4095ull
#define LAPIC_BASE 0xfee00000ull
#define LAPIC_ENABLE (1ull << 11)
#define CF (1ull << 0)
#define PF (1ull << 2)
#define AF (1ull << 4)
#define ZF (1ull << 6)
#define SF (1ull << 7)
#define TF (1ull << 8)
#define IF (1ull << 9)
#define DF (1ull << 10)
#define OF (1ull << 11)
#define IOPL (3ull << 12)
#define NT (1ull << 14)
#define RF (1ull << 16)
#define VM (1ull << 17)
#define RFLAGS_MASK 0x3f7fd5ull

enum { READ, WRITE, FETCH };

static bool stop(X86 *x, X86Stop status, const char *why, u64 address) {
    if (x->stop == X86_RUNNING) {
        x->stop = status;
        x->why = why;
        x->fault_address = address;
    }
    return false;
}

static bool fault(X86 *x, const char *why, u64 address) { return stop(x, X86_FAULT, why, address); }
static bool unsupported(X86 *x, const char *why) { return stop(x, X86_UNSUPPORTED, why, x->rip); }

static bool phys(X86 *x, u64 address, u32 size) {
    return address <= x->ram_size && size <= x->ram_size - address;
}

static bool canonical(u64 address) {
    u64 high = address >> 47;
    return !high || high == 0x1ffff;
}

static void invalidate_pages(X86 *x) { x->code_page.watch_end = x->data_page.watch_end = 0; }

static bool translate(X86 *x, u64 address, u32 access, u64 *physical) {
    u64 p = address;
    if (x->efer & LMA) {
        X86PageMemo *memo = access == FETCH ? &x->code_page : &x->data_page;
        u64 page = address & ~PAGE_MASK;
        if (memo->watch_end && page == memo->linear && (access != WRITE || memo->writable)) {
#ifdef RT_DIAGNOSTICS
            if (access == FETCH) x->fetch_hits++;
            else x->data_hits++;
#endif
            *physical = memo->physical | (address & PAGE_MASK);
            return true;
        }
#ifdef RT_DIAGNOSTICS
        if (access == FETCH) x->fetch_walks++;
        else if (access == WRITE) x->write_walks++;
        else x->read_walks++;
#endif
        if (!canonical(address)) return fault(x, "noncanonical linear address", address);
        u64 table = x->cr3 & PAGE_ADDRESS;
        u64 watch_start = USIZE_MAX, watch_end = 0, rights = 2;
        bool protect = (x->cr0 & WP) || x->cpl == 3;
        for (u32 shift = 39;; shift -= 9) {
            u64 slot = table + ((address >> shift) & 511) * 8;
            if (!phys(x, slot, 8)) return fault(x, "page table outside RAM", address);
            watch_start = min_size(watch_start, slot);
            watch_end = max_size(watch_end, slot + 8);
            u64 pte = little_get(x->ram + slot, 8);
            rights &= pte;
            if (!(pte & 1)) return fault(x, "page not present", address);
            if (x->cpl == 3 && !(pte & 4)) return fault(x, "user access to supervisor page", address);
            if (access == WRITE && !(pte & 2) && protect)
                return fault(x, "write to read-only page", address);
            if ((pte >> 63) && !(x->efer & NXE)) return fault(x, "NX bit with NX disabled", address);
            if (access == FETCH && (pte >> 63)) return fault(x, "fetch from non-executable page", address);
            if (shift == 12 || (shift < 39 && (pte & 128))) {
                u64 mask = (1ull << shift) - 1;
                if (shift != 12 && (pte & PAGE_ADDRESS & mask & ~(1ull << 12)))
                    return fault(x, "misaligned large page", address);
                p = (pte & PAGE_ADDRESS & ~mask) | (address & mask);
                break;
            }
            if (pte & 128) return fault(x, "large page in PML4", address);
            table = pte & PAGE_ADDRESS;
        }
        if (p < x->ram_size)
            *memo = (X86PageMemo){page, p & ~PAGE_MASK, watch_start, watch_end, !protect || rights};
    }
    *physical = p;
    return true;
}

typedef struct Memory { u64 p, tail; u32 first; bool mmio; } Memory;

static bool on_apic(const X86 *x, u64 p) {
    return (x->apic.base_msr & LAPIC_ENABLE) && p >= LAPIC_BASE && p < LAPIC_BASE + 4096;
}

static bool ram_span(X86 *x, u64 p, u32 size, u64 address) {
    if (phys(x, p, size)) return true;
    return fault(x, "physical address outside RAM", address + (p < x->ram_size ? x->ram_size - p : 0));
}

static bool memory(X86 *x, u64 address, u32 size, u32 access, Memory *m) {
    if (address > (x->mode64 ? USIZE_MAX : 0xffffffffu) - (size - 1))
        return fault(x, "linear range wraps", address);
    *m = (Memory){.first = (u32)min_size(size, 4096 - (address & 4095))};
    if (!translate(x, address, access, &m->p)) return false;
    if (m->first < size && !translate(x, address + m->first, access, &m->tail)) return false;
    if (on_apic(x, m->p)) {
        if (access == FETCH || size != 4 || m->first != size || (m->p & 15))
            return fault(x, "invalid xAPIC memory access width or alignment", address);
        m->mmio = true;
        return true;
    }
    return ram_span(x, m->p, m->first, address) &&
        (m->first == size || ram_span(x, m->tail, size - m->first, address + m->first));
}

static bool apic_access(X86 *x, u64 p, bool write, u64 *value) {
    u32 *reg, mask;
    switch (p - LAPIC_BASE) {
    case 0x20: // The only processor is the BSP, with APIC ID zero.
    case 0x390: // Current count when the timer is stopped.
        if (write) return stop(x, X86_UNSUPPORTED, "write to read-only xAPIC register", p);
        *value = 0;
        return true;
    case 0x80: reg = &x->apic.priority; mask = 0xff; break;
    case 0xf0: reg = &x->apic.spurious; mask = 0x1ff; break;
    case 0x320: reg = &x->apic.timer_lvt; mask = 0x100ff; break;
    case 0x3e0: reg = &x->apic.timer_divide; mask = 0x0b; break;
    case 0x380:
        if (write && *value) return stop(x, X86_UNSUPPORTED, "xAPIC timer is not implemented", p);
        *value = 0;
        return true;
    default: return stop(x, X86_UNSUPPORTED, "unimplemented xAPIC register", p);
    }
    if (write) {
        if (*value & ~((u64)mask)) return stop(x, X86_UNSUPPORTED, "unimplemented xAPIC register bits", p);
        *reg = (u32)*value;
    } else *value = *reg;
    return true;
}

static bool mem_read(X86 *x, u64 address, u32 size, u32 access, u64 *value) {
    Memory m;
    if (!memory(x, address, size, access, &m)) return false;
    if (m.mmio) return apic_access(x, m.p, false, value);
    *value = little_get(x->ram + m.p, m.first);
    if (m.first < size) *value |= little_get(x->ram + m.tail, size - m.first) << (m.first * 8);
    return true;
}

static void ram_put(X86 *x, u64 p, u32 size, u64 value) {
    // Watch physical paging entries so writes through a virtual alias also invalidate.
    if (p < x->code_page.watch_end && p + size > x->code_page.watch_start) x->code_page.watch_end = 0;
    if (p < x->data_page.watch_end && p + size > x->data_page.watch_start) x->data_page.watch_end = 0;
    little_put(x->ram + p, size, value);
}

static void write_ram(X86 *x, Memory m, u32 size, u64 value) {
    ram_put(x, m.p, m.first, value);
    if (m.first < size) ram_put(x, m.tail, size - m.first, value >> (m.first * 8));
}

static bool mem_write(X86 *x, u64 address, u32 size, u64 value) {
    Memory m;
    if (!memory(x, address, size, WRITE, &m)) return false;
    if (m.mmio) return apic_access(x, m.p, true, &value);
    write_ram(x, m, size, value);
    return true;
}

typedef struct Decode {
    X86 *x;
    u64 next, fetch_physical;
    u32 length, fetch_left;
    u8 rex;
    bool op16, gs, rep, repeat;
} Decode;

static bool fetch(Decode *d, u32 size, u64 *value) {
    X86 *x = d->x;
    u64 at = d->next, mask = x->mode64 ? USIZE_MAX : 0xffffffffu;
    if (at > mask - (size - 1)) return fault(x, "linear range wraps", at);
    u32 left = 4096 - (u32)(at & 4095);
    if (size > left) {
        d->fetch_left = 0;
        return mem_read(x, at, size, FETCH, value);
    }
    u64 p;
    if (!translate(x, at, FETCH, &p)) return false;
    if (on_apic(x, p)) return fault(x, "instruction fetch from xAPIC", at);
    if (!ram_span(x, p, size, at)) return false;
    // This translation is valid only during this instruction's decode.
    d->fetch_physical = p;
    d->fetch_left = (u32)min_size(left, x->ram_size - p);
    return true;
}

static u64 take(Decode *d, u32 size) {
    u64 value = 0;
    if (d->x->stop != X86_RUNNING) return 0;
    if (size > 15 - d->length) { fault(d->x, "instruction exceeds 15 bytes", d->x->rip); return 0; }
    if (size > d->fetch_left && !fetch(d, size, &value)) return 0;
    if (d->fetch_left) {
        value = little_get(d->x->ram + d->fetch_physical, size);
        d->fetch_physical += size;
        d->fetch_left -= size;
    }
    d->next += size;
    d->length += size;
    return value;
}

static u64 sign_extend(u64 n, u32 size) {
    u64 sign = 1ull << (size * 8 - 1);
    return (n ^ sign) - sign;
}

static u64 mask_for(u32 size) { return size == 8 ? USIZE_MAX : (1ull << (8 * size)) - 1; }

static __int128 signed_value(u64 value, u32 size) {
    u32 bits = 8 * size;
    value &= mask_for(size);
    return (__int128)value - ((value >> (bits - 1)) ? (__int128)1 << bits : 0);
}

static void set_reg(X86 *x, u32 reg, u32 size, u64 value) {
    u64 mask = mask_for(size);
    if (size >= 4) x->gpr[reg] = value & mask;
    else x->gpr[reg] = (x->gpr[reg] & ~mask) | (value & mask);
}

static bool cpuid(X86 *x) {
    u32 a = 0, b = 0, c = 0, d = 0;
    switch ((u32)x->gpr[X86_AX]) {
    case 0: a = 1; b = 0x65657247; d = 0x6569666e; c = 0x4d56646c; break; // GreenfieldVM
    case 1: a = 0x600; d = (1u << 4) | (1u << 5) | (1u << 6); break; // TSC, MSR, PAE.
    case 0x80000000: a = 0x80000001; break;
    case 0x80000001: d = (1u << 11) | (1u << 20) | (1u << 29); break; // SYSCALL, NX, long mode.
    default: break;
    }
    set_reg(x, X86_AX, 4, a); set_reg(x, X86_BX, 4, b);
    set_reg(x, X86_CX, 4, c); set_reg(x, X86_DX, 4, d);
    return true;
}

static u64 read_reg(const Decode *d, u32 reg, u32 size) {
    if (size == 1 && !d->rex && reg >= 4) return (u8)(d->x->gpr[reg - 4] >> 8);
    return d->x->gpr[reg] & mask_for(size);
}

static void write_reg(const Decode *d, u32 reg, u32 size, u64 value) {
    if (size == 1 && !d->rex && reg >= 4) {
        u64 *r = &d->x->gpr[reg - 4];
        *r = (*r & ~0xff00ull) | ((u64)(u8)value << 8);
    } else set_reg(d->x, reg, size, value);
}

typedef struct Operand { u64 address; u32 reg; bool is_reg, ip_relative; } Operand;
typedef struct ModRM { Operand operand; u32 reg, group; } ModRM;

static Operand reg_operand(u32 reg) { return (Operand){.reg = reg, .is_reg = true}; }

static ModRM modrm(Decode *d) {
    u8 m = (u8)take(d, 1);
    u32 mod = m >> 6, rm = m & 7, group = (m >> 3) & 7, r = group + ((d->rex & 4) ? 8u : 0u);
    u32 base = rm + ((d->rex & 1) ? 8u : 0u);
    if (mod == 3) return (ModRM){reg_operand(base), r, group};
    Operand op = {0};
    bool disp32 = mod == 0 && rm == 5;
    if (rm == 4) {
        u8 sib = (u8)take(d, 1);
        u32 index = (sib >> 3) & 7;
        if (index != 4 || (d->rex & 2))
            op.address = d->x->gpr[index + ((d->rex & 2) ? 8u : 0u)] << (sib >> 6);
        disp32 = mod == 0 && (sib & 7) == 5;
        base = (sib & 7) + ((d->rex & 1) ? 8u : 0u);
    } else if (disp32 && d->x->mode64) op.ip_relative = true;
    if (!disp32) op.address += d->x->gpr[base];
    if (mod == 1) op.address += sign_extend(take(d, 1), 1);
    if (mod == 2 || disp32) op.address += sign_extend(take(d, 4), 4);
    return (ModRM){op, r, group};
}

static u64 effective(const Decode *d, Operand op) {
    u64 result = op.address + (op.ip_relative ? d->next : 0);
    return d->x->mode64 ? result : (u32)result;
}

static u64 linear(const Decode *d, Operand op) {
    return effective(d, op) + (d->gs ? d->x->gs_base : 0);
}

static bool operand_read(Decode *d, Operand op, u32 size, u64 *value) {
    if (d->x->stop != X86_RUNNING) return false;
    if (!op.is_reg) return mem_read(d->x, linear(d, op), size, READ, value);
    *value = read_reg(d, op.reg, size);
    return true;
}

static bool operand_write(Decode *d, Operand op, u32 size, u64 value) {
    if (d->x->stop != X86_RUNNING) return false;
    if (!op.is_reg) return mem_write(d->x, linear(d, op), size, value);
    write_reg(d, op.reg, size, value);
    return true;
}

static bool imul(Decode *d, ModRM m, u32 size, u64 b) {
    u64 a;
    if (!operand_read(d, m.operand, size, &a)) return false;
    __int128 product = signed_value(a, size) * signed_value(b, size);
    u64 low = (u64)product;
    write_reg(d, m.reg, size, low);
    bool overflow = product != signed_value(low, size);
    d->x->flags = (d->x->flags & ~(CF | OF)) | (overflow ? CF | OF : 0);
    return true;
}

static u64 result_flags(u64 value, u32 size) {
    u32 byte = (u8)value;
    byte ^= byte >> 4;
    return (!value ? ZF : 0) | ((value >> (size * 8 - 1)) ? SF : 0) |
        (((0x9669u >> (byte & 15)) & 1) ? PF : 0);
}

enum { ADD, OR, AND = 4, SUB, XOR, CMP, TEST, INC, DEC, NEG };

static bool alu(Decode *d, Operand dest, u32 size, u32 kind, u64 b) {
    u64 a;
    if (!operand_read(d, dest, size, &a)) return false;
    u64 mask = mask_for(size), sign = 1ull << (8 * size - 1);
    b &= mask;
    if (kind == INC || kind == DEC) b = 1;
    if (kind == NEG) { b = a; a = 0; }
    bool addition = kind == ADD || kind == INC;
    bool subtraction = kind == SUB || kind == CMP || kind == DEC || kind == NEG;
    u64 n;
    if (addition) n = (a + b) & mask;
    else if (subtraction) n = (a - b) & mask;
    else if (kind == OR) n = a | b;
    else if (kind == XOR) n = a ^ b;
    else n = a & b;
    if (kind != CMP && kind != TEST && !operand_write(d, dest, size, n)) return false;
    u64 clear = CF | PF | AF | ZF | SF | OF;
    u64 flags = result_flags(n, size);
    if (addition || subtraction) {
        if (kind == INC || kind == DEC) clear &= ~CF;
        else if (addition ? n < a : a < b) flags |= CF;
        if ((a ^ b ^ n) & 16) flags |= AF;
        if (((addition ? ~(a ^ b) : a ^ b) & (a ^ n) & sign)) flags |= OF;
    }
    d->x->flags = (d->x->flags & ~clear) | flags;
    return true;
}

static bool shift(Decode *d, Operand dest, u32 size, u32 kind, u32 count) {
    if (kind != 4 && kind != 5 && kind != 7) return unsupported(d->x, "shift group");
    u64 a;
    if (!operand_read(d, dest, size, &a)) return false;
    count &= size == 8 ? 63u : 31u;
    if (!count) return true;
    u32 bits = 8 * size;
    u64 mask = mask_for(size), sign = 1ull << (bits - 1);
    u64 fill = kind == 7 && (a & sign) ? mask : 0;
    u64 n = count >= bits ? fill : kind == 4 ? (a << count) & mask : ((a ^ fill) >> count) ^ fill;
    if (!operand_write(d, dest, size, n)) return false;
    u64 flags = result_flags(n, size);
    bool carry = count <= bits ? ((a >> (kind == 4 ? bits - count : count - 1)) & 1) != 0 : fill != 0;
    if (carry) flags |= CF;
    if (count == 1 && (kind == 4 ? ((n & sign) != 0) != carry : kind == 5 && (a & sign))) flags |= OF;
    u64 clear = CF | PF | AF | ZF | SF | (count == 1 ? OF : 0);
    d->x->flags = (d->x->flags & ~clear) | flags;
    return true;
}

static bool condition(const X86 *x, u32 cc) {
    u64 f = x->flags;
    bool yes;
    switch (cc >> 1) {
    case 0: yes = (f & OF) != 0; break;
    case 1: yes = (f & CF) != 0; break;
    case 2: yes = (f & ZF) != 0; break;
    case 3: yes = (f & (CF | ZF)) != 0; break;
    case 4: yes = (f & SF) != 0; break;
    case 5: yes = (f & PF) != 0; break;
    case 6: yes = ((f & SF) != 0) != ((f & OF) != 0); break;
    default: yes = (f & ZF) || (((f & SF) != 0) != ((f & OF) != 0)); break;
    }
    return yes != ((cc & 1) != 0);
}

static bool jump(Decode *d, u64 target) {
    if (d->x->mode64 && !canonical(target)) return fault(d->x, "noncanonical branch target", target);
    d->next = target;
    return true;
}

static bool relative(Decode *d, u32 size, bool taken) {
    if (d->op16 && size != 1) return unsupported(d->x, "16-bit branch");
    u64 displacement = sign_extend(take(d, size), size);
    return d->x->stop == X86_RUNNING && (!taken || jump(d, d->next + displacement));
}

static bool privileged(X86 *x) {
    return !x->cpl || fault(x, "privileged instruction in user mode", x->rip);
}

static bool descriptor(X86 *x, u16 selector, u8 level, u64 *desc) {
    u32 offset = selector & 0xfff8u;
    if ((selector & 4) || (selector & 3) != level || !offset || offset + 7 > x->gdt_limit)
        return fault(x, "unsupported segment selector", selector);
    if (x->gdt > USIZE_MAX - offset) return fault(x, "GDT address wraps", x->gdt);
    if (!mem_read(x, x->gdt + offset, 8, READ, desc)) return false;
    if (((*desc >> 44) & 15) != (9u | (u32)level << 1))
        return fault(x, "segment is not present code/data at the selected privilege", selector);
    return true;
}

static bool code64(u64 desc) { return ((desc >> 53) & 3) == 1 && ((desc >> 42) & 3) == 2; }

bool x86_irq_ready(const X86 *x) {
    return (x->stop == X86_RUNNING || x->stop == X86_HALTED) && !x->irq_shadow && (x->flags & IF) != 0;
}

bool x86_deliver_irq(X86 *x, u8 vector) {
    if (!x86_irq_ready(x)) return false;
    x->stop = X86_RUNNING;
    x->why = 0;
    x->opcode = 0;
    invalidate_pages(x);
    if (!x->mode64 || x->cpl) return unsupported(x, "IRQ delivery outside 64-bit kernel mode");
    u32 offset = (u32)vector * 16;
    if (offset + 15 > x->idt_limit || x->idt > USIZE_MAX - offset - 15)
        return fault(x, "IRQ vector outside IDT", vector);
    u64 at = x->idt + offset, low, high;
    if (!mem_read(x, at, 8, READ, &low) || !mem_read(x, at + 8, 8, READ, &high)) return false;
    if ((low & (0x9full << 40)) != (0x8eull << 40) || (low & (0xffull << 32)) || high >> 32)
        return fault(x, "IRQ needs a present 64-bit interrupt gate without IST", at);
    u16 cs = (u16)(low >> 16);
    u64 code, target = (low & 0xffff) | ((low >> 32) & 0xffff0000) | (high << 32);
    if (!descriptor(x, cs, 0, &code)) return false;
    if (!code64(code) || !canonical(target)) return fault(x, "invalid IRQ handler address or code segment", target);

    u64 sp = x->gpr[X86_SP], aligned = sp & ~15ull;
    if (!canonical(sp) || aligned < 40) return fault(x, "invalid IRQ stack pointer", sp);
    u64 frame[5] = {x->rip, x->seg[X86_CS], x->flags, sp, x->seg[X86_SS]};
    Memory dest[5];
    // Validate the entire frame before modifying guest memory.
    u64 next = aligned - sizeof frame;
    for (u32 i = 0; i < sizeof frame / sizeof *frame; i++) {
        u64 slot = next + (u64)i * 8;
        if (!memory(x, slot, 8, WRITE, &dest[i])) return false;
        if (dest[i].mmio) return fault(x, "IRQ stack points to MMIO", slot);
    }
    for (u32 i = 0; i < sizeof frame / sizeof *frame; i++) write_ram(x, dest[i], 8, frame[i]);
    x->rip = target;
    x->gpr[X86_SP] = next;
    x->seg[X86_CS] = cs;
    x->flags &= ~(IF | TF | RF | NT);
    return true;
}

static bool syscall_entry(Decode *d) {
    X86 *x = d->x;
    if (!x->mode64 || !(x->efer & 1)) return fault(x, "SYSCALL not enabled in long mode", x->rip);
    u16 cs = (u16)(x->star >> 32) & 0xfffcu;
    if (!cs || cs > 0xfff4) return fault(x, "invalid SYSCALL segment fields", cs);
    if (!jump(d, x->lstar)) return false;
    x->gpr[X86_CX] = x->rip + d->length;
    x->gpr[11] = x->flags & ~RF;
    x->flags = (x->flags & ~(x->fmask | RF)) | 2;
    x->seg[X86_CS] = cs;
    x->seg[X86_SS] = (u16)(cs + 8);
    if (x->cpl) invalidate_pages(x);
    x->cpl = 0;
    return true;
}

static bool iret(Decode *d) {
    X86 *x = d->x;
    if (!x->mode64 || !(d->rex & 8) || x->cpl) return unsupported(x, "IRET other than 64-bit kernel return");
    u64 sp = x->gpr[X86_SP], frame[5];
    if (sp > USIZE_MAX - sizeof frame + 1) return fault(x, "IRET frame wraps", sp);
    for (u32 i = 0; i < sizeof frame / sizeof *frame; i++)
        if (!mem_read(x, sp + (u64)i * 8, 8, READ, &frame[i])) return false;
    u16 cs = (u16)frame[1], ss = (u16)frame[4];
    u8 level = cs & 3;
    if (level != 0 && level != 3) return unsupported(x, "IRET to intermediate privilege");
    if (frame[2] & (IOPL | NT | VM | TF)) return unsupported(x, "IRET flags");
    u64 code, stack;
    if (!descriptor(x, cs, level, &code)) return false;
    if (!code64(code))
        return fault(x, "IRET needs a nonconforming 64-bit code segment", cs);
    if (level || ss) {
        if (!descriptor(x, ss, level, &stack)) return false;
        if (((stack >> 41) & 5) != 1) return fault(x, "IRET needs a writable stack segment", ss);
    }
    if (!canonical(frame[3])) return fault(x, "noncanonical IRET stack pointer", frame[3]);
    if (!jump(d, frame[0])) return false;
    x->gpr[X86_SP] = frame[3];
    x->seg[X86_CS] = cs; x->seg[X86_SS] = ss;
    x->flags = (frame[2] & RFLAGS_MASK) | 2;
    if (x->cpl != level) invalidate_pages(x);
    x->cpl = level;
    if (level)
        for (u32 i = 0; i <= X86_DS; i++)
            if (i != X86_CS && i != X86_SS && (x->seg[i] & 3) != level) x->seg[i] = 0;
    return true;
}

static bool load_tr(X86 *x, u16 selector) {
    if (!x->mode64) return unsupported(x, "LTR outside 64-bit mode");
    u32 offset = selector & 0xfff8u;
    if ((selector & 4) || !offset || offset + 15 > x->gdt_limit)
        return fault(x, "invalid TSS selector", selector);
    if (x->gdt > USIZE_MAX - offset - 15) return fault(x, "TSS descriptor address wraps", x->gdt);
    u64 address = x->gdt + offset, low, high;
    if (!mem_read(x, address, 8, READ, &low) || !mem_read(x, address + 8, 8, READ, &high)) return false;
    u32 access = (u8)(low >> 40);
    if ((access & 0x9f) != 0x89 || high >> 32 || (low & (3ull << 53)))
        return fault(x, "TSS needs a present available 64-bit descriptor", selector);
    u64 base = ((low >> 16) & 0xffffff) | ((low >> 32) & 0xff000000) | (high << 32);
    if (!canonical(base)) return fault(x, "noncanonical TSS base", base);
    u32 limit = (u32)((low & 0xffff) | ((low >> 32) & 0xf0000));
    if (low & (1ull << 55)) limit = (limit << 12) | 4095;
    if (!mem_write(x, address + 5, 1, access | 2u)) return false;
    x->tr = selector;
    x->tss = base;
    x->tr_limit = limit;
    return true;
}

static bool msr(X86 *x, bool write) {
    u32 index = (u32)x->gpr[X86_CX];
    u64 *reg;
    switch (index) {
    case 0x1b: reg = &x->apic.base_msr; break;
    case 0xc0000080: reg = &x->efer; break;
    case 0xc0000081: reg = &x->star; break;
    case 0xc0000082: reg = &x->lstar; break;
    case 0xc0000084: reg = &x->fmask; break;
    case 0xc0000101: reg = &x->gs_base; break;
    case 0xc0000102: reg = &x->kernel_gs_base; break;
    default: return unsupported(x, "unimplemented MSR");
    }
    if (!write) {
        set_reg(x, X86_AX, 4, *reg);
        set_reg(x, X86_DX, 4, *reg >> 32);
        return true;
    }
    u64 value = (u32)x->gpr[X86_AX] | ((u64)(u32)x->gpr[X86_DX] << 32);
    if (reg == &x->efer) {
        if (value & ~(1ull | LME | LMA | NXE)) return unsupported(x, "EFER bits");
        if ((x->cr0 & PG) && ((x->efer ^ value) & LME)) return fault(x, "EFER.LME changed with paging enabled", x->rip);
        value = (value & ~LMA) | (x->efer & LMA);
        invalidate_pages(x);
    } else if (reg == &x->apic.base_msr) {
        if ((value & ~LAPIC_ENABLE) != (LAPIC_BASE | (1ull << 8)))
            return unsupported(x, "other APIC base, BSP bit or x2APIC mode");
    } else if ((reg == &x->lstar || reg == &x->gs_base || reg == &x->kernel_gs_base) && !canonical(value)) {
        return fault(x, "noncanonical MSR address", value);
    }
    *reg = value;
    return true;
}

static bool set_control(X86 *x, u32 reg, u64 value) {
    switch (reg) {
    case 0:
        if (!(value & PE)) return unsupported(x, "leaving protected mode");
        if (value & ~(PE | (1ull << 3) | (1ull << 4) | WP | PG)) return unsupported(x, "CR0 control bits");
        if (value & PG) {
            if (!(x->cr4 & PAE) || !(x->efer & LME)) return unsupported(x, "legacy paging");
            x->efer |= LMA;
        } else {
            if (x->mode64) return fault(x, "paging disabled in 64-bit mode", x->rip);
            x->efer &= ~LMA;
        }
        x->cr0 = value;
        invalidate_pages(x);
        return true;
    case 3:
        if (value & ~(PAGE_ADDRESS | 0x18ull)) return unsupported(x, "CR3 control bits");
        x->cr3 = value;
        invalidate_pages(x);
        return true;
    case 4:
        if (value & ~PAE) return unsupported(x, "CR4 control bits other than PAE");
        if ((x->efer & LMA) && !(value & PAE)) return fault(x, "PAE disabled in long mode", x->rip);
        x->cr4 = value;
        invalidate_pages(x);
        return true;
    default: return unsupported(x, "control register");
    }
}

static bool two_byte(Decode *d, u32 size) {
    X86 *x = d->x;
    u8 op = (u8)take(d, 1);
    if (x->stop != X86_RUNNING) return false;
    x->opcode = (u16)(0x0f00 | op);
    if (op >= 0x40 && op <= 0x4f) {
        ModRM m = modrm(d);
        u64 value;
        // CMOV reads and can fault even when its condition is false.
        if (!operand_read(d, m.operand, size, &value)) return false;
        if (condition(x, op & 15)) write_reg(d, m.reg, size, value);
        return true;
    }
    if (op >= 0x80 && op <= 0x8f) return relative(d, 4, condition(x, op & 15));
    if (op >= 0x90 && op <= 0x9f) {
        ModRM m = modrm(d);
        return operand_write(d, m.operand, 1, condition(x, op & 15));
    }
    switch (op) {
    case 0x05: return syscall_entry(d);
    case 0x00: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (m.group != 3) return unsupported(x, "system instruction 0f 00");
        u64 selector;
        return privileged(x) && operand_read(d, m.operand, 2, &selector) && load_tr(x, (u16)selector);
    }
    case 0x1f: {
        ModRM m = modrm(d);
        return x->stop == X86_RUNNING && (!m.group || unsupported(x, "multi-byte NOP encoding"));
    }
    case 0xa2: return cpuid(x);
    case 0xa3: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (!m.operand.is_reg) return unsupported(x, "memory bit test");
        u64 bit = read_reg(d, m.reg, size) & (8 * size - 1);
        u64 value = read_reg(d, m.operand.reg, size);
        x->flags = (x->flags & ~CF) | ((value >> bit) & CF);
        return true;
    }
    case 0xa4: case 0xa5: case 0xac: case 0xad: {
        ModRM m = modrm(d);
        u32 count = (op & 1) ? (u8)x->gpr[X86_CX] : (u32)take(d, 1);
        count &= size == 8 ? 63u : 31u;
        u64 a;
        if (!operand_read(d, m.operand, size, &a)) return false;
        if (!count) return true;
        u32 bits = size * 8;
        if (count >= bits) return unsupported(x, "undefined double-shift count");
        u64 b = read_reg(d, m.reg, size), sign = 1ull << (bits - 1);
        bool right = (op & 8) != 0;
        u64 n = (right ? (a >> count) | (b << (bits - count)) :
            (a << count) | (b >> (bits - count))) & mask_for(size);
        if (!operand_write(d, m.operand, size, n)) return false;
        u64 flags = result_flags(n, size) | (((a >> (right ? count - 1 : bits - count)) & 1) ? CF : 0);
        if (count == 1 && ((a ^ n) & sign)) flags |= OF;
        x->flags = (x->flags & ~(CF | PF | AF | ZF | SF | (count == 1 ? OF : 0))) | flags;
        return true;
    }
    case 0xaf: {
        ModRM m = modrm(d);
        return imul(d, m, size, read_reg(d, m.reg, size));
    }
    case 0xb6: case 0xb7: case 0xbe: case 0xbf: {
        ModRM m = modrm(d);
        u32 from = (op & 1) ? 2u : 1u;
        u64 value;
        if (!operand_read(d, m.operand, from, &value)) return false;
        write_reg(d, m.reg, size, (op & 8) ? sign_extend(value, from) : value);
        return true;
    }
    case 0x01: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (!privileged(x)) return false;
        if (m.operand.is_reg && m.group == 7 && m.operand.reg == 0 && !d->rex && x->mode64) {
            u64 base = x->gs_base;
            x->gs_base = x->kernel_gs_base;
            x->kernel_gs_base = base;
            return true;
        }
        if ((m.group != 2 && m.group != 3) || m.operand.is_reg) return unsupported(x, "system instruction 0f 01");
        u64 addr = linear(d, m.operand), limit, base;
        if (addr > USIZE_MAX - 2) return fault(x, "GDT operand wraps", addr);
        if (!mem_read(x, addr, 2, READ, &limit) ||
            !mem_read(x, addr + 2, x->mode64 ? 8u : 4u, READ, &base)) return false;
        if (!canonical(base)) return fault(x, "noncanonical descriptor table base", base);
        if (m.group == 2) { x->gdt_limit = (u16)limit; x->gdt = base; }
        else { x->idt_limit = (u16)limit; x->idt = base; }
        return true;
    }
    case 0x20: case 0x22: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (!privileged(x)) return false;
        if (!m.operand.is_reg || (m.reg != 0 && m.reg != 3 && m.reg != 4))
            return unsupported(x, "control register operand");
        u32 width = x->mode64 ? 8u : 4u;
        if (op == 0x22) return set_control(x, m.reg, x->gpr[m.operand.reg] & mask_for(width));
        set_reg(x, m.operand.reg, width, m.reg == 0 ? x->cr0 : m.reg == 3 ? x->cr3 : x->cr4);
        return true;
    }
    case 0x30: case 0x32: return privileged(x) && msr(x, op == 0x30);
    case 0x31:
        set_reg(x, X86_AX, 4, x->ticks);
        set_reg(x, X86_DX, 4, x->ticks >> 32);
        return true;
    case 0xae: {
        u8 m = (u8)take(d, 1);
        if (x->stop != X86_RUNNING) return false;
        // The interpreter issues memory operations in order on its sole CPU.
        return m == 0xe8 || m == 0xf0 || m == 0xf8 || unsupported(x, "system instruction 0f ae");
    }
    case 0x0b: return fault(x, "UD2", x->rip);
    default: return unsupported(x, "two-byte opcode");
    }
}

static bool push(X86 *x, u64 value) {
    u32 width = x->mode64 ? 8u : 4u;
    u64 sp = (x->gpr[X86_SP] - width) & mask_for(width);
    if (!mem_write(x, sp, width, value)) return false;
    set_reg(x, X86_SP, width, sp);
    return true;
}

static bool stack_read(X86 *x, u32 width, u64 *value) {
    return mem_read(x, x->gpr[X86_SP] & mask_for(width), width, READ, value);
}

static bool binary_alu(Decode *d, u8 op, u32 size) {
    u32 encoding = op & 7, kind = op >> 3;
    u32 width = (encoding & 1) ? size : 1u;
    if (encoding >= 4) {
        u32 n = width == 8 ? 4u : width;
        u64 value = sign_extend(take(d, n), n);
        return alu(d, reg_operand(X86_AX), width, kind, value);
    }
    ModRM m = modrm(d);
    if (encoding & 2) {
        u64 value;
        if (!operand_read(d, m.operand, width, &value)) return false;
        return alu(d, reg_operand(m.reg), width, kind, value);
    }
    return alu(d, m.operand, width, kind, read_reg(d, m.reg, width));
}

static bool div_unsigned(Decode *d, Operand src, u32 width) {
    X86 *x = d->x;
    u64 divisor;
    if (!operand_read(d, src, width, &divisor)) return false;
    u64 mask = mask_for(width), low = x->gpr[X86_AX] & mask;
    u64 high = width == 1 ? (u8)(x->gpr[X86_AX] >> 8) : x->gpr[X86_DX] & mask;
    if (high >= divisor) return fault(x, "divide by zero or quotient overflow", x->rip);
    u64 quotient, remainder;
    if (!high || width < 8) {
        u64 dividend = high ? (high << (width * 8)) | low : low;
        quotient = dividend / divisor;
        remainder = dividend % divisor;
    } else {
        quotient = 0;
        remainder = high;
        for (u32 bit = 64; bit--;) {
            bool overflow = (remainder >> 63) != 0;
            remainder = (remainder << 1) | ((low >> bit) & 1);
            if (overflow || remainder >= divisor) {
                remainder -= divisor;
                quotient |= 1ull << bit;
            }
        }
    }
    if (width == 1) set_reg(x, X86_AX, 2, quotient | remainder << 8);
    else {
        set_reg(x, X86_AX, width, quotient);
        set_reg(x, X86_DX, width, remainder);
    }
    return true;
}

static bool string_op(Decode *d, u32 width, bool move) {
    X86 *x = d->x;
    u32 address_size = x->mode64 ? 8u : 4u;
    u64 mask = mask_for(address_size);
    u64 count = x->gpr[X86_CX] & mask;
    if (d->rep && !count) return true;
    u64 value = x->gpr[X86_AX];
    u64 src = x->gpr[X86_SI] & mask, dst = x->gpr[X86_DI] & mask;
    if (move && !mem_read(x, src + (d->gs ? x->gs_base : 0), width, READ, &value)) return false;
    if (!mem_write(x, dst, width, value)) return false;
    u64 delta = (x->flags & DF) ? 0ull - width : width;
    if (move) set_reg(x, X86_SI, address_size, src + delta);
    set_reg(x, X86_DI, address_size, dst + delta);
    if (d->rep) {
        set_reg(x, X86_CX, address_size, --count);
        if (count) {
            d->next = x->rip;
            d->repeat = true;
        }
    }
    return true;
}

static bool execute(Decode *d, u8 op) {
    X86 *x = d->x;
    if (x->stop != X86_RUNNING) return false;
    u32 size = (d->rex & 8) ? 8u : d->op16 ? 2u : 4u;
    u32 ext = (d->rex & 1) ? 8u : 0u;
    bool move = op == 0xa4 || op == 0xa5;
    if (move || op == 0xaa || op == 0xab) return string_op(d, (op & 1) ? size : 1u, move);
    if (d->rep && op != 0x90) return unsupported(x, "REP prefix for opcode");
    if (op <= 0x3d && (op & 7) <= 5 && (op >> 3) != 2 && (op >> 3) != 3)
        return binary_alu(d, op, size);
    if (op >= 0x70 && op <= 0x7f) return relative(d, 1, condition(x, op & 15));
    if (!x->mode64 && op >= 0x40 && op <= 0x4f)
        return alu(d, reg_operand(op & 7), size, op < 0x48 ? INC : DEC, 1);
    if (op >= 0xb8 && op <= 0xbf) {
        u64 value = take(d, size);
        if (x->stop != X86_RUNNING) return false;
        set_reg(x, op - 0xb8u + ext, size, value);
        return true;
    }
    if (op >= 0xb0 && op <= 0xb7) {
        u64 value = take(d, 1);
        if (x->stop != X86_RUNNING) return false;
        write_reg(d, op - 0xb0u + ext, 1, value);
        return true;
    }
    if (op >= 0x50 && op <= 0x57) {
        if (d->op16) return unsupported(x, "16-bit push");
        return push(x, x->gpr[op - 0x50u + ext]);
    }
    if (op >= 0x58 && op <= 0x5f) {
        if (d->op16) return unsupported(x, "16-bit pop");
        u32 width = x->mode64 ? 8u : 4u;
        u64 value;
        if (!stack_read(x, width, &value)) return false;
        set_reg(x, X86_SP, width, x->gpr[X86_SP] + width);
        set_reg(x, op - 0x58u + ext, width, value);
        return true;
    }
    switch (op) {
    case 0x0f: return two_byte(d, size);
    case 0xcf: return iret(d);
    case 0xfa: case 0xfb:
        if (!privileged(x)) return false;
        if (op == 0xfa) x->flags &= ~IF;
        else if (!(x->flags & IF)) { x->flags |= IF; x->irq_shadow = 2; }
        return true;
    case 0xfc: x->flags &= ~DF; return true;
    case 0x90:
        return !(d->rex & 1) || unsupported(x, "extended xchg");
    case 0x98:
        set_reg(x, X86_AX, size, sign_extend(x->gpr[X86_AX] & mask_for(size / 2), size / 2));
        return true;
    case 0x9c: case 0x9d: {
        if (d->op16) return unsupported(x, "16-bit PUSHF/POPF");
        if (op == 0x9c) return push(x, x->flags & ~(RF | VM));
        u32 width = x->mode64 ? 8u : 4u;
        u64 flags;
        if (!stack_read(x, width, &flags)) return false;
        if (flags & (IOPL | NT | TF)) return unsupported(x, "POPF flags");
        set_reg(x, X86_SP, width, x->gpr[X86_SP] + width);
        u64 change = RFLAGS_MASK & ~(RF | VM | (x->cpl ? IF : 0));
        x->flags = (x->flags & ~(change | RF)) | (flags & change) | 2;
        return true;
    }
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        u64 address = take(d, x->mode64 ? 8u : 4u);
        if (x->stop != X86_RUNNING) return false;
        if (d->gs) address += x->gs_base;
        u32 width = (op & 1) ? size : 1u;
        if (op & 2) return mem_write(x, address, width, x->gpr[X86_AX]);
        u64 value;
        if (!mem_read(x, address, width, READ, &value)) return false;
        set_reg(x, X86_AX, width, value);
        return true;
    }
    case 0xf4:
        if (!privileged(x)) return false;
        (void)stop(x, X86_HALTED, "HLT", x->rip);
        return true;
    case 0x68: case 0x6a: {
        if (d->op16) return unsupported(x, "16-bit push");
        u32 n = op == 0x6a ? 1u : 4u;
        u64 value = sign_extend(take(d, n), n);
        return x->stop == X86_RUNNING && push(x, value);
    }
    case 0x69: case 0x6b: {
        ModRM m = modrm(d);
        u32 n = op == 0x6b ? 1u : size == 2 ? 2u : 4u;
        u64 value = sign_extend(take(d, n), n);
        return imul(d, m, size, value);
    }
    case 0x80: case 0x81: case 0x83: case 0xc6: case 0xc7:
    case 0xf6: case 0xf7: case 0xfe: case 0xff: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        u32 width = (op & 1) ? size : 1u;
        if (op >= 0xfe) {
            if (op == 0xff && (m.group == 2 || m.group == 4)) {
                if (d->op16) return unsupported(x, "16-bit indirect branch");
                u64 target, ret = d->next;
                return operand_read(d, m.operand, x->mode64 ? 8u : 4u, &target) &&
                    jump(d, target) && (m.group != 2 || push(x, ret));
            }
            if (m.group > 1) return unsupported(x, "INC/DEC opcode group");
            return alu(d, m.operand, width, m.group ? DEC : INC, 1);
        }
        if (op == 0xf6 || op == 0xf7) {
            if (m.group == 2) {
                u64 value;
                return operand_read(d, m.operand, width, &value) && operand_write(d, m.operand, width, ~value);
            }
            if (m.group == 3) return alu(d, m.operand, width, NEG, 0);
            if (m.group == 6) return div_unsigned(d, m.operand, width);
            if (m.group == 4) {
                u64 value;
                if (!operand_read(d, m.operand, width, &value)) return false;
                unsigned __int128 product = (unsigned __int128)(x->gpr[X86_AX] & mask_for(width)) * value;
                u64 high = (u64)(product >> (8 * width));
                if (width == 1) set_reg(x, X86_AX, 2, (u64)product);
                else {
                    set_reg(x, X86_AX, width, (u64)product);
                    set_reg(x, X86_DX, width, high);
                }
                x->flags = (x->flags & ~(CF | OF)) | (high ? CF | OF : 0);
                return true;
            }
            if (m.group != 0) return unsupported(x, "unary ALU group");
        } else if (op == 0xc6 || op == 0xc7) {
            if (m.group != 0) return unsupported(x, "immediate MOV encoding");
        } else if (m.group == 2 || m.group == 3) return unsupported(x, "carry-dependent ALU group");
        u32 n = op == 0x83 ? 1u : width == 8 ? 4u : width;
        u64 value = sign_extend(take(d, n), n);
        if (op == 0xc6 || op == 0xc7) return operand_write(d, m.operand, width, value);
        return alu(d, m.operand, width, op >= 0xf6 ? TEST : m.group, value);
    }
    case 0x84: case 0x85: {
        ModRM m = modrm(d);
        u32 width = (op & 1) ? size : 1u;
        return alu(d, m.operand, width, TEST, read_reg(d, m.reg, width));
    }
    case 0xa8: case 0xa9: {
        u32 width = (op & 1) ? size : 1u;
        u32 n = width == 8 ? 4u : width;
        u64 value = sign_extend(take(d, n), n);
        return alu(d, reg_operand(X86_AX), width, TEST, value);
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        ModRM m = modrm(d);
        u32 count = op <= 0xc1 ? (u32)take(d, 1) : op <= 0xd1 ? 1u : (u8)x->gpr[X86_CX];
        return shift(d, m.operand, (op & 1) ? size : 1u, m.group, count);
    }
    case 0x88: case 0x89: case 0x8a: case 0x8b: case 0x8c: case 0x8d: case 0x8e: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        u64 a;
        u32 width = (op & 1) ? size : 1u;
        if (op == 0x88 || op == 0x89) return operand_write(d, m.operand, width, read_reg(d, m.reg, width));
        if (op == 0x8c) {
            if (m.group > X86_GS) return unsupported(x, "segment source");
            return operand_write(d, m.operand, m.operand.is_reg ? size : 2u, x->seg[m.group]);
        }
        if (op == 0x8d) {
            if (m.operand.is_reg) return fault(x, "LEA needs a memory operand", x->rip);
            set_reg(x, m.reg, size, effective(d, m.operand));
            return true;
        }
        if (op == 0x8e) {
            if (m.group == X86_CS || m.group > X86_GS) return unsupported(x, "segment destination");
            u64 desc;
            if (!operand_read(d, m.operand, 2, &a)) return false;
            if (x->mode64 && a < 4 && (m.group != X86_SS || (!x->cpl && !a))) {
                x->seg[m.group] = (u16)a;
                if (m.group == X86_GS) x->gs_base = 0;
                return true;
            }
            if (m.group >= X86_FS) return unsupported(x, "non-null FS or GS selector");
            if (!descriptor(x, (u16)a, x->cpl, &desc)) return false;
            if ((desc & (0x0aull << 40)) != (0x02ull << 40))
                return fault(x, "segment must be writable data", a);
            if (!x->mode64 && ((desc & 0xff0000ffffff0000ull) ||
                (desc & 0x008f00000000ffffull) != 0x008f00000000ffffull ||
                (m.group == X86_SS && !(desc & (1ull << 54)))))
                return unsupported(x, "non-flat protected-mode data segment");
            x->seg[m.group] = (u16)a;
            return true;
        }
        if (!operand_read(d, m.operand, width, &a)) return false;
        write_reg(d, m.reg, width, a);
        return true;
    }
    case 0xc3: {
        if (d->op16) return unsupported(x, "16-bit return");
        u32 width = x->mode64 ? 8u : 4u;
        u64 target;
        if (!stack_read(x, width, &target) || !jump(d, target)) return false;
        set_reg(x, X86_SP, width, x->gpr[X86_SP] + width);
        return true;
    }
    case 0xc9: {
        if (d->op16) return unsupported(x, "16-bit LEAVE");
        u32 width = x->mode64 ? 8u : 4u;
        u64 frame = x->gpr[X86_BP] & mask_for(width), value;
        if (!mem_read(x, frame, width, READ, &value)) return false;
        set_reg(x, X86_SP, width, frame + width);
        set_reg(x, X86_BP, width, value);
        return true;
    }
    case 0xe8: {
        u64 start = d->next;
        return relative(d, 4, true) && push(x, start + 4);
    }
    case 0xe9: case 0xeb: return relative(d, op == 0xe9 ? 4u : 1u, true);
    case 0xea: {
        if (x->mode64 || d->op16) return unsupported(x, "far jump encoding");
        u64 target = take(d, 4);
        u16 selector = (u16)take(d, 2);
        u64 desc;
        if (x->stop != X86_RUNNING || !descriptor(x, selector, 0, &desc)) return false;
        if (!(x->efer & LMA) || ((desc >> 53) & 3) != 1 || !(desc & (8ull << 40)))
            return unsupported(x, "far jump other than entry to ring-zero 64-bit code");
        x->mode64 = true;
        x->seg[X86_CS] = selector;
        d->next = target;
        return true;
    }
    case 0xe4: case 0xe5: case 0xe6: case 0xe7:
    case 0xec: case 0xed: case 0xee: case 0xef: {
        u16 port = op < 0xec ? (u16)take(d, 1) : (u16)x->gpr[X86_DX];
        if (x->stop != X86_RUNNING || !privileged(x)) return false;
        u32 width = (op & 1) ? (d->op16 ? 2u : 4u) : 1u;
        if (op & 2) {
            X86Io event = x->out ? x->out(x->bus, port, width, (u32)(x->gpr[X86_AX] & mask_for(width))) : X86_IO_MISSING;
            if (event == X86_IO_EXIT) (void)stop(x, X86_EXITED, "guest exit device", port);
            if (event != X86_IO_MISSING) return true;
        } else {
            u32 value;
            if (x->in && x->in(x->bus, port, width, &value)) { set_reg(x, X86_AX, width, value); return true; }
        }
        return stop(x, X86_UNSUPPORTED, "unimplemented I/O port", port);
    }
    default: return unsupported(x, "opcode");
    }
}

void x86_init(X86 *x, u8 *ram, usize size, u32 entry) {
    *x = (X86){.ram = ram, .ram_size = size, .rip = entry, .flags = 2, .cr0 = PE | 16, .event_at = USIZE_MAX,
               .seg = {0x10, 8, 0x10, 0x10}, .apic = {
                   .base_msr = LAPIC_BASE | LAPIC_ENABLE | (1ull << 8), .spurious = 0xff, .timer_lvt = 1u << 16,
               }};
}

X86Stop x86_run(X86 *x, u64 budget, const u64 *until) {
    if (x->stop != X86_RUNNING) return x->stop;
    invalidate_pages(x);
    for (;;) {
        if (until && x->rip == *until) return X86_REACHED;
        if (!budget) return X86_LIMIT;
        if (x->ticks >= x->event_at || (x->irq_pending && x86_irq_ready(x))) return X86_EVENT;
        budget--;
        Decode d = {.x = x, .next = x->rip};
        u8 op;
        x->opcode = 0;
        for (;;) {
            op = (u8)take(&d, 1);
            if (x->stop != X86_RUNNING) return x->stop;
            if (op == 0x66) { d.op16 = true; d.rex = 0; }
            else if (op == 0xf3) { d.rep = true; d.rex = 0; }
            else if (op == 0x2e || (op == 0x65 && x->mode64)) { d.gs = op == 0x65; d.rex = 0; }
            else if (x->mode64 && op >= 0x40 && op <= 0x4f) d.rex = op;
            else break;
        }
        x->opcode = op;
        if (!execute(&d, op)) return x->stop;
        x->rip = x->mode64 ? d.next : (u32)d.next;
        x->ticks++;
        if (x->irq_shadow) x->irq_shadow--;
        if (!d.repeat) x->retired++;
        if (x->stop != X86_RUNNING) return x->stop;
    }
}
