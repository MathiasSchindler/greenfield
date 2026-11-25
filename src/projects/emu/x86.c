#include "x86.h"
#include "x86_crypto.h"

#define PG (1ull << 31)
#define PE (1ull << 0)
#define MP (1ull << 1)
#define EM (1ull << 2)
#define TS (1ull << 3)
#define ET (1ull << 4)
#define NE (1ull << 5)
#define WP (1ull << 16)
#define AM (1ull << 18)
#define TSD (1ull << 2)
#define DEBUG_EXT (1ull << 3)
#define PSE (1ull << 4)
#define PAE (1ull << 5)
#define PGE (1ull << 7)
#define OSFXSR (1ull << 9)
#define OSXMMEXCPT (1ull << 10)
#define FSGSBASE (1ull << 16)
#define LME (1ull << 8)
#define LMA (1ull << 10)
#define NXE (1ull << 11)
#define PAGE_ADDRESS 0x000ffffffffff000ull
#define PAGE_MASK 4095ull
#define PTE_ACCESSED (1ull << 5)
#define PTE_DIRTY (1ull << 6)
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
#define AC (1ull << 18)
#define RFLAGS_MASK 0x3f7fd5ull

enum { READ, WRITE, FETCH };
enum { DE = 0, DB = 1, UD = 6, NM = 7, GP = 13, PF_VECTOR = 14, ALIGN_CHECK = 17, XM = 19 };
enum { DR_BD = 1u << 13, DR_BS = 1u << 14, DR_GD = 1u << 13 };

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

static bool exception(X86 *x, u8 vector, u32 error, const char *why, u64 address) {
    if (x->stop == X86_RUNNING) {
        x->fault_pending = true;
        x->fault_vector = vector;
        x->fault_error = error;
        if (vector == PF_VECTOR) x->cr2 = address;
    }
    return fault(x, why, address);
}

static bool gp(X86 *x, const char *why, u64 address) { return exception(x, GP, 0, why, address); }
static bool ud(X86 *x, const char *why) { return exception(x, UD, 0, why, x->rip); }

static bool page_fault(X86 *x, u64 address, u32 access, u32 reason, const char *why) {
    u32 error = reason | (access == WRITE ? 2u : 0u) | (x->cpl == 3 ? 4u : 0u) |
        (access == FETCH && (x->efer & NXE) ? 16u : 0u);
    return exception(x, PF_VECTOR, error, why, address);
}

static bool phys(X86 *x, u64 address, u32 size) {
    return address <= x->ram_size && size <= x->ram_size - address;
}

static bool canonical(u64 address) {
    u64 high = address >> 47;
    return !high || high == 0x1ffff;
}

static void invalidate_pages(X86 *x) {
    x->code_page.watch_end = 0;
    x->watch_low = USIZE_MAX;
    x->watch_high = 0;
    for (u32 i = 0; i < X86_DATA_PAGES; i++) x->data_pages[i].watch_end = 0;
}

static bool translate(X86 *x, u64 address, u32 access, u64 *physical) {
    u64 p = address;
    if (x->efer & LMA) {
        X86PageMemo *memo = access == FETCH ? &x->code_page : &x->data_pages[(address >> 12) % X86_DATA_PAGES];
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
        if (!canonical(address)) return gp(x, "noncanonical linear address", address);
        u64 table = x->cr3 & PAGE_ADDRESS;
        u64 watch_start = USIZE_MAX, watch_end = 0, rights = 2;
        bool dirty;
        bool protect = (x->cr0 & WP) || x->cpl == 3;
        for (u32 shift = 39;; shift -= 9) {
            u64 slot = table + ((address >> shift) & 511) * 8;
            if (!phys(x, slot, 8)) return fault(x, "page table outside RAM", address);
            watch_start = min_size(watch_start, slot);
            watch_end = max_size(watch_end, slot + 8);
            u64 pte = little_get(x->ram + slot, 8);
            rights &= pte;
            if (!(pte & 1)) return page_fault(x, address, access, 0, "page not present");
            if (x->cpl == 3 && !(pte & 4)) return page_fault(x, address, access, 1, "user access to supervisor page");
            if (access == WRITE && !(pte & 2) && protect)
                return page_fault(x, address, access, 1, "write to read-only page");
            if ((pte >> 63) && !(x->efer & NXE)) return page_fault(x, address, access, 9, "NX bit with NX disabled");
            if (access == FETCH && (pte >> 63)) return page_fault(x, address, access, 1, "fetch from non-executable page");
            if (shift == 12 || (shift < 39 && (pte & 128))) {
                u64 mask = (1ull << shift) - 1;
                if (shift != 12 && (pte & PAGE_ADDRESS & mask & ~(1ull << 12)))
                    return page_fault(x, address, access, 9, "misaligned large page");
                u64 updated = pte | PTE_ACCESSED | (access == WRITE ? PTE_DIRTY : 0);
                if (updated != pte) little_put(x->ram + slot, 8, updated);
                dirty = (updated & PTE_DIRTY) != 0;
                p = (pte & PAGE_ADDRESS & ~mask) | (address & mask);
                break;
            }
            if (pte & 128) return page_fault(x, address, access, 9, "large page in PML4");
            if (!(pte & PTE_ACCESSED)) little_put(x->ram + slot, 8, pte | PTE_ACCESSED);
            table = pte & PAGE_ADDRESS;
        }
        u64 physical_page = p & ~PAGE_MASK;
        if (phys(x, physical_page, 4096) && physical_page != LAPIC_BASE) {
            // A write to a clean leaf must walk once more to set its dirty bit.
            *memo = (X86PageMemo){page, physical_page, watch_start, watch_end, dirty && (!protect || rights)};
            x->watch_low = min_size(x->watch_low, watch_start);
            x->watch_high = max_size(x->watch_high, watch_end);
        }
    }
    *physical = p;
    return true;
}

typedef struct Memory { u64 p, tail; u32 first; bool mmio; } Memory;

static bool on_apic(const X86 *x, u64 p) {
    return (x->apic.base_msr & LAPIC_ENABLE) && p >= LAPIC_BASE && p < LAPIC_BASE + 4096;
}

static bool on_device(const X86 *x, u64 p) {
    return x->mmio_size && p >= x->mmio_base && p - x->mmio_base < x->mmio_size;
}

static bool on_ioapic(const X86 *x, u64 p) {
    return x->ioapic_mmio && p >= X86_IOAPIC_BASE && p < X86_IOAPIC_BASE + 4096;
}

static bool ram_span(X86 *x, u64 p, u32 size, u64 address) {
    if (phys(x, p, size)) return true;
    return fault(x, "physical address outside RAM", address + (p < x->ram_size ? x->ram_size - p : 0));
}

static __attribute__((cold, noinline)) void record_watchpoint(X86 *x, u64 address, u32 size, u32 access) {
    u64 control = x->dr[7];
    for (u32 i = 0; i < 4; i++) {
        u32 type = (u32)(control >> (16 + 4 * i)) & 3;
        if (!(control & (3ull << (2 * i))) || (type != 3 && (type != 1 || access != WRITE))) continue;
        static const u8 lengths[] = {1, 2, 8, 4};
        u32 width = lengths[(control >> (18 + 4 * i)) & 3];
        u64 base = x->dr[i] & ~(u64)(width - 1);
        if (address >= base ? address - base < width : base - address < size) x->debug_hits |= (u8)(1u << i);
    }
}

static inline __attribute__((always_inline)) void watch_data(X86 *x, u64 address, u32 size, u32 access) {
    if (x->debug_data && access != FETCH) record_watchpoint(x, address, size, access);
}

static bool memory(X86 *x, u64 address, u32 size, u32 access, Memory *m) {
    if (address > (x->mode64 ? USIZE_MAX : 0xffffffffu) - (size - 1))
        return fault(x, "linear range wraps", address);
    *m = (Memory){.first = (u32)min_size(size, 4096 - (address & 4095))};
    if (!translate(x, address, access, &m->p)) return false;
    if (m->first < size && !translate(x, address + m->first, access, &m->tail)) return false;
    if (access != FETCH && x->cpl == 3 && (x->flags & AC) && (x->cr0 & AM) && address % size)
        return exception(x, ALIGN_CHECK, 0, "unaligned access with alignment checking enabled", address);
    watch_data(x, address, size, access);
    if (on_apic(x, m->p)) {
        if (access == FETCH || size != 4 || m->first != size || (m->p & 15))
            return fault(x, "invalid xAPIC memory access width or alignment", address);
        m->mmio = true;
        return true;
    }
    if (on_device(x, m->p) || on_ioapic(x, m->p)) {
        u64 base = on_ioapic(x, m->p) ? X86_IOAPIC_BASE : x->mmio_base;
        u32 span = on_ioapic(x, m->p) ? 4096 : x->mmio_size;
        if (access == FETCH || m->first != size || size > span - (m->p - base))
            return fault(x, "invalid device memory access", address);
        m->mmio = true;
        return true;
    }
    return ram_span(x, m->p, m->first, address) &&
        (m->first == size || ram_span(x, m->tail, size - m->first, address + m->first));
}

static u32 apic_highest(const u32 bits[8]) {
    for (u32 i = 8; i--;) if (bits[i]) return i * 32 + 31u - (u32)__builtin_clz(bits[i]);
    return 0;
}

static bool apic_enabled(const X86Apic *a) { return (a->base_msr & LAPIC_ENABLE) && (a->spurious & 0x100); }
static u32 apic_priority(const X86Apic *a) {
    u32 active = apic_highest(a->isr) & 0xf0;
    return (a->priority & 0xf0) >= active ? a->priority : active;
}
static void apic_refresh(X86Apic *a) {
    a->ready = apic_enabled(a) && (apic_highest(a->irr) >> 4) > (apic_priority(a) >> 4);
}

void x86_apic_raise(X86 *x, u8 vector, bool level) {
    X86Apic *a = &x->apic;
    if (!apic_enabled(a) || vector < 16) return;
    u32 bit = 1u << (vector & 31);
    a->irr[vector >> 5] |= bit;
    if (level) a->tmr[vector >> 5] |= bit;
    else a->tmr[vector >> 5] &= ~bit;
    apic_refresh(a);
}

bool x86_apic_deliver(X86 *x) {
    X86Apic *a = &x->apic;
    if (!a->ready) return false;
    u32 vector = apic_highest(a->irr), bit = 1u << (vector & 31);
    if (!x86_deliver_irq(x, (u8)vector)) return false;
    a->irr[vector >> 5] &= ~bit;
    a->isr[vector >> 5] |= bit;
    a->delivered++;
    apic_refresh(a);
    return true;
}

static u32 apic_divisor(const X86Apic *a) {
    u32 code = (a->timer_divide & 3) | ((a->timer_divide & 8) >> 1);
    return 1u << ((code + 1) & 7);
}

static u64 apic_after(u64 now, u64 delta) { return delta < USIZE_MAX - now ? now + delta : USIZE_MAX; }
static u32 apic_timer_mode(const X86Apic *a) { return (a->timer_lvt >> 17) & 3; }

void x86_set_bus_deadline(X86 *x, u64 when) {
    x->bus_deadline = when;
    x->event_at = min_size(when, x->apic.timer_at);
}

static void apic_schedule(X86 *x, u64 when) {
    x->apic.timer_at = when;
    x->event_at = min_size(when, x->bus_deadline);
}

bool x86_apic_timer_unmasked(const X86 *x) {
    return apic_enabled(&x->apic) && !(x->apic.timer_lvt & 0x10000) && (x->apic.timer_lvt & 0xff) >= 16 &&
        ((x->apic.timer_lvt & 0xf0) > (apic_priority(&x->apic) & 0xf0));
}

void x86_apic_tick(X86 *x) {
    X86Apic *a = &x->apic;
    if (a->timer_at == USIZE_MAX || x->ticks < a->timer_at) return;
    if (apic_timer_mode(a) == 1 && a->timer_initial) {
        u64 period = (u64)a->timer_initial * apic_divisor(a);
        apic_schedule(x, apic_after(x->ticks, period - (x->ticks - a->timer_at) % period));
    } else {
        apic_schedule(x, USIZE_MAX);
        if (apic_timer_mode(a) == 2) a->tsc_deadline = 0;
    }
    if (!(a->timer_lvt & 0x10000) && apic_enabled(a) && (u8)a->timer_lvt >= 16) {
        if (apic_timer_mode(a) == 2) a->deadline_raised++;
        x86_apic_raise(x, (u8)a->timer_lvt, false);
    }
}

static bool apic_access(X86 *x, u64 p, bool write, u64 *value) {
    X86Apic *a = &x->apic;
    u32 offset = (u32)(p - LAPIC_BASE), data = write ? (u32)*value : 0;
    u32 *reg, mask;
    if (offset >= 0x100 && offset < 0x280 && !write) {
        u32 word = (offset >> 4) & 7;
        *value = offset < 0x180 ? a->isr[word] : offset < 0x200 ? a->tmr[word] : a->irr[word];
        return true;
    }
    switch (offset) {
    case 0x20:
    case 0x30: case 0xa0:
        if (write) return stop(x, X86_UNSUPPORTED, "write to read-only xAPIC register", p);
        *value = offset == 0x30 ? 0x00050014u : offset == 0xa0 ? apic_priority(a) : (u32)x->apic_id << 24;
        return true;
    case 0x80: reg = &a->priority; mask = 0xff; break;
    case 0xb0: {
        if (!write) return stop(x, X86_UNSUPPORTED, "read from xAPIC EOI", p);
        u32 vector = apic_highest(a->isr);
        if (vector) {
            u32 bit = 1u << (vector & 31);
            a->isr[vector >> 5] &= ~bit;
            if (a->tmr[vector >> 5] & bit) {
                a->tmr[vector >> 5] &= ~bit;
                if (x->apic_eoi) x->apic_eoi(x->bus, x->apic_id, (u8)vector);
            }
        }
        apic_refresh(a);
        return true;
    }
    case 0xd0: reg = &a->logical; mask = 0xff000000u; break;
    case 0xe0:
        if (write) a->destination = data | 0x0fffffff;
        else *value = a->destination;
        return true;
    case 0xf0: reg = &a->spurious; mask = 0x1ff; break;
    case 0x280: if (!write) *value = 0; return true;
    case 0x300:
        if (!write) { *value = 0; return true; }
        if (x->ipi) return x->ipi(x->bus, x->apic_id, a->icr_high >> 24, data) ||
            stop(x, X86_UNSUPPORTED, "unsupported SMP xAPIC IPI", p);
        if ((data & 0x700) || (data & 0x800))
            return stop(x, X86_UNSUPPORTED, "non-fixed or logical xAPIC IPI", p);
        if (((data >> 18) & 3) != 3 && (((data >> 18) & 3) || a->icr_high == 0))
            x86_apic_raise(x, (u8)data, false);
        return true;
    case 0x310: reg = &a->icr_high; mask = 0xff000000u; break;
    case 0x320: {
        if (!write) { *value = a->timer_lvt; return true; }
        if ((data & ~0x700ffu) || ((data >> 17) & 3) == 3)
            return stop(x, X86_UNSUPPORTED, "invalid local APIC timer mode", p);
        u32 old_mode = apic_timer_mode(a);
        a->timer_lvt = data & ~0x1000u;
        if (old_mode != apic_timer_mode(a) && (old_mode == 2 || apic_timer_mode(a) == 2))
            apic_schedule(x, apic_timer_mode(a) == 2 && a->tsc_deadline ? a->tsc_deadline : USIZE_MAX);
        return true;
    }
    case 0x330: case 0x340: case 0x350: case 0x360: case 0x370:
        reg = &a->lvt[(offset - 0x330) >> 4];
        mask = offset == 0x350 || offset == 0x360 ? 0x1a7ff : 0x107ff;
        if (write) data &= mask; // Delivery status and remote IRR are read-only.
        if (write) *reg = data;
        else *value = *reg;
        return true;
    case 0x3e0: reg = &a->timer_divide; mask = 0x0b; break;
    case 0x380:
        if (apic_timer_mode(a) == 2) { if (!write) *value = 0; return true; }
        if (write) {
            a->timer_initial = data;
            apic_schedule(x, data ? apic_after(x->ticks, (u64)data * apic_divisor(a)) : USIZE_MAX);
        } else *value = a->timer_initial;
        return true;
    case 0x390:
        if (write) return stop(x, X86_UNSUPPORTED, "write to xAPIC current count", p);
        *value = a->timer_at == USIZE_MAX || a->timer_at <= x->ticks || apic_timer_mode(a) == 2 ? 0 :
            (a->timer_at - x->ticks - 1) / apic_divisor(a) + 1;
        return true;
    default: return stop(x, X86_UNSUPPORTED, "unimplemented xAPIC register", p);
    }
    if (write) {
        if (*value & ~((u64)mask)) return stop(x, X86_UNSUPPORTED, "unimplemented xAPIC register bits", p);
        *reg = (u32)*value;
        apic_refresh(a);
    } else *value = *reg;
    return true;
}

static bool mmio_access(X86 *x, u64 p, u32 size, bool write, u64 *value) {
    if (on_ioapic(x, p)) {
        if (x->ioapic_mmio(x->bus, (u32)(p - X86_IOAPIC_BASE), size, write, value)) return true;
    } else if (on_device(x, p)) {
        if (x->mmio(x->bus, (u32)(p - x->mmio_base), size, write, value)) return true;
    } else return apic_access(x, p, write, value);
    return stop(x, X86_UNSUPPORTED, write ? "unimplemented or invalid device MMIO write" :
        "unimplemented or invalid device MMIO read", p);
}

static u64 cached_ram(X86 *x, u64 address, u32 size, bool write) {
    u64 page = address & ~PAGE_MASK;
    u32 offset = (u32)(address & PAGE_MASK);
    X86PageMemo *memo = &x->data_pages[(address >> 12) % X86_DATA_PAGES];
    if (!memo->watch_end || memo->linear != page || (write && !memo->writable) ||
        offset + size > 4096 || !x->mode64 || (x->cpl == 3 && (x->flags & AC) && (x->cr0 & AM)))
        return USIZE_MAX;
#ifdef RT_DIAGNOSTICS
    x->data_hits++;
#endif
    return memo->physical + offset;
}

static bool mem_read(X86 *x, u64 address, u32 size, u32 access, u64 *value) {
    if (access != FETCH) {
        u64 p = cached_ram(x, address, size, access == WRITE);
        if (p != USIZE_MAX) {
            watch_data(x, address, size, access);
            *value = little_get(x->ram + p, size);
            return true;
        }
    }
    Memory m;
    if (!memory(x, address, size, access, &m)) return false;
    if (m.mmio) return mmio_access(x, m.p, size, false, value);
    *value = little_get(x->ram + m.p, m.first);
    if (m.first < size) *value |= little_get(x->ram + m.tail, size - m.first) << (m.first * 8);
    return true;
}

static void invalidate_ram(X86 *x, u64 p, usize size) {
    // Watch physical paging entries so writes through a virtual alias also invalidate.
    if (p < x->watch_high && p + size > x->watch_low) {
        if (p < x->code_page.watch_end && p + size > x->code_page.watch_start) x->code_page.watch_end = 0;
        for (u32 i = 0; i < X86_DATA_PAGES; i++) {
            X86PageMemo *memo = &x->data_pages[i];
            if (p < memo->watch_end && p + size > memo->watch_start) memo->watch_end = 0;
        }
    }
}

static __attribute__((cold, noinline)) void invalidate_peer_ram(X86 *x, u64 p, usize size) {
    for (u32 i = 0; i < x->cpu_count; i++)
        if (&x->peers[i] != x) invalidate_ram(&x->peers[i], p, size);
}

static inline void ram_written(X86 *x, u64 p, usize size) {
    invalidate_ram(x, p, size);
    if (x->peers) invalidate_peer_ram(x, p, size);
}

static void ram_put(X86 *x, u64 p, u32 size, u64 value) {
    ram_written(x, p, size);
    little_put(x->ram + p, size, value);
}

bool x86_dma_write(X86 *x, u64 address, const void *source, usize size) {
    if (address > x->ram_size || size > x->ram_size - address) return false;
    ram_written(x, address, size);
    memcpy(x->ram + address, source, size);
    return true;
}

static void write_ram(X86 *x, Memory m, u32 size, u64 value) {
    ram_put(x, m.p, m.first, value);
    if (m.first < size) ram_put(x, m.tail, size - m.first, value >> (m.first * 8));
}

static bool mem_write(X86 *x, u64 address, u32 size, u64 value) {
    u64 p = cached_ram(x, address, size, true);
    if (p != USIZE_MAX) { watch_data(x, address, size, WRITE); ram_put(x, p, size, value); return true; }
    Memory m;
    if (!memory(x, address, size, WRITE, &m)) return false;
    if (m.mmio) return mmio_access(x, m.p, size, true, &value);
    write_ram(x, m, size, value);
    return true;
}

typedef struct Decode {
    X86 *x;
    X86Decoded *cached;
    u64 next, fetch_physical;
    u32 length, fetch_left, extra_steps;
    u8 rex, segment, rep;
    bool op16, addr32, lock, repeat, suppress_debug;
} Decode;

static u32 address_size(const Decode *d) {
    if (d->x->mode64) return d->addr32 ? 4u : 8u;
    return d->x->bootstrap16 && !d->addr32 ? 2u : 4u;
}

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
    if (on_apic(x, p) || on_ioapic(x, p) || on_device(x, p)) return fault(x, "instruction fetch from MMIO", at);
    if (!ram_span(x, p, size, at)) return false;
    // This translation is valid only during this instruction's decode.
    d->fetch_physical = p;
    d->fetch_left = (u32)min_size(left, x->ram_size - p);
    return true;
}

static u64 take(Decode *d, u32 size) {
    u64 value = 0;
    if (d->x->stop != X86_RUNNING) return 0;
    if (size > 15 - d->length) { gp(d->x, "instruction exceeds 15 bytes", d->x->rip); return 0; }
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

static inline __attribute__((always_inline)) u8 take_byte(Decode *d) {
    if (d->fetch_left && d->length < 15 && d->x->stop == X86_RUNNING) {
        d->next++;
        d->length++;
        d->fetch_left--;
        return d->x->ram[d->fetch_physical++];
    }
    return (u8)take(d, 1);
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
    case 0: a = x->cpu_count > 1 ? 0x0b : 7; b = 0x65657247; d = 0x6569666e; c = 0x4d56646c; break; // GreenfieldVM
    case 1:
        a = 0x600;
        c = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 13) | (1u << 19) |
            (1u << 20) | (1u << 23) | (1u << 25);
        if (x->random) c |= 1u << 30;
        d = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 15) |
            (1u << 24) | (1u << 25) | (1u << 26);
        if (x->apic.advertised) { d |= 1u << 9; c |= 1u << 24; }
        if (x->cpu_count > 1) {
            b = ((u32)x->apic_id << 24) | ((u32)x->cpu_count << 16);
            d |= (1u << 28) | (1u << 9);
        }
        break;
    case 7:
        if (!(u32)x->gpr[X86_CX])
            b = 1u | (1u << 8) | (1u << 19) | (1u << 29) | (x->random ? 1u << 18 : 0);
        break;
    case 0x0b:
        if (x->cpu_count > 1) {
            u32 level = (u32)x->gpr[X86_CX];
            c = (u8)level;
            d = x->apic_id;
            if (level == 0) {
                a = x->threads_per_core == 2;
                b = x->threads_per_core;
                c |= 1u << 8;
            }
            if (level == 1) {
                a = 32u - (u32)__builtin_clz((u32)x->cpu_count - 1);
                b = x->cpu_count;
                c |= 2u << 8;
            }
        }
        break;
    case 0x80000000: a = 0x80000001; break;
    case 0x80000001:
        c = 1; // LAHF/SAHF in long mode.
        d = (1u << 11) | (1u << 20) | (1u << 27) | (1u << 29); // SYSCALL, NX, RDTSCP, long mode.
        break;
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

typedef struct Operand { u64 address; u32 reg; bool is_reg, ip_relative, stack_segment; } Operand;
typedef struct ModRM { Operand operand; u32 reg, group; } ModRM;
enum { NO_REG = 16, FORM_REG = 1, FORM_IP = 2 };

static Operand reg_operand(u32 reg) { return (Operand){.reg = reg, .is_reg = true}; }

static ModRM modrm(Decode *d) {
    if (d->cached && d->cached->form.length && d->cached->form.at == d->length) {
        const X86AddressForm *f = &d->cached->form;
        d->length += f->length;
        d->next += f->length;
        d->fetch_left -= f->length;
        d->fetch_physical += f->length;
#ifdef RT_DIAGNOSTICS
        d->x->address_hits++;
#endif
        if (f->flags & FORM_REG) return (ModRM){reg_operand(f->base), f->reg, f->group};
        u64 address = (u64)(i64)f->displacement;
        if (f->base != NO_REG) address += d->x->gpr[f->base];
        if (f->index != NO_REG) address += d->x->gpr[f->index] << f->shift;
        return (ModRM){{.address = address, .ip_relative = (f->flags & FORM_IP) != 0}, f->reg, f->group};
    }
    u32 at = d->length;
    u8 m = take_byte(d);
    u32 mod = m >> 6, rm = m & 7, group = (m >> 3) & 7, r = group + ((d->rex & 4) ? 8u : 0u);
    u32 base = rm + ((d->rex & 1) ? 8u : 0u);
    if (mod == 3) {
        if (d->cached && d->length <= 8 && d->x->stop == X86_RUNNING)
            d->cached->form = (X86AddressForm){.base = (u8)base, .reg = (u8)r, .group = (u8)group,
                .flags = FORM_REG, .at = (u8)at, .length = 1};
        return (ModRM){reg_operand(base), r, group};
    }
    Operand op = {0};
    if (d->x->bootstrap16 && !d->addr32) {
        static const u8 first[] = {X86_BX, X86_BX, X86_BP, X86_BP, X86_SI, X86_DI, X86_BP, X86_BX};
        if (!mod && rm == 6) op.address = take(d, 2);
        else {
            op.address = d->x->gpr[first[rm]];
            op.stack_segment = first[rm] == X86_BP;
            if (rm < 4) op.address += d->x->gpr[rm & 1 ? X86_DI : X86_SI];
            if (mod) op.address += sign_extend(take(d, mod == 1 ? 1u : 2u), mod == 1 ? 1u : 2u);
        }
        return (ModRM){op, r, group};
    }
    u32 index = NO_REG, shift = 0;
    bool disp32 = mod == 0 && rm == 5;
    if (rm == 4) {
        u8 sib = take_byte(d);
        u32 raw_index = (sib >> 3) & 7;
        if (raw_index != 4 || (d->rex & 2)) {
            index = raw_index + ((d->rex & 2) ? 8u : 0u);
            shift = sib >> 6;
            op.address = d->x->gpr[index] << shift;
        }
        disp32 = mod == 0 && (sib & 7) == 5;
        base = (sib & 7) + ((d->rex & 1) ? 8u : 0u);
    } else if (disp32 && d->x->mode64) op.ip_relative = true;
    if (!disp32) op.address += d->x->gpr[base];
    u64 displacement = 0;
    if (mod == 1) displacement = sign_extend(take_byte(d), 1);
    if (mod == 2 || disp32) displacement = sign_extend(take(d, 4), 4);
    op.address += displacement;
    if (d->cached && d->length <= 8 && d->x->stop == X86_RUNNING)
        d->cached->form = (X86AddressForm){.displacement = (i32)displacement, .base = (u8)(disp32 ? NO_REG : base),
            .index = (u8)index, .shift = (u8)shift, .reg = (u8)r, .group = (u8)group,
            .flags = op.ip_relative ? FORM_IP : 0, .at = (u8)at, .length = (u8)(d->length - at)};
    return (ModRM){op, r, group};
}

static u64 effective(const Decode *d, Operand op) {
    u64 result = op.address + (op.ip_relative ? d->next : 0);
    if (d->x->mode64 && !d->addr32) return result;
    return d->x->bootstrap16 && !d->addr32 ? (u16)result : (u32)result;
}

static u64 linear(const Decode *d, Operand op) {
    if (d->x->bootstrap16) {
        u32 segment = op.stack_segment ? X86_SS : X86_DS;
        switch (d->segment) {
        case 0x26: segment = X86_ES; break;
        case 0x2e: segment = X86_CS; break;
        case 0x36: segment = X86_SS; break;
        case 0x3e: segment = X86_DS; break;
        case 0x64: segment = X86_FS; break;
        case 0x65: segment = X86_GS; break;
        }
        return effective(d, op) + ((u32)d->x->seg[segment] << 4);
    }
    return effective(d, op) + (d->segment == 0x64 ? d->x->fs_base : d->segment == 0x65 ? d->x->gs_base : 0);
}

static bool operand_read_access(Decode *d, Operand op, u32 size, u32 access, u64 *value) {
    if (d->x->stop != X86_RUNNING) return false;
    if (!op.is_reg) return mem_read(d->x, linear(d, op), size, access, value);
    *value = read_reg(d, op.reg, size);
    return true;
}

static bool operand_read(Decode *d, Operand op, u32 size, u64 *value) {
    return operand_read_access(d, op, size, READ, value);
}

static bool operand_write(Decode *d, Operand op, u32 size, u64 value) {
    if (d->x->stop != X86_RUNNING) return false;
    if (!op.is_reg) return mem_write(d->x, linear(d, op), size, value);
    write_reg(d, op.reg, size, value);
    return true;
}

static bool lock_ok(Decode *d, Operand dest, bool allowed) {
    if (d->x->stop != X86_RUNNING) return false;
    return !d->lock || (allowed && !dest.is_reg) || ud(d->x, "invalid LOCK operand");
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

enum { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP, TEST, INC, DEC, NEG };

static u64 alu_result(const X86 *x, u32 size, u32 kind, u64 a, u64 b, u64 *new_flags) {
    u64 mask = mask_for(size), sign = 1ull << (8 * size - 1);
    a &= mask; b &= mask;
    if (kind == INC || kind == DEC) b = 1;
    if (kind == NEG) { b = a; a = 0; }
    bool addition = kind == ADD || kind == ADC || kind == INC;
    bool subtraction = kind == SUB || kind == SBB || kind == CMP || kind == DEC || kind == NEG;
    u64 carry = (kind == ADC || kind == SBB) ? x->flags & CF : 0;
    u64 n, partial = 0;
    if (addition) { partial = (a + b) & mask; n = (partial + carry) & mask; }
    else if (subtraction) { partial = (a - b) & mask; n = (partial - carry) & mask; }
    else if (kind == OR) n = a | b;
    else if (kind == XOR) n = a ^ b;
    else n = a & b;
    u64 clear = CF | PF | AF | ZF | SF | OF;
    u64 flags = result_flags(n, size);
    if (addition || subtraction) {
        if (kind == INC || kind == DEC) clear &= ~CF;
        else if (addition ? partial < a || n < partial : a < b || partial < carry) flags |= CF;
        if ((a ^ b ^ n) & 16) flags |= AF;
        if (((addition ? ~(a ^ b) : a ^ b) & (a ^ n) & sign)) flags |= OF;
    }
    *new_flags = (x->flags & ~clear) | flags;
    return n;
}

static bool alu(Decode *d, Operand dest, u32 size, u32 kind, u64 b) {
    u64 a, flags;
    bool store = kind != CMP && kind != TEST;
    if (!operand_read_access(d, dest, size, store ? WRITE : READ, &a)) return false;
    u64 n = alu_result(d->x, size, kind, a, b, &flags);
    if (store && !operand_write(d, dest, size, n)) return false;
    d->x->flags = flags;
    return true;
}

static bool exchange(Decode *d, ModRM m, u32 size, u8 op) {
    X86 *x = d->x;
    u64 old, source;
    if (!lock_ok(d, m.operand, true) || !operand_read_access(d, m.operand, size, WRITE, &old)) return false;
    source = read_reg(d, m.reg, size);
    if (op == 0x87) {
        if (!operand_write(d, m.operand, size, source)) return false;
        write_reg(d, m.reg, size, old);
    } else if (op == 0xc1) {
        u64 flags, n = alu_result(x, size, ADD, old, source, &flags);
        if (!operand_write(d, m.operand, size, n)) return false;
        if (!m.operand.is_reg || m.operand.reg != m.reg) write_reg(d, m.reg, size, old);
        x->flags = flags;
    } else {
        u64 flags, accumulator = read_reg(d, X86_AX, size);
        (void)alu_result(x, size, CMP, accumulator, old, &flags);
        bool equal = (flags & ZF) != 0;
        if (!operand_write(d, m.operand, size, equal ? source : old)) return false;
        if (!equal) write_reg(d, X86_AX, size, old);
        x->flags = flags;
    }
    return true;
}

static bool cmpxchg_pair(Decode *d) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if (m.operand.is_reg && (m.group == 6 || m.group == 7)) {
        if (d->lock || d->rep || !x->random) return ud(x, "unavailable or invalid random instruction");
        u8 bytes[8];
        u32 width = d->rex & 8 ? 8u : d->op16 ? 2u : 4u;
        bool ok = x->random(bytes, width) == 0;
        set_reg(x, m.operand.reg, width, ok ? little_get(bytes, width) : 0);
        x->flags = (x->flags & ~(OF | SF | ZF | AF | PF | CF)) | (ok ? CF : 0);
        return true;
    }
    if (m.group != 1 || m.operand.is_reg) return unsupported(x, "CMPXCHG8B/16B encoding");
    if (d->rex & 8) {
        u64 address = linear(d, m.operand);
        if (address & 15) return gp(x, "unaligned CMPXCHG16B", address);
        Memory mem;
        if (!memory(x, address, 16, WRITE, &mem)) return false;
        if (mem.mmio) return fault(x, "CMPXCHG16B needs RAM", address);
        u64 low = little_get(x->ram + mem.p, 8), high = little_get(x->ram + mem.p + 8, 8);
        bool equal = low == x->gpr[X86_AX] && high == x->gpr[X86_DX];
        ram_written(x, mem.p, 16);
        little_put(x->ram + mem.p, 8, equal ? x->gpr[X86_BX] : low);
        little_put(x->ram + mem.p + 8, 8, equal ? x->gpr[X86_CX] : high);
        x->flags = (x->flags & ~ZF) | (equal ? ZF : 0);
        if (!equal) { x->gpr[X86_AX] = low; x->gpr[X86_DX] = high; }
        return true;
    }
    u64 value, expected = (u32)x->gpr[X86_AX] | (u64)(u32)x->gpr[X86_DX] << 32;
    u64 replacement = (u32)x->gpr[X86_BX] | (u64)(u32)x->gpr[X86_CX] << 32;
    if (!operand_read_access(d, m.operand, 8, WRITE, &value) ||
        !operand_write(d, m.operand, 8, value == expected ? replacement : value)) return false;
    if (value == expected) x->flags |= ZF;
    else {
        x->flags &= ~ZF;
        set_reg(x, X86_AX, 4, value); set_reg(x, X86_DX, 4, value >> 32);
    }
    return true;
}

static bool rotate(Decode *d, Operand dest, u32 size, u32 kind, u32 count, u64 a) {
    u32 bits = size * 8;
    bool through = kind >= 2, right = (kind & 1) != 0;
    u32 ring_bits = bits + (u32)through, steps = count % ring_bits;
    if (through && !steps) return true;
    unsigned __int128 ring = through ? ((unsigned __int128)a << 1) | (d->x->flags & CF) : a;
    if (steps) {
        u32 shift = right ? ring_bits - steps : steps;
        ring = ((ring << shift) | (ring >> (ring_bits - shift))) & (((unsigned __int128)1 << ring_bits) - 1);
    }
    u64 value = (u64)(ring >> (through ? 1 : 0));
    bool carry = through ? (ring & 1) != 0 : right ? (value >> (bits - 1)) != 0 : (value & 1) != 0;
    if (!operand_write(d, dest, size, value)) return false;
    u64 flags = d->x->flags;
    flags = (flags & ~CF) | (carry ? CF : 0);
    if (count == 1) {
        bool high = (value >> (bits - 1)) != 0;
        bool other = right ? ((value >> (bits - 2)) & 1) != 0 : carry;
        flags = (flags & ~OF) | (high != other ? OF : 0);
    }
    d->x->flags = flags;
    return true;
}

static bool shift(Decode *d, Operand dest, u32 size, u32 kind, u32 count) {
    if (kind == 6) return unsupported(d->x, "shift group");
    u64 a;
    if (!operand_read(d, dest, size, &a)) return false;
    count &= size == 8 ? 63u : 31u;
    if (!count) return true;
    if (kind < 4) return rotate(d, dest, size, kind, count, a);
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
    if (d->x->mode64 && !canonical(target)) return gp(d->x, "noncanonical branch target", target);
    d->next = target;
    return true;
}

static bool relative(Decode *d, u32 size, bool taken) {
    if (!d->x->bootstrap16 && d->op16 && size != 1) return unsupported(d->x, "16-bit branch");
    u64 displacement = sign_extend(take(d, size), size);
    if (d->x->bootstrap16 && size != 4 && taken && d->x->stop == X86_RUNNING) {
        u32 base = (u32)d->x->seg[X86_CS] << 4;
        d->next = base + (u16)(d->next + displacement - base);
        return true;
    }
    return d->x->stop == X86_RUNNING && (!taken || jump(d, d->next + displacement));
}

static bool privileged(X86 *x) {
    return !x->cpl || gp(x, "privileged instruction in user mode", x->rip);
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

typedef enum X86Event { HARDWARE, SOFTWARE, EXCEPTION, DEBUG_TRAP } X86Event;

static bool event_entry(X86 *x, u8 vector, u8 from, X86Event kind, u32 error) {
    u32 offset = (u32)vector * 16;
    if (offset + 15 > x->idt_limit || x->idt > USIZE_MAX - offset - 15)
        return fault(x, "event vector outside IDT", vector);
    u64 at = x->idt + offset, low, high;
    if (!mem_read(x, at, 8, READ, &low) || !mem_read(x, at + 8, 8, READ, &high)) return false;
    u8 gate = (u8)(low >> 40) & 0x9f;
    u32 ist = (u32)(low >> 32) & 7;
    if ((gate != 0x8e && gate != 0x8f) || (low & (0xf8ull << 32)) || high >> 32)
        return fault(x, "event needs a present 64-bit gate", at);
    if (kind == SOFTWARE && from > ((low >> 45) & 3))
        return exception(x, GP, ((u32)vector << 3) | 2, "software interrupt above gate privilege", at);
    u16 cs = (u16)(low >> 16);
    u64 code, target = (low & 0xffff) | ((low >> 32) & 0xffff0000) | (high << 32);
    if (!descriptor(x, cs, 0, &code)) return false;
    if (!code64(code) || !canonical(target)) return fault(x, "invalid event handler address or code segment", target);

    u64 old_sp = x->gpr[X86_SP], sp = old_sp;
    if (from || ist) {
        u32 slot = ist ? 28 + ist * 8 : 4;
        if (!x->tr || x->tr_limit < slot + 7 || x->tss > USIZE_MAX - slot - 7)
            return fault(x, "event stack outside task state segment", x->tss);
        if (!mem_read(x, x->tss + slot, 8, READ, &sp)) return false;
    }
    u64 aligned = sp & ~15ull;
    u64 saved = x->flags | ((kind == EXCEPTION || x->in_repeat) ? RF : 0);
    u64 frame[] = {error, x->rip, x->seg[X86_CS], saved, old_sp, x->seg[X86_SS]};
    Memory dest[sizeof frame / sizeof *frame];
    u32 first = kind == EXCEPTION && (vector == GP || vector == PF_VECTOR || vector == ALIGN_CHECK) ? 0u : 1u;
    u32 slots = (u32)(sizeof frame / sizeof *frame) - first;
    if (!canonical(sp) || aligned < (u64)slots * 8) return fault(x, "invalid event stack pointer", sp);
    // Validate the entire frame before modifying guest memory.
    u64 next = aligned - (u64)slots * 8;
    for (u32 i = 0; i < slots; i++) {
        u64 slot = next + (u64)i * 8;
        if (!memory(x, slot, 8, WRITE, &dest[i])) return false;
        if (dest[i].mmio) return fault(x, "event stack points to MMIO", slot);
    }
    for (u32 i = 0; i < slots; i++) write_ram(x, dest[i], 8, frame[first + i]);
    x->rip = target;
    x->gpr[X86_SP] = next;
    x->seg[X86_CS] = cs;
    if (from) x->seg[X86_SS] = 0;
    x->flags &= ~(TF | RF | NT | (gate == 0x8e ? IF : 0));
    x->irq_shadow = 0;
    x->in_repeat = false;
    return true;
}

static bool deliver_event(X86 *x, u8 vector, X86Event kind, u32 error) {
    x->debug_data = false;
    x->stop = X86_RUNNING;
    x->why = 0;
    x->fault_pending = false;
    if (!x->mode64) return unsupported(x, "event delivery outside 64-bit mode");
    u8 from = x->cpl;
    if (from) invalidate_pages(x);
#ifdef RT_DIAGNOSTICS
    else if (x->code_page.watch_end) x->warm_ring0_events++;
#endif
    x->cpl = 0;
    if (event_entry(x, vector, from, kind, error)) return true;
    x->cpl = from;
    if (from) invalidate_pages(x);
    return false;
}

bool x86_deliver_irq(X86 *x, u8 vector) {
    if (!x86_irq_ready(x)) return false;
    x->opcode = 0;
    return deliver_event(x, vector, HARDWARE, 0);
}

static bool deliver_exception(X86 *x) {
    u8 vector = x->fault_vector;
    if (x->stop != X86_FAULT || !x->fault_pending || !x->mode64 || (u32)vector * 16 + 15 > x->idt_limit)
        return false;
    u32 error = x->fault_error;
    if (deliver_event(x, vector, EXCEPTION, error)) return true;
    x->fault_pending = true;
    x->fault_vector = vector;
    x->fault_error = error;
    return false;
}

static bool debug_event(X86 *x, u32 status, bool trap) {
    x->dr[6] |= status;
    x->dr[7] &= ~(u64)DR_GD;
    x->debug_data = false;
    if (trap && x->mode64 && x->idt_limit >= 31) return deliver_event(x, DB, DEBUG_TRAP, 0);
    (void)exception(x, DB, 0, trap ? "debug trap" : "debug fault", x->rip);
    return !trap && deliver_exception(x);
}

static u32 instruction_breakpoints(const X86 *x) {
    u64 control = x->dr[7];
    u32 hits = 0;
    for (u32 i = 0; i < 4; i++)
        if ((control & (3ull << (2 * i))) && !(control & (3ull << (16 + 4 * i))) && x->dr[i] == x->rip)
            hits |= 1u << i;
    return hits;
}

enum { DEBUG_STEP = 1, DEBUG_WATCH = 2, DEBUG_DELIVERED = 4, DEBUG_STOP = 8 };

static __attribute__((cold, noinline)) u32 debug_before(X86 *x) {
    u64 flags = x->flags, control = x->dr[7];
    x->flags &= ~RF;
    u32 mode = flags & TF ? DEBUG_STEP : 0;
    if (!(control & 0xff)) return mode;
    if (!(flags & RF) && x->irq_shadow >= 0) {
        u32 hits = instruction_breakpoints(x);
        if (hits) return debug_event(x, hits, false) ? DEBUG_DELIVERED : DEBUG_STOP;
    }
    if (control & 0x55550000u) {
        x->debug_data = true;
        x->debug_hits = 0;
        mode |= DEBUG_WATCH;
    }
    return mode;
}

static __attribute__((cold, noinline)) bool debug_after(X86 *x, u32 mode, bool suppress) {
    u32 hits = mode & DEBUG_WATCH ? x->debug_hits : 0;
    x->debug_data = false;
    if (!(mode & DEBUG_STEP) && !hits) return true;
    if (x->irq_shadow < 0 || suppress || (x->stop != X86_RUNNING && x->stop != X86_HALTED)) return true;
    if (x->stop == X86_HALTED) x->stop = X86_RUNNING;
    return debug_event(x, hits | (mode & DEBUG_STEP ? DR_BS : 0u), true);
}

static bool syscall_entry(Decode *d) {
    X86 *x = d->x;
    if (!x->mode64 || !(x->efer & 1)) return ud(x, "SYSCALL not enabled in long mode");
    u16 cs = (u16)(x->star >> 32) & 0xfffcu;
    if (!cs || cs > 0xfff4) return gp(x, "invalid SYSCALL segment fields", cs);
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

static bool syscall_return(Decode *d) {
    X86 *x = d->x;
    if (!x->mode64 || !(x->efer & 1)) return ud(x, "SYSRET not enabled in long mode");
    if (!privileged(x)) return false;
    if (!(d->rex & 8)) return unsupported(x, "32-bit SYSRET");
    u32 base = (u16)(x->star >> 48) & 0xfffcu;
    if (base > 0xffec) return gp(x, "invalid SYSRET segment fields", base);
    u64 flags = x->gpr[11];
    if (flags & (IOPL | NT)) return unsupported(x, "SYSRET flags");
    if (!jump(d, x->gpr[X86_CX])) return false;
    x->seg[X86_CS] = (u16)(base + 16 + 3);
    x->seg[X86_SS] = (u16)(base + 8 + 3);
    x->flags = (flags & (RFLAGS_MASK & ~(RF | VM))) | 2;
    invalidate_pages(x);
    x->cpl = 3;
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
    if (frame[2] & (IOPL | NT | VM)) return unsupported(x, "IRET flags");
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
    case 0x6e0: reg = &x->apic.tsc_deadline; break;
    case 0x174: reg = &x->sysenter_cs; break;
    case 0x175: reg = &x->sysenter_sp; break;
    case 0x176: reg = &x->sysenter_ip; break;
    case 0xc0000080: reg = &x->efer; break;
    case 0xc0000081: reg = &x->star; break;
    case 0xc0000082: reg = &x->lstar; break;
    case 0xc0000083: reg = &x->cstar; break;
    case 0xc0000084: reg = &x->fmask; break;
    case 0xc0000100: reg = &x->fs_base; break;
    case 0xc0000101: reg = &x->gs_base; break;
    case 0xc0000102: reg = &x->kernel_gs_base; break;
    case 0xc0000103: reg = &x->tsc_aux; break;
    default: return gp(x, "unimplemented MSR index", index);
    }
    if (!write) {
        set_reg(x, X86_AX, 4, *reg);
        set_reg(x, X86_DX, 4, *reg >> 32);
        return true;
    }
    u64 value = (u32)x->gpr[X86_AX] | ((u64)(u32)x->gpr[X86_DX] << 32);
    if (reg == &x->tsc_aux && value >> 32) return gp(x, "reserved TSC_AUX bits", value);
    if (reg == &x->efer) {
        if (value & ~(1ull | LME | LMA | NXE)) return unsupported(x, "EFER bits");
        if ((x->cr0 & PG) && ((x->efer ^ value) & LME)) return gp(x, "EFER.LME changed with paging enabled", x->rip);
        value = (value & ~LMA) | (x->efer & LMA);
        invalidate_pages(x);
    } else if (reg == &x->apic.base_msr) {
        if ((value & ~LAPIC_ENABLE) != (LAPIC_BASE | (x->apic_id ? 0 : 1ull << 8)))
            return unsupported(x, "other APIC base, BSP bit or x2APIC mode");
    } else if ((reg == &x->lstar || reg == &x->cstar || reg == &x->sysenter_sp || reg == &x->sysenter_ip ||
        reg == &x->fs_base || reg == &x->gs_base || reg == &x->kernel_gs_base) && !canonical(value)) {
        return gp(x, "noncanonical MSR address", value);
    }
    *reg = value;
    if (reg == &x->apic.base_msr) apic_refresh(&x->apic);
    if (reg == &x->apic.tsc_deadline && apic_timer_mode(&x->apic) == 2)
        apic_schedule(x, value ? value : USIZE_MAX);
    return true;
}

static bool set_control(X86 *x, u32 reg, u64 value) {
    switch (reg) {
    case 2: x->cr2 = value; return true;
    case 0:
        if (!(value & PE)) return unsupported(x, "leaving protected mode");
        if (value & ~(PE | MP | EM | TS | ET | NE | WP | AM | PG)) return unsupported(x, "CR0 control bits");
        if (value & PG) {
            if (!(x->efer & LME)) return unsupported(x, "legacy paging");
            if (!(x->cr4 & PAE)) return gp(x, "long-mode paging without PAE", x->rip);
            x->efer |= LMA;
        } else {
            if (x->mode64) return gp(x, "paging disabled in 64-bit mode", x->rip);
            x->efer &= ~LMA;
        }
        x->cr0 = value | ET;
        invalidate_pages(x);
        return true;
    case 3:
        if (value & ~(PAGE_ADDRESS | 0x18ull)) return unsupported(x, "CR3 control bits");
        x->cr3 = value;
        invalidate_pages(x);
        return true;
    case 4:
        if (value & ~(TSD | DEBUG_EXT | PSE | PAE | PGE | OSFXSR | OSXMMEXCPT | FSGSBASE))
            return unsupported(x, "unimplemented CR4 control bits");
        if ((x->efer & LMA) && !(value & PAE)) return gp(x, "PAE disabled in long mode", x->rip);
        x->cr4 = value;
        invalidate_pages(x);
        return true;
    case 8:
        if (value > 15) return gp(x, "reserved CR8 bits", value);
        x->apic.priority = (u32)value << 4;
        apic_refresh(&x->apic);
        return true;
    default: return unsupported(x, "control register");
    }
}

static bool fsgsbase(Decode *d) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if (!x->mode64 || !(x->cr4 & FSGSBASE) || d->op16 || !m.operand.is_reg || m.group > 3)
        return ud(x, "invalid or disabled FSGSBASE instruction");
    u64 *base = (m.group & 1) ? &x->gs_base : &x->fs_base;
    u32 width = d->rex & 8 ? 8u : 4u;
    if (m.group < 2) write_reg(d, m.operand.reg, width, *base);
    else {
        u64 value = read_reg(d, m.operand.reg, width);
        if (!canonical(value)) return gp(x, "noncanonical FS or GS base", value);
        *base = value;
    }
    return true;
}

static bool bit_op(Decode *d, u8 opcode, u32 size) {
    ModRM m = modrm(d);
    bool immediate = opcode == 0xba;
    u32 kind = immediate ? m.group : 4u + ((opcode >> 3) & 3);
    if (kind < 4) return ud(d->x, "invalid bit operation");
    if (!lock_ok(d, m.operand, kind != 4)) return false;
    u32 bits = 8 * size;
    u64 index = immediate ? take_byte(d) : read_reg(d, m.reg, size), value;
    if (!immediate && !m.operand.is_reg) {
        i64 offset = (i64)signed_value(index, size), width = (i64)bits;
        i64 block = offset / width - (offset < 0 && offset % width != 0);
        m.operand.address += (u64)block * size;
    }
    if (!operand_read_access(d, m.operand, size, kind == 4 ? READ : WRITE, &value)) return false;
    u64 bit = 1ull << (index & (bits - 1));
    if (kind != 4) {
        u64 result = kind == 5 ? value | bit : kind == 6 ? value & ~bit : value ^ bit;
        if (!operand_write(d, m.operand, size, result)) return false;
    }
    d->x->flags = (d->x->flags & ~CF) | ((value & bit) ? CF : 0);
    return true;
}

static bool store_table(Decode *d, ModRM m) {
    X86 *x = d->x;
    if (d->op16 && !x->mode64) return unsupported(x, "16-bit descriptor-table store");
    u64 at = linear(d, m.operand);
    if (at > USIZE_MAX - 2) return gp(x, "descriptor-table operand wraps", at);
    Memory limit, base;
    u32 width = x->mode64 ? 8u : 4u;
    if (!memory(x, at, 2, WRITE, &limit) || !memory(x, at + 2, width, WRITE, &base)) return false;
    if (limit.mmio || base.mmio) return fault(x, "descriptor-table operand points to MMIO", at);
    write_ram(x, limit, 2, m.group ? x->idt_limit : x->gdt_limit);
    write_ram(x, base, width, m.group ? x->idt : x->gdt);
    return true;
}

static bool debug_register(Decode *d, bool write) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING || !privileged(x)) return false;
    if (!m.operand.is_reg) return unsupported(x, "non-register debug operand");
    if (m.reg >= 8) return ud(x, "invalid debug register");
    if ((m.reg == 4 || m.reg == 5) && (x->cr4 & DEBUG_EXT)) return ud(x, "DR4/DR5 disabled by CR4.DE");
    if (x->dr[7] & DR_GD) {
        x->dr[7] &= ~(u64)DR_GD;
        x->dr[6] |= DR_BD;
        return exception(x, DB, 0, "debug register general detect", x->rip);
    }
    u32 reg = m.reg == 4 || m.reg == 5 ? m.reg + 2 : m.reg;
    u32 width = x->mode64 ? 8u : 4u;
    if (!write) {
        set_reg(x, m.operand.reg, width, x->dr[reg]);
        return true;
    }
    u64 value = x->gpr[m.operand.reg] & mask_for(width);
    if (reg >= 6 && value >> 32) return gp(x, "high bits in debug control register", value);
    if (reg == 7) {
        for (u32 i = 0; i < 4; i++)
            if ((value & (3ull << (2 * i))) && ((value >> (16 + 4 * i)) & 3) == 2)
                return unsupported(x, "I/O debug breakpoints");
        value = (value & 0xffff23ffu) | 0x400;
    } else if (reg == 6) value = (value & 0xe00f) | 0xffff0ff0u;
    else if (!canonical(value)) return gp(x, "noncanonical debug address", value);
    x->dr[reg] = value;
    return true;
}

static bool memory_bytes(X86 *x, u64 addr, u8 *bytes, u32 size, bool write) {
    Memory m;
    if (!memory(x, addr, size, write ? WRITE : READ, &m)) return false;
    if (m.mmio) return fault(x, "vector state points to MMIO", addr);
    if (write) {
        ram_written(x, m.p, m.first);
        memcpy(x->ram + m.p, bytes, m.first);
        if (m.first < size) {
            ram_written(x, m.tail, size - m.first);
            memcpy(x->ram + m.tail, bytes + m.first, size - m.first);
        }
    } else {
        memcpy(bytes, x->ram + m.p, m.first);
        if (m.first < size) memcpy(bytes + m.first, x->ram + m.tail, size - m.first);
    }
    return true;
}

static void fpu_reset(X86Fpu *f) { f->control = 0x037f; f->status = 0; f->tags = 0; }

static bool fpu_access(X86 *x, bool sse) {
    if (sse && ((x->cr0 & EM) || !(x->cr4 & OSFXSR))) return ud(x, "SSE disabled");
    return !(x->cr0 & (EM | TS)) || exception(x, NM, 0, "floating point unavailable", x->rip);
}

static bool verify_segment(Decode *d, ModRM m) {
    X86 *x = d->x;
    u64 value;
    if (!operand_read(d, m.operand, 2, &value)) return false;
    u32 selector = (u16)value, offset = selector & 0xfff8, rpl = selector & 3;
    bool ok = false;
    if (!(selector & 4) && offset && offset + 7 <= x->gdt_limit && x->gdt <= USIZE_MAX - offset) {
        u64 desc;
        if (!mem_read(x, x->gdt + offset, 8, READ, &desc)) return false;
        u32 type = (u32)(desc >> 40) & 15, dpl = (u32)(desc >> 45) & 3;
        bool conforming = (type & 12) == 12;
        bool access = conforming || max_size(rpl, x->cpl) <= dpl;
        ok = ((desc >> 44) & 1) && access && (m.group == 4 ?
            (!(type & 8) || (type & 2)) : ((type & 10) == 2));
    }
    x->flags = (x->flags & ~ZF) | (ok ? ZF : 0);
    return true;
}

typedef struct Ext80 { u64 digits; u16 exponent; } Ext80;

static u32 x87_slot(const X86Fpu *f, u32 i) { return ((f->status >> 11) + i) & 7; }

static void x87_top(X86Fpu *f, u32 top) {
    f->status = (u16)((f->status & ~0x3800u) | ((top & 7) << 11));
}

static Ext80 x87_get(const X86Fpu *f, u32 slot) {
    return (Ext80){f->st[slot][0], (u16)f->st[slot][1]};
}

static void x87_set(X86Fpu *f, u32 slot, Ext80 value) {
    f->st[slot][0] = value.digits;
    f->st[slot][1] = value.exponent;
    f->tags |= (u8)(1u << slot);
}

static bool x87_push(X86 *x, Ext80 value) {
    X86Fpu *f = &x->fpu;
    u32 slot = x87_slot(f, 7);
    if (f->tags & (1u << slot)) return unsupported(x, "x87 stack overflow");
    x87_set(f, slot, value);
    x87_top(f, slot);
    f->status &= (u16)~0x200u;
    return true;
}

static void x87_pop(X86Fpu *f) {
    f->tags &= (u8)~(1u << x87_slot(f, 0));
    x87_top(f, x87_slot(f, 1));
}

static Ext80 x87_normalize(u64 digits, i32 bias, bool negative) {
    u32 shift = digits ? (u32)__builtin_clzll(digits) : 0;
    return (Ext80){digits << shift, (u16)((digits ? bias - (i32)shift : 0) | (negative ? 0x8000 : 0))};
}

static Ext80 x87_from_binary(u64 bits, u32 width) {
    u32 precision = width == 8 ? 52 : 23, bias = width == 8 ? 1023 : 127;
    u32 exponent = (u32)(bits >> precision) & (2 * bias + 1);
    u64 fraction = bits & ((1ull << precision) - 1);
    bool negative = (bits >> (width * 8 - 1)) != 0;
    if (exponent == 2 * bias + 1) return (Ext80){
        (1ull << 63) | (fraction << (63 - precision)), (u16)(negative ? 0xffff : 0x7fff)};
    if (exponent) fraction |= 1ull << precision;
    return x87_normalize(fraction, 16383 + (i32)(exponent ? exponent : 1) - (i32)bias + (i32)(63 - precision),
        negative);
}

static unsigned __int128 x87_round(unsigned __int128 n, u32 shift, u16 *status) {
    unsigned __int128 half = (unsigned __int128)1 << (shift - 1);
    unsigned __int128 discarded = n & ((half << 1) - 1);
    unsigned __int128 result = n >> shift;
    bool up = discarded > half || (discarded == half && (result & 1));
    if (discarded) *status |= 32;
    if (up) *status |= 0x200;
    return result + up;
}

static bool x87_default(X86 *x) {
    return (x->fpu.control & 0xf3f) == 0x33f || unsupported(x, "non-default x87 environment");
}

static bool x87_finite(Ext80 v) {
    u32 exponent = v.exponent & 0x7fff;
    return v.digits ? exponent && exponent != 0x7fff && v.digits >> 63 : exponent == 0;
}

static i32 x87_compare(Ext80 a, Ext80 b) {
    if (!a.digits && !b.digits) return 0;
    bool negative = (a.exponent & 0x8000) != 0, b_negative = (b.exponent & 0x8000) != 0;
    if (negative != b_negative) return negative ? -1 : 1;
    i32 order = a.exponent != b.exponent ? (a.exponent < b.exponent ? -1 : 1) :
        a.digits != b.digits ? (a.digits < b.digits ? -1 : 1) : 0;
    return negative ? -order : order;
}

static unsigned __int128 x87_quotient(u64 numerator, u64 denominator, i32 *exponent, u16 *status) {
    unsigned __int128 remainder = numerator, result = 0;
    if (numerator < denominator) { remainder <<= 1; (*exponent)--; }
    for (u32 i = 0; i < 64; i++) {
        bool bit = remainder >= denominator;
        result = (result << 1) | bit;
        if (bit) remainder -= denominator;
        remainder <<= 1;
    }
    bool up = remainder > denominator || (remainder == denominator && (result & 1));
    if (remainder) *status |= 32;
    if (up) *status |= 0x200;
    return result + up;
}

static unsigned __int128 x87_align(u64 digits, u32 shift) {
    unsigned __int128 n = (unsigned __int128)digits << 63;
    if (!shift) return n;
    if (shift >= 128) return n != 0;
    return (n >> shift) | ((n << (128 - shift)) != 0);
}

static bool x87_binary_op(X86 *x, u32 dest, Ext80 b, u32 operation, bool pop) {
    X86Fpu *f = &x->fpu;
    if (!(f->tags & (1u << dest))) return unsupported(x, "x87 empty stack operand");
    if (!x87_default(x)) return false;
    Ext80 a = x87_get(f, dest);
    if (!x87_finite(a) || !x87_finite(b)) return unsupported(x, "non-normal x87 operand");
    u16 status = 0;
    if (operation == 2 || operation == 3) {
        i32 order = x87_compare(a, b);
        f->status = (u16)((f->status & ~0x4700u) | (order < 0 ? 0x100u : !order ? 0x4000u : 0));
    } else {
        if (operation == 5 || operation == 7) { Ext80 save = a; a = b; b = save; }
        if (operation == 4 || operation == 5) b.exponent ^= 0x8000;
        i32 ae = a.exponent & 0x7fff, be = b.exponent & 0x7fff, exponent = 0;
        u16 sign = (a.exponent ^ b.exponent) & 0x8000;
        unsigned __int128 rounded = 0;
        if (operation >= 6) {
            if (!b.digits) return unsupported(x, "x87 division by zero");
            if (a.digits) {
                exponent = ae - be + 16383;
                rounded = x87_quotient(a.digits, b.digits, &exponent, &status);
            }
        } else if (operation == 1) {
            if (a.digits && b.digits) {
                unsigned __int128 product = (unsigned __int128)a.digits * b.digits;
                u32 shift = 63u + (u32)(product >> 127);
                exponent = ae + be - 16383 + (i32)(shift - 63);
                rounded = x87_round(product, shift, &status);
            }
        } else {
            bool a_larger = ae > be || (ae == be && a.digits >= b.digits);
            sign = (a_larger ? a.exponent : b.exponent) & 0x8000;
            exponent = a_larger ? ae : be;
            unsigned __int128 large = x87_align(a_larger ? a.digits : b.digits, 0);
            unsigned __int128 small = x87_align(a_larger ? b.digits : a.digits, (u32)(a_larger ? ae - be : be - ae));
            bool differs = ((a.exponent ^ b.exponent) & 0x8000) != 0;
            unsigned __int128 sum = differs ? large - small : large + small;
            if (sum) {
                u64 high = (u64)(sum >> 64);
                u32 bit = high ? 127u - (u32)__builtin_clzll(high) : 63u - (u32)__builtin_clzll((u64)sum);
                exponent += (i32)bit - 126;
                rounded = bit > 63 ? x87_round(sum, bit - 63, &status) : sum << (63 - bit);
            } else if (differs) sign = 0;
        }
        if (rounded >> 64) { rounded >>= 1; exponent++; }
        if (!rounded) exponent = 0;
        else if (exponent <= 0 || exponent >= 0x7fff) return unsupported(x, "x87 arithmetic exponent out of range");
        x87_set(f, dest, (Ext80){(u64)rounded, (u16)(sign | (u16)exponent)});
        f->status = (u16)((f->status & ~0x200u) | status);
    }
    if (pop) x87_pop(f);
    return true;
}

static bool x87_store_binary(Decode *d, Operand dest, Ext80 value, u32 width) {
    X86 *x = d->x;
    if (!x87_default(x)) return false;
    u32 precision = width == 8 ? 52 : 23;
    i32 bias = width == 8 ? 1023 : 127;
    u64 bits = value.exponent & 0x8000 ? 1ull << (width * 8 - 1) : 0;
    i32 exponent = (i32)(value.exponent & 0x7fff) - 16383;
    u16 status = 0;
    if (value.digits) {
        if (!x87_finite(value)) return unsupported(x, "non-normal x87 store operand");
        if (exponent < -bias - (i32)precision) status = 0x30;
        else {
            bool subnormal = exponent < 1 - bias;
            u32 shift = 63 - precision + (subnormal ? (u32)(1 - bias - exponent) : 0);
            u64 digits = (u64)x87_round(value.digits, shift, &status);
            if (subnormal) {
                bits |= digits;
                if ((status & 32) && digits < (1ull << precision)) status |= 16;
            } else if (exponent > bias || (exponent == bias && digits == (1ull << (precision + 1)))) {
                bits |= (u64)(2 * bias + 1) << precision;
                status |= 0x228;
            } else bits |= ((u64)(exponent + bias - 1) << precision) + digits;
        }
    }
    if (!operand_write(d, dest, width, bits)) return false;
    x->fpu.status = (u16)((x->fpu.status & ~0x200u) | status);
    return true;
}

static bool x87_store_integer(Decode *d, Operand dest, Ext80 value, u32 width, bool truncate) {
    X86 *x = d->x;
    X86Fpu *f = &x->fpu;
    if ((f->control & 0x3f) != 0x3f) return unsupported(x, "unmasked x87 integer conversion exceptions");
    u32 rounding = truncate ? 3u : (f->control >> 10) & 3u;
    u64 limit = 1ull << (width * 8 - 1), result = limit;
    bool negative = (value.exponent & 0x8000) != 0;
    i32 exponent = (i32)(value.exponent & 0x7fff) - 16383;
    u16 status = 1;
    if (x87_finite(value) && exponent < 64) {
        unsigned __int128 magnitude = value.digits;
        status = 0;
        if (magnitude && exponent < 63) {
            u32 shift = exponent < -1 ? 65u : (u32)(63 - exponent);
            if (rounding == 0) magnitude = x87_round(magnitude, shift, &status);
            else {
                unsigned __int128 discarded = magnitude & (((unsigned __int128)1 << shift) - 1);
                magnitude >>= shift;
                if (discarded) {
                    status |= 32;
                    if ((rounding == 1 && negative) || (rounding == 2 && !negative)) { magnitude++; status |= 0x200; }
                }
            }
        }
        if (magnitude > limit || (magnitude == limit && !negative)) status = 1;
        else result = negative ? 0 - (u64)magnitude : (u64)magnitude;
    }
    if (!operand_write(d, dest, width, result)) return false;
    f->status = (u16)((f->status & ~0x200u) | status);
    return true;
}

static bool x87(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING || !fpu_access(x, false)) return false;
    X86Fpu *f = &x->fpu;
    u32 top = x87_slot(f, 0);
    if (m.operand.is_reg) {
        if (op == 0xdb && m.group == 4 && m.operand.reg == 3) { fpu_reset(f); return true; }
        if (op == 0xdb && m.group == 4 && m.operand.reg == 2) { f->status &= 0x7f00; return true; }
        if (op == 0xdf && m.group == 4 && m.operand.reg == 0) {
            set_reg(x, X86_AX, 2, f->status); return true;
        }
        u32 other = x87_slot(f, m.operand.reg & 7);
        if (op == 0xd9 && m.group == 5 && m.operand.reg == 6) return x87_push(x, (Ext80){0});
        if (op == 0xd9 && m.group == 5 && !m.operand.reg) return x87_push(x, (Ext80){1ull << 63, 16383});
        if (op == 0xd8 || ((op == 0xdc || op == 0xde) && m.group != 2 && m.group != 3)) {
            u32 dest = op == 0xd8 ? top : other, source = op == 0xd8 ? other : top;
            if (!(f->tags & (1u << source))) return unsupported(x, "x87 empty stack operand");
            u32 operation = op != 0xd8 && m.group >= 4 ? m.group ^ 1 : m.group;
            return x87_binary_op(x, dest, x87_get(f, source), operation, op == 0xde || (op == 0xd8 && m.group == 3));
        }
        if (op == 0xd9 && m.group == 1) {
            if (!(f->tags & (1u << top)) || !(f->tags & (1u << other))) return unsupported(x, "x87 empty stack operand");
            Ext80 save = x87_get(f, top);
            x87_set(f, top, x87_get(f, other));
            x87_set(f, other, save);
            f->status &= (u16)~0x200u;
            return true;
        }
        if (op == 0xd9 && m.group == 4 && m.operand.reg <= 1) {
            if (!(f->tags & (1u << top))) return unsupported(x, "x87 empty stack operand");
            f->st[top][1] = m.operand.reg ? f->st[top][1] & 0x7fff : f->st[top][1] ^ 0x8000;
            f->status &= (u16)~0x200u;
            return true;
        }
        if ((op == 0xdb || op == 0xdf) && (m.group == 5 || m.group == 6)) {
            if (!(f->tags & (1u << top)) || !(f->tags & (1u << other))) return unsupported(x, "x87 empty stack operand");
            Ext80 a = x87_get(f, top), b = x87_get(f, other);
            if (!x87_finite(a) || !x87_finite(b)) return unsupported(x, "non-normal x87 compare operand");
            i32 order = x87_compare(a, b);
            x->flags = (x->flags & ~(ZF | PF | CF | OF | SF | AF)) | (order < 0 ? CF : !order ? ZF : 0);
            f->status &= (u16)~0x200u;
            if (op == 0xdf) x87_pop(f);
            return true;
        }
        if (op == 0xd9 && m.group == 0) return (f->tags & (1u << other)) ?
            x87_push(x, x87_get(f, other)) : unsupported(x, "x87 empty stack operand");
        if (op == 0xdd && (m.group == 2 || m.group == 3)) {
            if (!(f->tags & (1u << top))) return unsupported(x, "x87 empty stack operand");
            x87_set(f, other, x87_get(f, top));
            if (m.group == 3) x87_pop(f);
            return true;
        }
        return unsupported(x, "x87 register operation");
    }
    if (op == 0xd9 && m.group == 5) {
        u64 value;
        if (!operand_read(d, m.operand, 2, &value)) return false;
        f->control = (u16)value;
        return true;
    }
    if (op == 0xd9 && m.group == 7) return operand_write(d, m.operand, 2, f->control);
    if (op == 0xdd && m.group == 7) return operand_write(d, m.operand, 2, f->status);
    if ((op == 0xdb && m.group == 0) || (op == 0xdf && (m.group == 0 || m.group == 5))) {
        u32 width = op == 0xdb ? 4 : m.group == 5 ? 8 : 2;
        u64 value;
        if (!operand_read(d, m.operand, width, &value)) return false;
        value = sign_extend(value, width);
        bool negative = (value >> 63) != 0;
        return x87_push(x, x87_normalize(negative ? 0 - value : value, 16446, negative));
    }
    if (((op == 0xdb || op == 0xdf) && m.group >= 1 && m.group <= 3) ||
        (op == 0xdd && m.group == 1) || (op == 0xdf && m.group == 7)) {
        u32 width = op == 0xdb ? 4 : op == 0xdd || m.group == 7 ? 8 : 2;
        if (!(f->tags & (1u << top))) return unsupported(x, "x87 empty stack operand");
        if (!x87_store_integer(d, m.operand, x87_get(f, top), width, m.group == 1)) return false;
        if (m.group != 2) x87_pop(f);
        return true;
    }
    if ((op == 0xd9 || op == 0xdd) && m.group == 0) {
        u32 width = op == 0xdd ? 8 : 4;
        u64 value;
        return operand_read(d, m.operand, width, &value) && x87_push(x, x87_from_binary(value, width));
    }
    if ((op == 0xd9 || op == 0xdd) && (m.group == 2 || m.group == 3)) {
        if (!(f->tags & (1u << top))) return unsupported(x, "x87 empty stack operand");
        if (!x87_store_binary(d, m.operand, x87_get(f, top), op == 0xdd ? 8 : 4)) return false;
        if (m.group == 3) x87_pop(f);
        return true;
    }
    if (op == 0xdb && (m.group == 5 || m.group == 7)) {
        u8 bytes[10];
        u64 address = linear(d, m.operand);
        if (m.group == 5) return memory_bytes(x, address, bytes, sizeof bytes, false) &&
            x87_push(x, (Ext80){little_get(bytes, 8), (u16)little_get(bytes + 8, 2)});
        if (!(f->tags & (1u << top))) return unsupported(x, "x87 empty stack operand");
        Ext80 value = x87_get(f, top);
        little_put(bytes, 8, value.digits);
        little_put(bytes + 8, 2, value.exponent);
        if (!memory_bytes(x, address, bytes, sizeof bytes, true)) return false;
        x87_pop(f);
        return true;
    }
    if (op == 0xd8 || op == 0xdc) {
        u32 width = op == 0xd8 ? 4 : 8;
        u64 value;
        return operand_read(d, m.operand, width, &value) &&
            x87_binary_op(x, top, x87_from_binary(value, width), m.group, m.group == 3);
    }
    x->opcode = (u16)((u32)op << 8 | m.group << 3);
    return unsupported(x, "x87 memory operation (opcode and ModRM group)");
}

static bool fx_state(Decode *d, ModRM m) {
    X86 *x = d->x;
    X86Fpu *f = &x->fpu;
    if (!fpu_access(x, false)) return false;
    if (m.group >= 2) {
        if (!fpu_access(x, true)) return false;
        if (m.group == 3) return operand_write(d, m.operand, 4, f->mxcsr);
        u64 value;
        if (!operand_read(d, m.operand, 4, &value)) return false;
        if (value >> 16) return gp(x, "reserved MXCSR bits", value);
        f->mxcsr = (u32)value;
        return true;
    }
    u64 addr = linear(d, m.operand);
    if (addr & 15) return gp(x, "unaligned FXSAVE/FXRSTOR", addr);
    u8 area[464] = {0};
    u32 regs = x->mode64 ? 16 : 8;
    if (m.group == 1) {
        if (!memory_bytes(x, addr, area, sizeof area, false)) return false;
        u32 mxcsr = (u32)little_get(area + 24, 4);
        if ((x->cr4 & OSFXSR) && mxcsr >> 16) return gp(x, "reserved MXCSR bits", mxcsr);
        f->control = (u16)little_get(area, 2);
        f->status = (u16)little_get(area + 2, 2);
        f->tags = area[4];
        for (u32 i = 0; i < 8; i++) memcpy(f->st[x87_slot(f, i)], area + 32 + i * 16, 10);
        if (x->cr4 & OSFXSR) {
            f->mxcsr = mxcsr;
            memcpy(f->xmm, area + 160, regs * 16);
        }
        return true;
    }
    little_put(area, 2, f->control); little_put(area + 2, 2, f->status); area[4] = f->tags;
    for (u32 i = 0; i < 8; i++) memcpy(area + 32 + i * 16, f->st[x87_slot(f, i)], 10);
    if (x->cr4 & OSFXSR) {
        little_put(area + 24, 4, f->mxcsr); little_put(area + 28, 4, 0xffff);
        memcpy(area + 160, f->xmm, regs * 16);
    }
    return memory_bytes(x, addr, area, sizeof area, true);
}

static bool xmm_move_lane(Decode *d, ModRM m, u8 op) {
    X86 *x = d->x;
    u64 *reg = x->fpu.xmm[m.reg];
    u64 *other = x->fpu.xmm[m.operand.reg];
    if (op == 0x10 || op == 0x11) {
        if (d->op16) return unsupported(x, "conflicting scalar XMM prefixes");
        u32 size = d->rep == 0xf2 ? 8 : 4;
        if (!m.operand.is_reg) {
            if (op == 0x11) return operand_write(d, m.operand, size, reg[0]);
            if (!operand_read(d, m.operand, size, reg)) return false;
            reg[1] = 0;
        } else {
            u64 *dest = op == 0x10 ? reg : other;
            u64 src = op == 0x10 ? other[0] : reg[0];
            u64 mask = mask_for(size);
            dest[0] = (dest[0] & ~mask) | (src & mask);
        }
        return true;
    }
    u32 high = (op >> 2) & 1;
    if (m.operand.is_reg) {
        if ((op & 1) || d->op16) return ud(x, "XMM lane move requires memory");
        reg[high] = other[high ^ 1];
        return true;
    }
    return (op & 1) ? operand_write(d, m.operand, 8, reg[high]) : operand_read(d, m.operand, 8, &reg[high]);
}

static bool xmm_op(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING || !fpu_access(x, true)) return false;
    if (((op == 0x10 || op == 0x11) && d->rep) || op == 0x13 || op == 0x17 ||
        ((op == 0x12 || op == 0x16) && !d->rep))
        return xmm_move_lane(d, m, op);
    u64 addr = linear(d, m.operand), value[2];
    if ((op == 0x6f || op == 0x7f) && !d->op16 && d->rep != 0xf3) return unsupported(x, "MMX move");
    if ((op == 0xef || op == 0xdb || op == 0xdf || op == 0xeb || op == 0xe7) && !d->op16)
        return unsupported(x, "MMX logical operation");
    if (op == 0xf0 && (d->rep != 0xf2 || d->op16 || m.operand.is_reg))
        return ud(x, "invalid LDDQU encoding");
    if ((op == 0x12 || op == 0x16) && (d->op16 || (op == 0x16 && d->rep != 0xf3)))
        return ud(x, "invalid SSE3 duplicate move");
    if ((op == 0x2b || op == 0xe7) && m.operand.is_reg) return ud(x, "non-temporal store requires memory");
    if (!m.operand.is_reg && (op == 0x28 || op == 0x29 || op == 0x2b || op == 0xe7 ||
        (op >= 0x54 && op <= 0x57) || op == 0xdb || op == 0xdf || op == 0xeb || op == 0xef ||
        ((op == 0x6f || op == 0x7f) && d->op16)) && (addr & 15)) return gp(x, "unaligned XMM operand", addr);
    u64 *dest = x->fpu.xmm[m.reg];
    if (op == 0x11 || op == 0x29 || op == 0x2b || op == 0x7f || op == 0xe7) {
        if (!m.operand.is_reg) return memory_bytes(x, addr, (u8 *)dest, 16, true);
        memcpy(x->fpu.xmm[m.operand.reg], dest, 16);
        return true;
    }
    if (m.operand.is_reg) memcpy(value, x->fpu.xmm[m.operand.reg], 16);
    else if (op == 0x12 && d->rep == 0xf2) {
        if (!operand_read(d, m.operand, 8, value)) return false;
    } else if (!memory_bytes(x, addr, (u8 *)value, 16, false)) return false;
    if (op == 0x12 || op == 0x16) {
        if (d->rep == 0xf2) dest[0] = dest[1] = value[0];
        else {
            u32 shift = op == 0x16 ? 32 : 0;
            for (u32 i = 0; i < 2; i++) dest[i] = (u32)(value[i] >> shift) * 0x100000001ull;
        }
        return true;
    }
    for (u32 i = 0; i < 2; i++)
        dest[i] = op == 0xef || op == 0x57 ? dest[i] ^ value[i] :
            op == 0xdb || op == 0x54 ? dest[i] & value[i] :
            op == 0xdf || op == 0x55 ? ~dest[i] & value[i] :
            op == 0xeb || op == 0x56 ? dest[i] | value[i] : value[i];
    return true;
}

static bool xmm_aligned_source(Decode *d, Operand operand, u8 source[16]) {
    X86 *x = d->x;
    if (operand.is_reg) {
        memcpy(source, x->fpu.xmm[operand.reg], 16);
        return true;
    }
    u64 address = linear(d, operand);
    if (address & 15) return gp(x, "unaligned XMM operand", address);
    return memory_bytes(x, address, source, 16, false);
}

static bool xmm_unpack(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    bool floating = op == 0x14 || op == 0x15;
    if (!floating && !d->op16) return unsupported(x, "MMX unpack");
    if (!fpu_access(x, true)) return false;
    u32 lane = floating ? (d->op16 ? 8u : 4u) : op >= 0x6c ? 8 : 1u << (op & 3);
    u32 half = op == 0x15 || op == 0x6d || (op >= 0x68 && op <= 0x6a) ? 8 : 0;
    u8 *dest = (u8 *)x->fpu.xmm[m.reg], source[16], result[16];
    if (!xmm_aligned_source(d, m.operand, source)) return false;
    for (u32 i = 0; i < 8; i += lane) {
        memcpy(result + 2 * i, dest + half + i, lane);
        memcpy(result + 2 * i + lane, source + half + i, lane);
    }
    memcpy(dest, result, sizeof result);
    return true;
}

static bool xmm_shuffle(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    u8 control = take_byte(d);
    if (x->stop != X86_RUNNING) return false;
    if (op == 0x70 && ((!d->op16 && !d->rep) || (d->op16 && d->rep)))
        return unsupported(x, "MMX shuffle or conflicting XMM prefixes");
    if (!fpu_access(x, true)) return false;
    u8 *dest = (u8 *)x->fpu.xmm[m.reg], source[16], result[16];
    if (!xmm_aligned_source(d, m.operand, source)) return false;
    if (op == 0x70 && d->rep) {
        u32 half = d->rep == 0xf3 ? 8 : 0;
        memcpy(result, source, sizeof result);
        for (u32 i = 0; i < 4; i++, control >>= 2)
            memcpy(result + half + 2 * i, source + half + 2 * (control & 3), 2);
    } else if (op == 0xc6 && d->op16) {
        memcpy(result, dest + 8 * (control & 1), 8);
        memcpy(result + 8, source + 8 * ((control >> 1) & 1), 8);
    } else {
        for (u32 i = 0; i < 4; i++, control >>= 2) {
            const u8 *from = op == 0xc6 && i < 2 ? dest : source;
            memcpy(result + 4 * i, from + 4 * (control & 3), 4);
        }
    }
    memcpy(dest, result, sizeof result);
    return true;
}

static bool xmm_shift(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    u32 count = take_byte(d);
    if (x->stop != X86_RUNNING) return false;
    if (!d->op16) return unsupported(x, "MMX shift");
    if (!m.operand.is_reg) return ud(x, "immediate XMM shift requires register");
    if (!fpu_access(x, true)) return false;
    u8 *dest = (u8 *)x->fpu.xmm[m.operand.reg];
    if (op == 0x73 && (m.group == 3 || m.group == 7)) {
        if (count >= 16) memset(dest, 0, 16);
        else if (m.group == 3) {
            memmove(dest, dest + count, 16 - count);
            memset(dest + 16 - count, 0, count);
        } else {
            memmove(dest + count, dest, 16 - count);
            memset(dest, 0, count);
        }
        return true;
    }
    if (m.group != 2 && m.group != 6 && (m.group != 4 || op == 0x73))
        return ud(x, "invalid immediate XMM shift");
    u32 lane = 2u << (op - 0x71), bits = lane * 8;
    for (u32 i = 0; i < 16; i += lane) {
        u64 value = little_get(dest + i, lane);
        if (m.group == 4) value = (u64)(signed_value(value, lane) >> min_size(count, bits - 1));
        else if (count >= bits) value = 0;
        else value = m.group == 2 ? value >> count : value << count;
        little_put(dest + i, lane, value);
    }
    return true;
}

static bool xmm_packed_integer(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if (!d->op16) return unsupported(x, "MMX arithmetic or comparison");
    if (!fpu_access(x, true)) return false;
    u8 *dest = (u8 *)x->fpu.xmm[m.reg], source[16];
    if (!xmm_aligned_source(d, m.operand, source)) return false;
    bool compare = op <= 0x76;
    u32 lane = compare ? 1u << ((op & 15) - 4) : op == 0xd4 || op == 0xfb ? 8 : 1u << (op & 3);
    for (u32 i = 0; i < 16; i += lane) {
        u64 a = little_get(dest + i, lane), b = little_get(source + i, lane);
        u64 sign = 1ull << (lane * 8 - 1);
        u64 value = compare ? ((op >= 0x74 ? a == b : (a ^ sign) > (b ^ sign)) ? USIZE_MAX : 0) :
            op == 0xd4 || op >= 0xfc ? a + b : a - b;
        little_put(dest + i, lane, value);
    }
    return true;
}

static bool xmm_move_mask(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if (!d->op16 && op == 0xd7) return unsupported(x, "MMX mask");
    if (!m.operand.is_reg) return ud(x, "XMM mask requires register");
    if (!fpu_access(x, true)) return false;
    const u8 *source = (const u8 *)x->fpu.xmm[m.operand.reg];
    u32 mask = 0;
    u32 width = op == 0xd7 ? 1 : d->op16 ? 8 : 4;
    for (u32 i = 0; i < 16 / width; i++) mask |= (u32)(source[(i + 1) * width - 1] >> 7) << i;
    set_reg(x, m.reg, 4, mask);
    return true;
}

static bool fp_round_up(u64 kept, u64 rest, u64 half, bool negative, u32 rounding) {
    return rounding == 0 ? rest > half || (rest == half && (kept & 1)) :
        rest && ((rounding == 1 && negative) || (rounding == 2 && !negative));
}

static u64 scalar_from_integer(u64 value, u32 width, u32 fraction, u32 rounding, u32 *status) {
    u64 sign = value >> (width * 8 - 1);
    u64 magnitude = sign ? (0 - value) & mask_for(width) : value;
    if (!magnitude) return 0;
    u32 exponent = 63u - (u32)__builtin_clzll(magnitude);
    u64 digits;
    if (exponent <= fraction) digits = magnitude << (fraction - exponent);
    else {
        u32 shift = exponent - fraction;
        u64 discarded = magnitude & ((1ull << shift) - 1), half = 1ull << (shift - 1);
        digits = magnitude >> shift;
        if (discarded) *status |= 32;
        digits += fp_round_up(digits, discarded, half, sign != 0, rounding);
    }
    u32 bias = fraction == 52 ? 1023 : 127;
    return (sign << (fraction == 52 ? 63 : 31)) | (((u64)(bias - 1 + exponent) << fraction) + digits);
}

static u64 scalar_to_integer(u64 bits, u32 width, u32 fraction, u32 rounding, u32 *status) {
    u64 sign_bit = 1ull << (fraction == 52 ? 63 : 31), end = 1ull << (width * 8 - 1);
    u64 digits = bits & ((1ull << fraction) - 1);
    i32 bias = fraction == 52 ? 1023 : 127;
    i32 exponent = (i32)((bits >> fraction) & (u32)(2 * bias + 1)) - bias;
    bool negative = (bits & sign_bit) != 0;
    if (exponent < 0) {
        u64 magnitude = bits & (sign_bit - 1), half = (u64)(bias - 1) << fraction;
        if (magnitude) *status |= 32;
        return fp_round_up(0, magnitude, half, negative, rounding) ? (negative ? USIZE_MAX : 1) : 0;
    }
    if (exponent >= 64) { *status |= 1; return end; }
    u64 value = (1ull << fraction) | digits;
    u64 remainder = 0;
    if ((u32)exponent < fraction) {
        u32 shift = fraction - (u32)exponent;
        remainder = value & ((1ull << shift) - 1);
        value >>= shift;
        value += fp_round_up(value, remainder, 1ull << (shift - 1), negative, rounding);
    } else value <<= (u32)exponent - fraction;
    if (value > end || (value == end && !negative)) { *status |= 1; return end; }
    if (remainder) *status |= 32;
    return negative ? 0 - value : value;
}

static u64 fp_sign(bool single) { return 1ull << (single ? 31 : 63); }
static u64 fp_infinity(bool single) { return single ? 0x7f800000u : 0x7ff0000000000000ull; }
static u64 fp_quiet(bool single) { return 1ull << (single ? 22 : 51); }

static u64 fp_daz(u64 bits, bool single, u32 mxcsr, bool denormal_flag, u32 *status) {
    u64 sign = fp_sign(single), magnitude = bits & (sign - 1);
    if (!magnitude || magnitude >= (fp_quiet(single) << 1)) return bits;
    if (mxcsr & 0x40) return bits & sign;
    if (denormal_flag) *status |= 2;
    return bits;
}

static bool fp_commit(X86 *x, u32 status) {
    u32 unmasked = status & ~(x->fpu.mxcsr >> 7) & 63;
    // Invalid and denormal operands precede result exceptions.
    if (unmasked & 3) status &= (unmasked & 1) ? 1u : 3u;
    x->fpu.mxcsr |= status;
    if (!unmasked) return true;
    return exception(x, (x->cr4 & OSXMMEXCPT) ? XM : UD, 0, "unmasked SIMD floating-point exception", x->rip);
}

static i32 fp_order(u64 a, u64 b, bool single) {
    u64 sign = fp_sign(single), aa = a & (sign - 1), bb = b & (sign - 1);
    if (!(aa | bb)) return 0;
    bool negative = (a & sign) != 0, b_negative = (b & sign) != 0;
    if (negative != b_negative) return negative ? -1 : 1;
    return aa == bb ? 0 : ((aa < bb) != negative ? -1 : 1);
}

static u64 scalar_arithmetic(u64 left, u64 right, u8 op, bool single, u32 guest, u32 *status) {
#if defined(__wasm64__)
    (void)left; (void)right; (void)op; (void)single; (void)guest; (void)status;
    die("emu: SSE floating-point arithmetic is not implemented on wasm64");
#else
    u64 sign = fp_sign(single), infinity = fp_infinity(single), quiet = fp_quiet(single);
    u64 a_mag = left & (sign - 1), b_mag = right & (sign - 1);
    bool unary = op == 0x5a || op == 0x51, a_nan = !unary && a_mag > infinity, b_nan = b_mag > infinity;
    if (a_nan || b_nan) {
        if ((a_nan && !(left & quiet)) || (b_nan && !(right & quiet)) || op == 0x5d || op == 0x5f) *status |= 1;
        if (op == 0x5d || op == 0x5f) return right;
        if (op != 0x5a) return (a_nan ? left : right) | quiet;
    }
    if (!unary) left = fp_daz(left, single, guest, true, status);
    right = fp_daz(right, single, guest, !b_nan, status);
    if (op == 0x5d || op == 0x5f) {
        i32 compare = fp_order(left, right, single);
        return (op == 0x5d ? compare < 0 : compare > 0) ? left : right;
    }
    double a, b;
    float af, bf;
    memcpy(&a, &left, sizeof a);
    memcpy(&b, &right, sizeof b);
    memcpy(&af, &left, sizeof af);
    memcpy(&bf, &right, sizeof bf);
#if defined(__aarch64__)
    u64 fpcr, fpsr, raised, rounding = (guest >> 13) & 3;
    u64 control = ((rounding >> 1) | ((rounding & 1) << 1)) << 22;
    __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr\n\tmsr fpcr, %2\n\tmsr fpsr, xzr"
        : "=&r"(fpcr), "=&r"(fpsr) : "r"(control) : "memory");
#define OP64(arm, x86) __asm__ volatile(arm " %d0, %d0, %d1" : "+w"(a) : "w"(b))
#define OP32(arm, x86) __asm__ volatile(arm " %s0, %s0, %s1" : "+w"(af) : "w"(bf))
#elif defined(__x86_64__)
    u32 mxcsr, standard = 0x1f80 | (guest & 0x6000), raised;
    __asm__ volatile("stmxcsr %0\n\tldmxcsr %1" : "=m"(mxcsr) : "m"(standard) : "memory");
#define OP64(arm, x86) __asm__ volatile(x86 "sd %1, %0" : "+x"(a) : "x"(b))
#define OP32(arm, x86) __asm__ volatile(x86 "ss %1, %0" : "+x"(af) : "x"(bf))
#else
#error Unsupported host architecture for scalar floating-point emulation
#endif
#define SCALAR_OP(arm, x86) do { if (single) OP32(arm, x86); else OP64(arm, x86); } while (0)
    switch (op) {
    case 0x51:
#if defined(__aarch64__)
        if (single) __asm__ volatile("fsqrt %s0, %s1" : "=w"(af) : "w"(bf));
        else __asm__ volatile("fsqrt %d0, %d1" : "=w"(a) : "w"(b));
#else
        if (single) __asm__ volatile("sqrtss %1, %0" : "=x"(af) : "x"(bf));
        else __asm__ volatile("sqrtsd %1, %0" : "=x"(a) : "x"(b));
#endif
        break;
    case 0x5a:
#if defined(__aarch64__)
        if (single) __asm__ volatile("fcvt %d0, %s1" : "=w"(a) : "w"(bf));
        else __asm__ volatile("fcvt %s0, %d1" : "=w"(af) : "w"(b));
#else
        if (single) __asm__ volatile("cvtss2sd %1, %0" : "=x"(a) : "x"(bf));
        else __asm__ volatile("cvtsd2ss %1, %0" : "=x"(af) : "x"(b));
#endif
        break;
    case 0x58: SCALAR_OP("fadd", "add"); break;
    case 0x59: SCALAR_OP("fmul", "mul"); break;
    case 0x5c: SCALAR_OP("fsub", "sub"); break;
    default: SCALAR_OP("fdiv", "div"); break;
    }
#undef SCALAR_OP
#undef OP32
#undef OP64
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, fpsr\n\tmsr fpcr, %1\n\tmsr fpsr, %2"
        : "=&r"(raised) : "r"(fpcr), "r"(fpsr) : "memory");
    *status |= (u32)((raised & 1) | ((raised & 0x1e) << 1) | ((raised & 0x80) >> 6));
#else
    __asm__ volatile("stmxcsr %0\n\tldmxcsr %1" : "=m"(raised) : "m"(mxcsr) : "memory");
    *status |= raised & 63;
#endif
    bool out_single = single != (op == 0x5a);
    u64 result = 0;
    if (out_single) memcpy(&result, &af, sizeof af);
    else memcpy(&result, &a, sizeof a);
    u64 magnitude = result & (fp_sign(out_single) - 1);
    if ((*status & 1) && !b_nan && magnitude > fp_infinity(out_single))
        return fp_sign(out_single) | fp_infinity(out_single) | fp_quiet(out_single);
    if ((guest & 0x8800) == 0x8800 && magnitude && magnitude < (fp_quiet(out_single) << 1)) {
        *status |= 0x30;
        return result & fp_sign(out_single);
    }
    return result;
#endif
}

static bool fp_predicate(u64 a, u64 b, bool single, u32 guest, u8 predicate, u32 *status) {
    u64 magnitude = fp_sign(single) - 1, infinity = fp_infinity(single), quiet = fp_quiet(single);
    bool a_nan = (a & magnitude) > infinity, b_nan = (b & magnitude) > infinity;
    bool unordered = a_nan || b_nan, signaling = predicate == 1 || predicate == 2 || predicate == 5 || predicate == 6;
    if (unordered && (signaling || (a_nan && !(a & quiet)) || (b_nan && !(b & quiet)))) *status |= 1;
    i32 order = 0;
    if (!unordered) {
        a = fp_daz(a, single, guest, true, status);
        b = fp_daz(b, single, guest, true, status);
        order = fp_order(a, b, single);
    }
    switch (predicate) {
    case 0: return !unordered && order == 0;
    case 1: return !unordered && order < 0;
    case 2: return !unordered && order <= 0;
    case 3: return unordered;
    case 4: return unordered || order != 0;
    case 5: return unordered || order >= 0;
    case 6: return unordered || order > 0;
    default: return !unordered;
    }
}

static u64 fp_estimate(u64 bits, bool square_root) {
    u64 sign = bits & 0x80000000u, magnitude = bits & 0x7fffffffu;
    if (magnitude > 0x7f800000) return (u32)bits | 0x00400000u;
    if (magnitude < 0x00800000) return sign | 0x7f800000;
    if (square_root && sign) return 0xffc00000u;
    if (magnitude == 0x7f800000) return sign;
    u32 ignored = 0;
    if (square_root) bits = scalar_arithmetic(0, bits, 0x51, true, 0x1f80, &ignored);
    u64 result = scalar_arithmetic(0x3f800000, bits, 0x5e, true, 0x1f80, &ignored);
    return (result & 0x7fffffffu) < 0x00800000 ? sign : result;
}

static bool xmm_float(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    u8 predicate = op == 0xc2 ? take_byte(d) & 7 : 0;
    if (x->stop != X86_RUNNING) return false;
    bool compare = op == 0x2e || op == 0x2f;
    bool scalar = d->rep && op != 0x7c && op != 0x7d && op != 0xd0 && op != 0x5b;
    bool single = scalar ? d->rep == 0xf3 : !d->op16;
    if ((d->rep && d->op16) || (op == 0x5b && d->rep == 0xf2) ||
        ((op == 0x52 || op == 0x53) && !single) ||
        ((op == 0x2a || op == 0x2c || op == 0x2d) && !scalar))
        return unsupported(x, "unsupported floating-point encoding");
    if (!fpu_access(x, true)) return false;
    X86Fpu *f = &x->fpu;
    u32 guest = f->mxcsr, status = 0, rounding = (guest >> 13) & 3;
    u64 *dest = f->xmm[m.reg], source;
    u32 size = d->rex & 8 ? 8 : 4;
    u32 fraction = single ? 23 : 52;
    if (op == 0x2a) {
        if (!operand_read(d, m.operand, size, &source)) return false;
        u64 converted = scalar_from_integer(source, size, fraction, rounding, &status);
        if (!fp_commit(x, status)) return false;
        dest[0] = single ? (dest[0] & ~0xffffffffull) | converted : converted;
        return true;
    }
    u64 input[2] = {0}, result[2] = {dest[0], dest[1]};
    u32 lane = single ? 4 : 8;
    if (scalar || compare || (op == 0x5a && single)) {
        u32 bytes = !scalar && !compare ? 8 : lane;
        if (m.operand.is_reg) input[0] = f->xmm[m.operand.reg][0];
        else if (!operand_read(d, m.operand, bytes, input)) return false;
    } else if (!xmm_aligned_source(d, m.operand, (u8 *)input)) return false;
    source = input[0];
    if (op == 0x2c || op == 0x2d) {
        source = fp_daz(source, single, guest, false, &status);
        u64 value = scalar_to_integer(source, size, fraction, op == 0x2c ? 3 : rounding, &status);
        if (!fp_commit(x, status)) return false;
        set_reg(x, m.reg, size, value);
        return true;
    }
    if (compare) {
        u64 sign = 1ull << (single ? 31 : 63);
        u64 a = dest[0], aa = a & (sign - 1), bb = source & (sign - 1), infinity = single ? 0x7f800000u : 0x7ff0000000000000ull;
        bool a_nan = aa > infinity, b_nan = bb > infinity;
        u64 flags = 0;
        if (a_nan || b_nan) {
            u64 quiet = 1ull << (fraction - 1);
            if (op == 0x2f || (a_nan && !(aa & quiet)) || (b_nan && !(bb & quiet))) status |= 1;
            flags = ZF | PF | CF;
        } else {
            a = fp_daz(a, single, guest, true, &status);
            source = fp_daz(source, single, guest, true, &status);
            i32 order = fp_order(a, source, single);
            flags = order < 0 ? CF : !order ? ZF : 0;
        }
        if (!fp_commit(x, status)) return false;
        x->flags = (x->flags & ~(OF | SF | AF | ZF | PF | CF)) | flags;
        return true;
    }
    u8 *out = (u8 *)result;
    u32 lanes = scalar ? 1 : op == 0x5a ? 2 : 16 / lane;
    u32 out_lane = op == 0x5a ? 12 - lane : lane;
    if (op == 0x5b) { lane = out_lane = 4; lanes = 4; }
    if (!scalar && op == 0x5a && !single) result[1] = 0;
    for (u32 i = 0; i < lanes; i++) {
        u64 a = little_get((u8 *)dest + i * lane, lane), b = little_get((u8 *)input + i * lane, lane), r;
        u32 raised = 0;
        u8 operation = op;
        if (op == 0x7c || op == 0x7d) {
            const u8 *vec = i < lanes / 2 ? (u8 *)dest : (u8 *)input;
            u32 j = 2 * (i % (lanes / 2)) * lane;
            a = little_get(vec + j, lane); b = little_get(vec + j + lane, lane);
            operation = op == 0x7c ? 0x58 : 0x5c;
        } else if (op == 0xd0) operation = i & 1 ? 0x58 : 0x5c;
        if (op == 0xc2) r = fp_predicate(a, b, single, guest, predicate, &raised) ? USIZE_MAX : 0;
        else if (op == 0x52 || op == 0x53) r = fp_estimate(b, op == 0x52);
        else if (op == 0x5b) {
            if (d->op16 || d->rep)
                r = scalar_to_integer(fp_daz(b, true, guest, false, &raised), 4, 23, d->rep ? 3 : rounding, &raised);
            else r = scalar_from_integer(b, 4, 23, rounding, &raised);
        } else r = scalar_arithmetic(a, b, operation, single, guest, &raised);
        status |= raised;
        little_put(out + i * out_lane, out_lane, r);
    }
    if (!fp_commit(x, status)) return false;
    memcpy(dest, result, sizeof result);
    return true;
}

static bool xmm_convert_dwords(Decode *d) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if ((!d->rep && !d->op16) || (d->rep && d->op16)) return ud(x, "invalid packed conversion prefix");
    if (!fpu_access(x, true)) return false;
    u64 result[2] = {0}, input[2] = {0};
    u32 guest = x->fpu.mxcsr, status = 0;
    if (d->rep == 0xf3) {
        if (m.operand.is_reg) input[0] = x->fpu.xmm[m.operand.reg][0];
        else if (!operand_read(d, m.operand, 8, input)) return false;
        for (u32 i = 0; i < 2; i++)
            result[i] = scalar_from_integer((u32)(input[0] >> (i * 32)), 4, 52, 0, &status);
    } else {
        if (!xmm_aligned_source(d, m.operand, (u8 *)input)) return false;
        u32 rounding = d->rep == 0xf2 ? (guest >> 13) & 3 : 3;
        for (u32 i = 0; i < 2; i++) {
            u64 bits = fp_daz(input[i], false, guest, false, &status);
            u32 value = (u32)scalar_to_integer(bits, 4, 52, rounding, &status);
            result[0] |= (u64)value << (i * 32);
        }
    }
    if (!fp_commit(x, status)) return false;
    memcpy(x->fpu.xmm[m.reg], result, sizeof result);
    return true;
}

static bool xmm_move_integer(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if ((!d->op16 && d->rep != 0xf3) || (d->op16 && d->rep))
        return unsupported(x, "MMX or unsupported XMM integer move");
    if (!fpu_access(x, true)) return false;
    u64 *reg = x->fpu.xmm[m.reg];
    u32 size = d->rex & 8 ? 8 : 4;
    u64 value;
    if (op == 0x6e || d->rep == 0xf3) {
        if (d->rep == 0xf3 && m.operand.is_reg) value = x->fpu.xmm[m.operand.reg][0];
        else if (!operand_read(d, m.operand, d->rep ? 8 : size, &value)) return false;
        reg[0] = value;
        reg[1] = 0;
        return true;
    }
    if (op == 0x7e) return operand_write(d, m.operand, size, reg[0]);
    value = reg[0];
    if (!m.operand.is_reg) return operand_write(d, m.operand, 8, value);
    x->fpu.xmm[m.operand.reg][0] = value;
    x->fpu.xmm[m.operand.reg][1] = 0;
    return true;
}

static u64 saturate(i64 value, u32 width, bool signed_result) {
    i64 top = (i64)(mask_for(width) >> (signed_result ? 1 : 0));
    i64 bottom = signed_result ? -top - 1 : 0;
    return (u64)(value > top ? top : value < bottom ? bottom : value);
}

static bool xmm_packed_extra(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    if (x->stop != X86_RUNNING) return false;
    if (!d->op16) return unsupported(x, "MMX packed operation");
    if (!fpu_access(x, true)) return false;
    u8 *dest = (u8 *)x->fpu.xmm[m.reg], input[16], result[16];
    if (!xmm_aligned_source(d, m.operand, input)) return false;
    if (op == 0x63 || op == 0x67 || op == 0x6b) {
        u32 width = op == 0x6b ? 2 : 1, n = 8 / width;
        for (u32 i = 0; i < 2 * n; i++) {
            const u8 *v = i < n ? dest : input;
            u64 a = little_get(v + (i % n) * 2 * width, width * 2);
            little_put(result + i * width, width, saturate((i64)sign_extend(a, width * 2), width, op != 0x67));
        }
    } else if (op == 0xf4 || op == 0xf5 || op == 0xf6) {
        for (u32 i = 0; i < 16; i += op == 0xf5 ? 4 : 8) {
            u64 value = 0;
            if (op == 0xf4) value = little_get(dest + i, 4) * little_get(input + i, 4);
            else if (op == 0xf5) {
                for (u32 j = i; j < i + 4; j += 2)
                    value += sign_extend(little_get(dest + j, 2), 2) * sign_extend(little_get(input + j, 2), 2);
            } else for (u32 j = i; j < i + 8; j++)
                value += dest[j] > input[j] ? (u32)(dest[j] - input[j]) : (u32)(input[j] - dest[j]);
            little_put(result + i, op == 0xf5 ? 4 : 8, value);
        }
    } else if ((op >= 0xd1 && op <= 0xd3) || (op >= 0xe1 && op <= 0xe2) || (op >= 0xf1 && op <= 0xf3)) {
        u32 width = 1u << (op & 3), bits = width * 8;
        u64 count = little_get(input, 8);
        for (u32 i = 0; i < 16; i += width) {
            u64 value = little_get(dest + i, width), r;
            if (op >= 0xe1 && op <= 0xe2) r = (u64)((i64)sign_extend(value, width) >> min_size(count, bits - 1));
            else if (count >= bits) r = 0;
            else r = op < 0xe0 ? value >> count : value << count;
            little_put(result + i, width, r);
        }
    } else {
        u32 width = op == 0xe0 || op == 0xda || op == 0xde ? 1 :
            op == 0xd8 || op == 0xdc || op == 0xe8 || op == 0xec ? 1 : 2;
        for (u32 i = 0; i < 16; i += width) {
            u64 a = little_get(dest + i, width), b = little_get(input + i, width), r;
            i64 as = (i64)sign_extend(a, width), bs = (i64)sign_extend(b, width);
            switch (op) {
            case 0xda: r = min_size(a, b); break;
            case 0xde: r = max_size(a, b); break;
            case 0xea: r = as < bs ? a : b; break;
            case 0xee: r = as > bs ? a : b; break;
            case 0xe0: case 0xe3: r = (a + b + 1) >> 1; break;
            case 0xe4: r = a * b >> 16; break;
            case 0xe5: r = (u64)(as * bs >> 16); break;
            case 0xd8: case 0xd9: r = saturate((i64)a - (i64)b, width, false); break;
            case 0xdc: case 0xdd: r = saturate((i64)(a + b), width, false); break;
            case 0xe8: case 0xe9: r = saturate(as - bs, width, true); break;
            case 0xec: case 0xed: r = saturate(as + bs, width, true); break;
            default: r = a * b; break; // PMULLW.
            }
            little_put(result + i, width, r);
        }
    }
    memcpy(dest, result, sizeof result);
    return true;
}

static bool crc32c(Decode *d, ModRM m, u8 op) {
    u32 size = op == 0xf0 ? 1 : (d->rex & 8) ? 8 : d->op16 ? 2 : 4;
    u64 value;
    if (!operand_read(d, m.operand, size, &value)) return false;
    u32 crc = (u32)d->x->gpr[m.reg];
    for (u32 i = 0; i < size; i++, value >>= 8) {
        crc ^= (u8)value;
        for (u32 bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((0u - (crc & 1)) & 0x82f63b78u);
    }
    set_reg(d->x, m.reg, 4, crc);
    return true;
}

static u64 fp_integral(u64 bits, bool single, u8 imm, u32 guest, u32 *status) {
    u32 fraction = single ? 23 : 52, bias = single ? 127 : 1023;
    u64 sign = fp_sign(single), infinity = fp_infinity(single), quiet = fp_quiet(single);
    bits = fp_daz(bits, single, guest, false, status);
    u64 mag = bits & (sign - 1);
    if (mag >= infinity) {
        if (mag > infinity && !(mag & quiet)) { *status |= 1; return bits | quiet; }
        return bits;
    }
    if (!mag) return bits;
    u32 rounding = imm & 4 ? (guest >> 13) & 3 : imm & 3;
    i32 exp = (i32)(mag >> fraction) - (i32)bias;
    if (exp >= (i32)fraction) return bits;
    bool neg = (bits & sign) != 0;
    if (exp < 0) {
        if (!(imm & 8)) *status |= 32;
        return (bits & sign) | (fp_round_up(0, mag, (u64)(bias - 1) << fraction, neg, rounding) ?
            (u64)bias << fraction : 0);
    }
    u64 unit = 1ull << (fraction - (u32)exp), rest = mag & (unit - 1);
    if (rest && !(imm & 8)) *status |= 32;
    return (bits & ~(unit - 1)) + (fp_round_up(mag / unit, rest, unit / 2, neg, rounding) ? unit : 0);
}

static u32 string_length(u64 reg, u32 size, u32 limit) {
    reg = sign_extend(reg & mask_for(size), size);
    if (reg >> 63) reg = 0 - reg;
    return (u32)min_size(reg, limit);
}

static void xmm_string_compare(Decode *d, const u8 a[16], const u8 b[16], u8 op, u8 imm) {
    X86 *x = d->x;
    u32 width = 1u << (imm & 1), n = 16 / width, al = n, bl = n;
    if (op < 0x62) {
        u32 size = d->rex & 8 ? 8 : 4;
        al = string_length(x->gpr[X86_AX], size, n);
        bl = string_length(x->gpr[X86_DX], size, n);
    } else {
        for (u32 i = 0; i < n; i++) {
            if (al == n && !little_get(a + i * width, width)) al = i;
            if (bl == n && !little_get(b + i * width, width)) bl = i;
        }
    }
    u32 bits = 0, method = (imm >> 2) & 3;
    for (u32 j = 0; j < n; j++) {
        bool match = false;
        u64 bj = little_get(b + j * width, width);
        if (method == 0 || method == 1) {
            if (j < bl) for (u32 i = 0; i + method < al; i += method + 1) {
                u64 ai = little_get(a + i * width, width);
                if (!method) match |= ai == bj;
                else {
                    u64 hi = little_get(a + (i + 1) * width, width);
                    u64 sign = imm & 2 ? 1ull << (width * 8 - 1) : 0;
                    match |= (ai ^ sign) <= (bj ^ sign) && (bj ^ sign) <= (hi ^ sign);
                }
            }
        } else if (method == 2)
            match = j >= al ? j >= bl : j < bl && little_get(a + j * width, width) == bj;
        else {
            match = true;
            for (u32 i = 0; i < al && i + j < n; i++)
                match &= i + j < bl && little_get(a + i * width, width) == little_get(b + (i + j) * width, width);
        }
        if (match) bits |= 1u << j;
    }
    if (imm & 0x10) bits ^= (1u << (imm & 0x20 ? bl : n)) - 1;
    x->flags = (x->flags & ~(OF | SF | AF | ZF | PF | CF)) | (bits ? CF : 0) | (bits & 1 ? OF : 0) |
        (al < n ? SF : 0) | (bl < n ? ZF : 0);
    if (op & 1) {
        u32 index = !bits ? n : imm & 0x40 ? 31u - (u32)__builtin_clz(bits) : (u32)__builtin_ctz(bits);
        set_reg(x, X86_CX, 4, index);
    } else {
        u8 *out = (u8 *)x->fpu.xmm[0];
        memset(out, 0, 16);
        if (imm & 0x40)
            for (u32 i = 0; i < n; i++) little_put(out + i * width, width, bits & (1u << i) ? USIZE_MAX : 0);
        else little_put(out, 2, bits);
    }
}

static bool xmm_insert_extract(Decode *d, ModRM m, u8 op, u8 imm) {
    X86 *x = d->x;
    u8 *vec = (u8 *)x->fpu.xmm[m.reg];
    u32 width = op == 0x14 || op == 0x20 ? 1 : op == 0x15 ? 2 :
        ((op == 0x16 || op == 0x22) && (d->rex & 8)) ? 8 : 4;
    if (op < 0x20) {
        u64 value = little_get(vec + width * (imm & (16 / width - 1)), width);
        if (m.operand.is_reg) set_reg(x, m.operand.reg, width == 8 ? 8 : 4, value);
        else if (!operand_write(d, m.operand, width, value)) return false;
        return true;
    }
    u64 value;
    if (op == 0x21 && m.operand.is_reg)
        value = little_get((u8 *)x->fpu.xmm[m.operand.reg] + 4 * (imm >> 6), 4);
    else if (m.operand.is_reg) value = x->gpr[m.operand.reg] & mask_for(width);
    else if (!operand_read(d, m.operand, width, &value)) return false;
    u32 lane = op == 0x21 ? (imm >> 4) & 3 : imm & (16 / width - 1);
    little_put(vec + width * lane, width, value);
    if (op == 0x21)
        for (u32 i = 0; i < 4; i++) if (imm & (1u << i)) little_put(vec + 4 * i, 4, 0);
    return true;
}

static bool xmm_word_lane(Decode *d, u8 op) {
    X86 *x = d->x;
    ModRM m = modrm(d);
    u32 offset = (take_byte(d) & 7u) * 2;
    if (x->stop != X86_RUNNING) return false;
    if (!d->op16) return unsupported(x, "MMX word lane operation");
    if (!fpu_access(x, true)) return false;
    if (op == 0xc5) {
        if (!m.operand.is_reg) return ud(x, "PEXTRW requires XMM register source");
        u64 value = little_get((u8 *)x->fpu.xmm[m.operand.reg] + offset, 2);
        set_reg(x, m.reg, 4, value);
    } else {
        u64 value;
        if (!operand_read(d, m.operand, 2, &value)) return false;
        little_put((u8 *)x->fpu.xmm[m.reg] + offset, 2, value);
    }
    return true;
}

static bool xmm_map(Decode *d, u8 map) {
    X86 *x = d->x;
    u8 op = take_byte(d);
    x->opcode = (u16)((u32)map << 8 | op);
    ModRM m = modrm(d);
    u8 imm = map == 0x3a ? take_byte(d) : 0;
    if (x->stop != X86_RUNNING) return false;
    if (map == 0x38 && d->rep == 0xf2 && (op == 0xf0 || op == 0xf1)) return crc32c(d, m, op);
    if (map == 0x38 && op == 0xf6 &&
        ((d->op16 && !d->rep) || (!d->op16 && d->rep == 0xf3))) {
        u32 width = d->rex & 8 ? 8u : 4u;
        u64 source, flag = d->rep ? OF : CF;
        if (!operand_read(d, m.operand, width, &source)) return false;
        __uint128_t sum = (__uint128_t)read_reg(d, m.reg, width) + source + ((x->flags & flag) != 0);
        set_reg(x, m.reg, width, (u64)sum);
        x->flags = (x->flags & ~flag) | ((sum >> (width * 8)) ? flag : 0);
        return true;
    }
    bool crypto = !d->rep && (d->op16 ?
        (map == 0x38 ? op >= 0xdb && op <= 0xdf : op == 0x44 || op == 0xdf) :
        (map == 0x38 ? op >= 0xc8 && op <= 0xcd : op == 0xcc));
    if (crypto) {
        if (!fpu_access(x, true)) return false;
        u8 source[16];
        if (!xmm_aligned_source(d, m.operand, source)) return false;
        return x86_crypto_vector(map, op, imm, d->op16, (u8 *)x->fpu.xmm[m.reg],
                                 source, (const u8 *)x->fpu.xmm[0]);
    }
    if (!d->op16 || d->rep) return unsupported(x, "unsupported vector-map prefix");
    if (!fpu_access(x, true)) return false;
    u8 *dest = (u8 *)x->fpu.xmm[m.reg], input[16], result[16] = {0};
    if (map == 0x3a && ((op >= 0x14 && op <= 0x17) || (op >= 0x20 && op <= 0x22)))
        return xmm_insert_extract(d, m, op, imm);
    if (map == 0x38 && ((op >= 0x20 && op <= 0x25) || (op >= 0x30 && op <= 0x35))) {
        static const u8 widths[] = {1, 1, 1, 2, 2, 4}, out_widths[] = {2, 4, 8, 4, 8, 8};
        u32 width = widths[op & 7], out_width = out_widths[op & 7], n = 16 / out_width;
        u64 source;
        if (m.operand.is_reg) source = x->fpu.xmm[m.operand.reg][0];
        else if (!operand_read(d, m.operand, n * width, &source)) return false;
        for (u32 i = 0; i < n; i++, source >>= width * 8) {
            u64 lane = source & mask_for(width);
            little_put(result + i * out_width, out_width, op < 0x30 ? sign_extend(lane, width) : lane);
        }
    } else if (map == 0x3a && op >= 8 && op <= 11) {
        bool single = !(op & 1), scalar = (op & 2) != 0;
        u32 width = single ? 4 : 8, status = 0;
        memcpy(result, dest, 16);
        if (scalar && !m.operand.is_reg) {
            u64 value;
            if (!operand_read(d, m.operand, width, &value)) return false;
            little_put(input, width, value);
        } else if (!xmm_aligned_source(d, m.operand, input)) return false;
        for (u32 i = 0; i < (scalar ? width : 16); i += width)
            little_put(result + i, width, fp_integral(little_get(input + i, width), single, imm, x->fpu.mxcsr, &status));
        if (!fp_commit(x, status)) return false;
    } else {
        if (map == 0x3a && op >= 0x60 && op <= 0x63) {
            if (m.operand.is_reg) memcpy(input, x->fpu.xmm[m.operand.reg], 16);
            else if (!memory_bytes(x, linear(d, m.operand), input, 16, false)) return false;
            xmm_string_compare(d, dest, input, op, imm);
            return true;
        }
        if (!xmm_aligned_source(d, m.operand, input)) return false;
        if (map == 0x3a) {
            if (op == 0x0f) {
                for (u32 i = 0; i < 16; i++) {
                    u32 p = i + imm;
                    result[i] = p < 16 ? input[p] : p < 32 ? dest[p - 16] : 0;
                }
            } else if (op >= 0x0c && op <= 0x0e) {
                u32 width = op == 0x0c ? 4 : op == 0x0d ? 8 : 2;
                for (u32 i = 0; i < 16; i += width)
                    memcpy(result + i, ((imm >> (i / width)) & 1 ? input : dest) + i, width);
            } else if (op == 0x40 || op == 0x41) {
                bool single = op == 0x40;
                u32 width = single ? 4 : 8, n = 16 / width, status = 0, guest = x->fpu.mxcsr;
                u64 products[4] = {0};
                for (u32 i = 0; i < n; i++) if (imm & (0x10u << i)) {
                    u32 raised = 0;
                    products[i] = scalar_arithmetic(little_get(dest + i * width, width),
                        little_get(input + i * width, width), 0x59, single, guest, &raised);
                    status |= raised;
                }
                u32 raised = 0;
                u64 sum = scalar_arithmetic(products[0], products[1], 0x58, single, guest, &raised);
                status |= raised;
                if (single) {
                    raised = 0;
                    u64 tail = scalar_arithmetic(products[2], products[3], 0x58, true, guest, &raised);
                    status |= raised;
                    raised = 0;
                    sum = scalar_arithmetic(sum, tail, 0x58, true, guest, &raised);
                    status |= raised;
                }
                if (!fp_commit(x, status)) return false;
                for (u32 i = 0; i < n; i++) if (imm & (1u << i)) little_put(result + i * width, width, sum);
            } else if (op == 0x42) {
                u32 from = (imm & 3) * 4, base = imm & 4;
                for (u32 i = 0; i < 8; i++) {
                    u32 sum = 0;
                    for (u32 j = 0; j < 4; j++) {
                        u32 a = dest[base + i + j], b = input[from + j];
                        sum += a >= b ? a - b : b - a;
                    }
                    little_put(result + 2 * i, 2, sum);
                }
            } else return unsupported(x, "unimplemented 0F 3A opcode");
        } else if (op == 0x2a) {
            if (m.operand.is_reg) return ud(x, "MOVNTDQA requires memory");
            memcpy(result, input, 16);
        } else if (op == 0x41) {
            u32 index = 0, value = 65536;
            for (u32 i = 0; i < 8; i++) {
                u32 item = (u32)little_get(input + i * 2, 2);
                if (item < value) { value = item; index = i; }
            }
            little_put(result, 2, value);
            little_put(result + 2, 2, index);
        } else if (op == 0x28) {
            for (u32 i = 0; i < 16; i += 8)
                little_put(result + i, 8, sign_extend(little_get(dest + i, 4), 4) * sign_extend(little_get(input + i, 4), 4));
        } else if (op == 0x2b) {
            for (u32 i = 0; i < 8; i++) {
                const u8 *vec = i < 4 ? dest : input;
                little_put(result + i * 2, 2, saturate((i64)sign_extend(little_get(vec + (i & 3) * 4, 4), 4), 2, false));
            }
        } else if (op == 0x10 || op == 0x14 || op == 0x15) {
            u32 width = op == 0x10 ? 1 : op == 0x14 ? 4 : 8;
            const u8 *mask = (const u8 *)x->fpu.xmm[0];
            for (u32 i = 0; i < 16; i += width)
                memcpy(result + i, (mask[i + width - 1] & 128 ? input : dest) + i, width);
        } else if (op == 0x00) {
            for (u32 i = 0; i < 16; i++) result[i] = input[i] & 128 ? 0 : dest[input[i] & 15];
        } else if (op == 0x17) {
            u64 intersection = 0, outside = 0;
            for (u32 i = 0; i < 16; i++) { intersection |= dest[i] & input[i]; outside |= ~dest[i] & input[i]; }
            x->flags = (x->flags & ~(OF | SF | AF | ZF | PF | CF)) |
                (intersection ? 0 : ZF) | (outside ? 0 : CF);
            return true;
        } else if ((op >= 1 && op <= 3) || (op >= 5 && op <= 7)) {
            u32 width = op == 2 || op == 6 ? 4 : 2;
            for (u32 i = 0; i < 16; i += width) {
                const u8 *vec = i < 8 ? dest : input;
                u32 j = 2 * (i & 7);
                u64 a = little_get(vec + j, width), b = little_get(vec + j + width, width);
                u64 r = op >= 5 ? a - b : a + b;
                if (op == 3 || op == 7)
                    r = saturate((i64)sign_extend(a, width) + (op == 3 ? 1 : -1) * (i64)sign_extend(b, width), width, true);
                little_put(result + i, width, r);
            }
        } else if (op == 4) {
            for (u32 i = 0; i < 16; i += 2) {
                i64 n = (i64)dest[i] * (i64)sign_extend(input[i], 1) +
                    (i64)dest[i + 1] * (i64)sign_extend(input[i + 1], 1);
                little_put(result + i, 2, saturate(n, 2, true));
            }
        } else if (op == 0x0b) {
            for (u32 i = 0; i < 16; i += 2) {
                i64 a = (i64)sign_extend(little_get(dest + i, 2), 2);
                i64 b = (i64)sign_extend(little_get(input + i, 2), 2);
                little_put(result + i, 2, (u64)((a * b + 0x4000) >> 15));
            }
        } else if ((op >= 8 && op <= 10) || (op >= 0x1c && op <= 0x1e) || op == 0x29 || op == 0x37 ||
                   (op >= 0x38 && op <= 0x40)) {
            u32 width = op == 0x29 || op == 0x37 ? 8 : op == 0x40 ? 4 :
                op >= 0x38 ? ((op & 3) < 2 ? 1u << (op & 3 ? 2 : 0) : 1u << ((op & 3) - 1)) : 1u << (op & 3);
            for (u32 i = 0; i < 16; i += width) {
                u64 a = little_get(dest + i, width), b = little_get(input + i, width), r;
                i64 as = (i64)sign_extend(a, width), bs = (i64)sign_extend(b, width);
                if (op <= 10) r = bs < 0 ? 0 - a : bs ? a : 0;
                else if (op <= 0x1e) r = bs < 0 ? 0 - b : b;
                else if (op == 0x29 || op == 0x37) r = (op == 0x29 ? a == b : as > bs) ? USIZE_MAX : 0;
                else if (op == 0x40) r = a * b;
                else {
                    bool smaller = (op & 3) < 2 ? as < bs : a < b;
                    r = smaller == (op < 0x3c) ? a : b;
                }
                little_put(result + i, width, r);
            }
        } else return unsupported(x, "unimplemented 0F 38 opcode");
    }
    memcpy(dest, result, 16);
    return true;
}

static bool read_timestamp(X86 *x, bool auxiliary) {
    if (x->cpl && (x->cr4 & TSD)) return gp(x, "timestamp counter disabled in user mode", x->rip);
    set_reg(x, X86_AX, 4, x->ticks);
    set_reg(x, X86_DX, 4, x->ticks >> 32);
    if (auxiliary) set_reg(x, X86_CX, 4, x->tsc_aux);
    return true;
}

static bool bmi2(Decode *d) {
    X86 *x = d->x;
    u8 first = take_byte(d), second = take_byte(d), op = take_byte(d);
    if (x->stop != X86_RUNNING) return false;
    if (x->bootstrap16 || (!x->mode64 && (first & 0xc0) != 0xc0) ||
        d->rex || d->rep || d->op16 || d->lock || (second & 4)) return ud(x, "invalid scalar VEX");
    u32 map = first & 31, pp = second & 3, v = ((u8)~second >> 3) & 15;
    bool rorx = map == 3 && op == 0xf0 && pp == 3 && v == 0;
    if (!rorx && (map != 2 || !((op == 0xf5 && pp != 1) || (op == 0xf6 && pp == 3) ||
                              (op == 0xf7 && pp)))) return ud(x, "unsupported scalar VEX");
    if (x->mode64) d->rex = (u8)(0x40 | (((u8)~first >> 5) & 7) | ((second >> 4) & 8));
    else v &= 7;
    u32 width = d->rex & 8 ? 8u : 4u, bits = width * 8;
    ModRM m = modrm(d);
    u32 count = rorx ? take_byte(d) : (u8)x->gpr[v];
    if (x->stop != X86_RUNNING) return false;
    u64 source, result;
    if (!operand_read(d, m.operand, width, &source)) return false;
    if (rorx) {
        count &= bits - 1;
        result = count ? (source >> count) | (source << (bits - count)) : source;
    } else if (op == 0xf6) {
        __uint128_t product = (__uint128_t)source * read_reg(d, X86_DX, width);
        set_reg(x, v, width, (u64)product);
        result = (u64)(product >> bits);
    } else if (op == 0xf7) {
        count &= bits - 1;
        result = pp == 1 ? source << count : pp == 3 ? source >> count :
                 (u64)((i64)sign_extend(source, width) >> count);
    } else if (!pp) {
        result = count >= bits ? source : source & ((1ull << count) - 1);
        x->flags = (x->flags & ~(OF | SF | ZF | CF)) | (result ? 0 : ZF) |
            ((result >> (bits - 1)) ? SF : 0) | (count >= bits ? CF : 0);
    } else {
        u64 input = read_reg(d, v, width);
        result = 0;
        for (u32 i = 0; source; i++, source &= source - 1) {
            u32 bit = (u32)__builtin_ctzll(source);
            result |= pp == 2 ? ((input >> bit) & 1) << i : ((input >> i) & 1) << bit;
        }
    }
    set_reg(x, m.reg, width, result);
    return true;
}

static bool two_byte(Decode *d, u32 size) {
    X86 *x = d->x;
    u8 op = take_byte(d);
    if (x->stop != X86_RUNNING) return false;
    x->opcode = (u16)(0x0f00 | op);
    if (d->lock && op != 0xb0 && op != 0xb1 && op != 0xc0 && op != 0xc1 && op != 0xc7 &&
        op != 0xab && op != 0xb3 && op != 0xbb && op != 0xba) return ud(x, "LOCK prefix for opcode");
    if (d->rep && op != 0x10 && op != 0x11 && op != 0x12 && op != 0x16 &&
        op != 0x2a && op != 0x2c && op != 0x2d && op != 0x38 && op != 0x51 && op != 0x52 && op != 0x53 &&
        !(op >= 0x58 && op <= 0x5f) && op != 0x70 && op != 0x7c && op != 0x7d &&
        op != 0xc2 && op != 0xd0 && op != 0xe6 && op != 0xf0 &&
        !(d->rep == 0xf3 && (op == 0x1e || op == 0xae || op == 0xb8 || op == 0xbc || op == 0xbd ||
        op == 0x6f || op == 0x7e || op == 0x7f)))
        return unsupported(x, "REP prefix for opcode");
    if (op >= 0x40 && op <= 0x4f) {
        ModRM m = modrm(d);
        u64 value;
        // CMOV reads and can fault even when its condition is false.
        if (!operand_read(d, m.operand, size, &value)) return false;
        if (condition(x, op & 15)) write_reg(d, m.reg, size, value);
        return true;
    }
    if (op >= 0x80 && op <= 0x8f) return relative(d, x->bootstrap16 ? size : 4, condition(x, op & 15));
    if (op >= 0x90 && op <= 0x9f) {
        ModRM m = modrm(d);
        return operand_write(d, m.operand, 1, condition(x, op & 15));
    }
    if (op >= 0xc8 && op <= 0xcf) {
        if (size == 2) return unsupported(x, "16-bit BSWAP");
        u32 reg = (op & 7) + (d->rex & 1 ? 8u : 0u);
        u64 value = x->gpr[reg];
        set_reg(x, reg, size, size == 8 ? __builtin_bswap64(value) : __builtin_bswap32((u32)value));
        return true;
    }
    switch (op) {
    case 0x09: return privileged(x); // WBINVD: guest RAM has no write-back data cache.
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x16: case 0x17: case 0x28: case 0x29: case 0x2b:
    case 0x54: case 0x55: case 0x56: case 0x57: case 0x6f: case 0x7f: case 0xdb: case 0xdf:
    case 0xe7: case 0xeb: case 0xef: case 0xf0:
        return xmm_op(d, op);
    case 0x38: case 0x3a: return xmm_map(d, op);
    case 0x14: case 0x15: case 0x60: case 0x61: case 0x62: case 0x68: case 0x69: case 0x6a: case 0x6c: case 0x6d:
        return xmm_unpack(d, op);
    case 0x70: case 0xc6: return xmm_shuffle(d, op);
    case 0x71: case 0x72: case 0x73: return xmm_shift(d, op);
    case 0x64: case 0x65: case 0x66: case 0x74: case 0x75: case 0x76:
    case 0xd4: case 0xf8: case 0xf9: case 0xfa: case 0xfb: case 0xfc: case 0xfd: case 0xfe:
        return xmm_packed_integer(d, op);
    case 0x50: case 0xd7: return xmm_move_mask(d, op);
    case 0x2a: case 0x2c: case 0x2d: case 0x2e: case 0x2f: case 0x51: case 0x52: case 0x53:
    case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
    case 0xc2: return xmm_float(d, op);
    case 0xe6: return xmm_convert_dwords(d);
    case 0xc4: case 0xc5: return xmm_word_lane(d, op);
    case 0xc3: {
        ModRM m = modrm(d);
        if (m.operand.is_reg || d->op16) return ud(x, "invalid MOVNTI encoding");
        return operand_write(d, m.operand, size, read_reg(d, m.reg, size));
    }
    case 0x7c: case 0x7d: case 0xd0:
        if (!(d->op16 || d->rep == 0xf2)) return ud(x, "invalid SSE3 arithmetic prefix");
        return xmm_float(d, op);
    case 0x63: case 0x67: case 0x6b: case 0xd1: case 0xd2: case 0xd3: case 0xd5:
    case 0xd8: case 0xd9: case 0xda: case 0xdc: case 0xdd: case 0xde: case 0xe0:
    case 0xe1: case 0xe2: case 0xe3: case 0xe4: case 0xe5: case 0xe8: case 0xe9:
    case 0xea: case 0xec: case 0xed: case 0xee: case 0xf1: case 0xf2: case 0xf3: case 0xf4: case 0xf5: case 0xf6:
        return xmm_packed_extra(d, op);
    case 0x6e: case 0x7e: case 0xd6: return xmm_move_integer(d, op);
    case 0xc7: return cmpxchg_pair(d);
    case 0xb8: {
        if (d->rep != 0xf3) return ud(x, "POPCNT requires F3 prefix");
        ModRM m = modrm(d);
        u64 value;
        if (!operand_read(d, m.operand, size, &value)) return false;
        write_reg(d, m.reg, size, (u32)__builtin_popcountll(value));
        x->flags = (x->flags & ~(CF | PF | AF | ZF | SF | OF)) | (value ? 0 : ZF);
        return true;
    }
    case 0x05: return syscall_entry(d);
    case 0x07: return syscall_return(d);
    case 0x00: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (m.group == 4 || m.group == 5) return verify_segment(d, m);
        if (m.group == 2) {
            u64 selector;
            if (!privileged(x) || !operand_read(d, m.operand, 2, &selector)) return false;
            return !(selector & 0xfffc) || unsupported(x, "non-null LDT");
        }
        if (m.group != 3) return unsupported(x, "system instruction 0f 00");
        u64 selector;
        return privileged(x) && operand_read(d, m.operand, 2, &selector) && load_tr(x, (u16)selector);
    }
    case 0x1f: {
        ModRM m = modrm(d);
        return x->stop == X86_RUNNING && (!m.group || unsupported(x, "multi-byte NOP encoding"));
    }
    case 0x1e: {
        u8 form = take_byte(d);
        if (x->stop != X86_RUNNING) return false;
        return (d->rep == 0xf3 && (form == 0xfa || form == 0xfb)) || unsupported(x, "ENDBR encoding");
    }
    case 0x18: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        return (!m.operand.is_reg && m.group <= 3) || unsupported(x, "PREFETCH encoding");
    }
    case 0xa2: return cpuid(x);
    case 0xb0: case 0xb1: case 0xc0: case 0xc1: {
        ModRM m = modrm(d);
        return exchange(d, m, (op & 1) ? size : 1u, op >= 0xc0 ? 0xc1 : 0xb1);
    }
    case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: return bit_op(d, op, size);
    case 0xa4: case 0xa5: case 0xac: case 0xad: {
        ModRM m = modrm(d);
        u32 count = (op & 1) ? (u8)x->gpr[X86_CX] : take_byte(d);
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
    case 0xbc: case 0xbd: {
        ModRM m = modrm(d);
        u64 value;
        if (!operand_read(d, m.operand, size, &value)) return false;
        if (value) {
            u32 bit = op == 0xbc ? (u32)__builtin_ctzll(value) : 63u - (u32)__builtin_clzll(value);
            write_reg(d, m.reg, size, bit);
        }
        x->flags = (x->flags & ~ZF) | (value ? 0 : ZF);
        return true;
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
        if (m.operand.is_reg && m.group == 7 && m.operand.reg == 1 && !d->rex)
            return read_timestamp(x, true);
        if (!m.operand.is_reg && m.group < 2) return store_table(d, m);
        if (!privileged(x)) return false;
        if (m.operand.is_reg && m.group == 7 && m.operand.reg == 0 && !d->rex && x->mode64) {
            u64 base = x->gs_base;
            x->gs_base = x->kernel_gs_base;
            x->kernel_gs_base = base;
            return true;
        }
        if (!m.operand.is_reg && m.group == 7) {
            if (!x->mode64 || canonical(linear(d, m.operand))) invalidate_pages(x);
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
    case 0x21: case 0x23: return debug_register(d, op == 0x23);
    case 0x20: case 0x22: {
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        if (!privileged(x)) return false;
        if (!m.operand.is_reg || (m.reg != 0 && m.reg != 2 && m.reg != 3 && m.reg != 4 && m.reg != 8))
            return unsupported(x, "control register operand");
        u32 width = x->mode64 ? 8u : 4u;
        if (op == 0x22) return set_control(x, m.reg, x->gpr[m.operand.reg] & mask_for(width));
        set_reg(x, m.operand.reg, width, m.reg == 0 ? x->cr0 :
            m.reg == 2 ? x->cr2 : m.reg == 3 ? x->cr3 : m.reg == 4 ? x->cr4 : x->apic.priority >> 4);
        return true;
    }
    case 0x30: case 0x32: return privileged(x) && msr(x, op == 0x30);
    case 0x31: return read_timestamp(x, false);
    case 0xae: {
        if (d->rep) return fsgsbase(d);
        ModRM m = modrm(d);
        if (x->stop != X86_RUNNING) return false;
        // The interpreter issues memory operations in order on its sole CPU.
        if (m.operand.is_reg && m.group >= 5 && !m.operand.reg) return true;
        if (!m.operand.is_reg && m.group <= 3) return fx_state(d, m);
        return unsupported(x, "system instruction 0f ae");
    }
    case 0x0b: return ud(x, "UD2");
    default: return unsupported(x, "two-byte opcode");
    }
}

static u64 ap_stack_base(const X86 *x) { return (u32)x->seg[X86_SS] << 4; }

static bool ap_push(X86 *x, u32 size, u64 value) {
    u16 sp = (u16)(x->gpr[X86_SP] - size);
    if (!mem_write(x, ap_stack_base(x) + sp, size, value)) return false;
    set_reg(x, X86_SP, 2, sp);
    return true;
}

static bool ap_pop(X86 *x, u32 size, u64 *value) {
    u16 sp = (u16)x->gpr[X86_SP];
    if (!mem_read(x, ap_stack_base(x) + sp, size, READ, value)) return false;
    set_reg(x, X86_SP, 2, sp + size);
    return true;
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
        if (d->lock) return ud(d->x, "LOCK on accumulator immediate");
        u32 n = width == 8 ? 4u : width;
        u64 value = sign_extend(take(d, n), n);
        return alu(d, reg_operand(X86_AX), width, kind, value);
    }
    ModRM m = modrm(d);
    if (!lock_ok(d, m.operand, !(encoding & 2) && kind != CMP)) return false;
    if (encoding & 2) {
        u64 value;
        if (!operand_read(d, m.operand, width, &value)) return false;
        return alu(d, reg_operand(m.reg), width, kind, value);
    }
    return alu(d, m.operand, width, kind, read_reg(d, m.reg, width));
}

static bool divide(Decode *d, Operand src, u32 width, bool is_signed) {
    X86 *x = d->x;
    u64 divisor;
    if (!operand_read(d, src, width, &divisor)) return false;
    u32 bits = width * 8;
    u64 mask = mask_for(width), sign = 1ull << (bits - 1), low = x->gpr[X86_AX] & mask;
    u64 high = width == 1 ? (u8)(x->gpr[X86_AX] >> 8) : x->gpr[X86_DX] & mask;
    bool negative = is_signed && (high & sign), negative_divisor = is_signed && (divisor & sign);
    if (negative) {
        low = (0ull - low) & mask;
        high = (~high + (low == 0)) & mask;
    }
    if (negative_divisor) divisor = (0ull - divisor) & mask;
    if (high >= divisor) return exception(x, DE, 0, "divide by zero or quotient overflow", x->rip);
    u64 quotient, remainder;
    if (!high || width < 8) {
        u64 dividend = high ? (high << bits) | low : low;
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
    if (is_signed) {
        bool negative_quotient = negative != negative_divisor;
        if (quotient > sign - !negative_quotient)
            return exception(x, DE, 0, "signed divide quotient overflow", x->rip);
        if (negative_quotient) quotient = (0ull - quotient) & mask;
        if (negative) remainder = (0ull - remainder) & mask;
    }
    if (width == 1) set_reg(x, X86_AX, 2, quotient | remainder << 8);
    else {
        set_reg(x, X86_AX, width, quotient);
        set_reg(x, X86_DX, width, remainder);
    }
    return true;
}

static u32 string_bulk(Decode *d, u32 width, bool copy, u64 src, u64 dst, u64 count) {
    X86 *x = d->x;
    const X86PageMemo *code = &x->code_page;
    u64 page = x->rip & ~PAGE_MASK, offset = x->rip & PAGE_MASK;
    if (!x->mode64 || x->peers || d->addr32 || (x->flags & (DF | TF)) || x->debug_data || x->irq_shadow || count < 2 ||
        (copy && (d->segment == 0x64 || d->segment == 0x65)) ||
        !code->watch_end || code->linear != page || offset + d->length > 4096) return 0;
    count = min_size(count, (4096 - (dst & PAGE_MASK)) / width);
    if (copy) count = min_size(count, (4096 - (src & PAGE_MASK)) / width);
    if (count < 2) return 0;
    u32 bytes = (u32)count * width;
    u64 to = cached_ram(x, dst, bytes, true);
    // Each scalar iteration can change the next iteration's translation or instruction bytes.
    if (to == USIZE_MAX || (to < x->watch_high && to + bytes > x->watch_low)) return 0;
    u64 instruction = code->physical + offset;
    if (to < instruction + d->length && to + bytes > instruction) return 0;
    u8 *out = x->ram + to;
    if (copy) {
        u64 from = cached_ram(x, src, bytes, false);
        if (from == USIZE_MAX || (to < from + bytes && from < to + bytes)) return 0;
        memcpy(out, x->ram + from, bytes);
    } else if (width == 1) memset(out, (u8)x->gpr[X86_AX], bytes);
    else {
        u64 value = x->gpr[X86_AX] & mask_for(width);
        for (u32 i = width; i < 8; i *= 2) value |= value << (i * 8);
        u32 i = 0;
        for (; bytes - i >= 8; i += 8) little_put(out + i, 8, value);
        for (; i < bytes; i += width) little_put(out + i, width, value);
    }
    return (u32)count;
}

static bool string_op(Decode *d, u32 width, u8 op, u64 budget) {
    X86 *x = d->x;
    u32 index_size = address_size(d);
    u64 mask = mask_for(index_size);
    u64 count = x->gpr[X86_CX] & mask;
    if (d->rep && !count) return true;
    bool compare = op == 0xa6 || op == 0xae, source = op == 0xa4 || op == 0xa6;
    if (compare && d->rep && !x->in_repeat) x->repeat_flags = x->flags;
    u64 value = x->gpr[X86_AX], other;
    u64 src = x->gpr[X86_SI] & mask, dst = x->gpr[X86_DI] & mask;
    u32 n = 0;
    if (d->rep && !compare && count > 1)
        n = string_bulk(d, width, source, src, dst,
            min_size(count, min_size(budget, x->event_at - x->ticks)));
    if (n) {
        d->extra_steps = n - 1;
#ifdef RT_DIAGNOSTICS
        x->bulk_steps += n;
#endif
    } else {
        if ((source && !mem_read(x, linear(d, (Operand){.address = src}), width, READ, &value)) ||
            (compare && !mem_read(x, dst, width, READ, &other))) {
            if (compare && d->rep) x->flags = x->repeat_flags;
            return false;
        }
        if (compare) (void)alu_result(x, width, CMP, value, other, &x->flags);
        else if (!mem_write(x, dst, width, value)) return false;
        n = 1;
    }
#ifdef RT_DIAGNOSTICS
    if (d->rep && !compare) x->string_steps += n;
#endif
    u64 delta = (u64)width * n;
    if (x->flags & DF) delta = 0 - delta;
    if (source) set_reg(x, X86_SI, index_size, src + delta);
    set_reg(x, X86_DI, index_size, dst + delta);
    if (d->rep) {
        count -= n;
        set_reg(x, X86_CX, index_size, count);
        if (count && (!compare || ((x->flags & ZF) != 0) == (d->rep == 0xf3))) {
            d->next = x->rip;
            d->repeat = true;
        }
    }
    return true;
}

static inline __attribute__((always_inline)) bool execute(Decode *d, u8 op, u64 budget) {
    X86 *x = d->x;
    if (x->stop != X86_RUNNING) return false;
    u32 size = (d->rex & 8) ? 8u : d->op16 != x->bootstrap16 ? 2u : 4u;
    u32 ext = (d->rex & 1) ? 8u : 0u;
    bool binary = op <= 0x3d && (op & 7) <= 5;
    if (d->lock && (d->rep || (!binary && op != 0x0f && op != 0x80 && op != 0x81 && op != 0x83 &&
        op != 0x86 && op != 0x87 && op != 0xf6 && op != 0xf7 && op != 0xfe && op != 0xff)))
        return ud(x, "LOCK prefix for opcode");
    u8 string = op & 0xfe;
    if (string == 0xa4 || string == 0xa6 || string == 0xaa || string == 0xae)
        return string_op(d, (op & 1) ? size : 1u, string, budget);
    if (d->rep && op != 0x90 && op != 0x0f && !(op == 0xc3 && d->rep == 0xf3))
        return unsupported(x, "REP prefix for opcode");
    if (op >= 0xd8 && op <= 0xdf) return x87(d, op);
    if (binary) return binary_alu(d, op, size);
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
        u64 value = take_byte(d);
        if (x->stop != X86_RUNNING) return false;
        write_reg(d, op - 0xb0u + ext, 1, value);
        return true;
    }
    if (op >= 0x50 && op <= 0x57) {
        if (x->bootstrap16) return ap_push(x, size, x->gpr[op - 0x50u]);
        if (d->op16) return unsupported(x, "16-bit push");
        return push(x, x->gpr[op - 0x50u + ext]);
    }
    if (op >= 0x58 && op <= 0x5f) {
        if (x->bootstrap16) {
            u64 value;
            if (!ap_pop(x, size, &value)) return false;
            set_reg(x, op - 0x58u, size, value);
            return true;
        }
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
    case 0xc4: return bmi2(d);
    case 0xcf: return iret(d);
    case 0xcc: case 0xcd: {
        u8 vector = op == 0xcc ? 3 : take_byte(d);
        if (x->stop != X86_RUNNING) return false;
        u64 rip = x->rip;
        x->rip = d->next;
        if (!deliver_event(x, vector, SOFTWARE, 0)) { x->rip = rip; return false; }
        d->next = x->rip;
        d->suppress_debug = true;
        return true;
    }
    case 0xf5: x->flags ^= CF; return true;
    case 0xf8: x->flags &= ~CF; return true;
    case 0xf9: x->flags |= CF; return true;
    case 0xfa: case 0xfb:
        if (!privileged(x)) return false;
        if (op == 0xfa) x->flags &= ~IF;
        else if (!(x->flags & IF)) { x->flags |= IF; x->irq_shadow = 2; }
        return true;
    case 0xfc: x->flags &= ~DF; return true;
    case 0xfd: x->flags |= DF; return true;
    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97: {
        u32 reg = op - 0x90u + ext;
        if (reg) {
            u64 value = read_reg(d, reg, size);
            write_reg(d, reg, size, x->gpr[X86_AX]);
            write_reg(d, X86_AX, size, value);
        }
        return true;
    }
    case 0x98:
        set_reg(x, X86_AX, size, sign_extend(x->gpr[X86_AX] & mask_for(size / 2), size / 2));
        return true;
    case 0x99:
        set_reg(x, X86_DX, size, (x->gpr[X86_AX] >> (size * 8 - 1)) & 1 ? USIZE_MAX : 0);
        return true;
    case 0x9b:
        return (x->cr0 & (MP | TS)) != (MP | TS) || exception(x, NM, 0, "FWAIT unavailable", x->rip);
    case 0x9e:
        x->flags = (x->flags & ~(SF | ZF | AF | PF | CF)) | ((x->gpr[X86_AX] >> 8) & (SF | ZF | AF | PF | CF));
        return true;
    case 0x9f:
        x->gpr[X86_AX] = (x->gpr[X86_AX] & ~0xff00ull) |
            (((x->flags & (SF | ZF | AF | PF | CF)) | 2) << 8);
        return true;
    case 0x9c: case 0x9d: {
        if (x->bootstrap16) {
            if (op == 0x9c) return ap_push(x, size, x->flags & ~(RF | VM));
            u64 flags;
            if (!ap_pop(x, size, &flags)) return false;
            u64 mask = mask_for(size) & (RFLAGS_MASK & ~(RF | VM));
            x->flags = (x->flags & ~mask) | (flags & mask) | 2;
            return true;
        }
        if (d->op16) return unsupported(x, "16-bit PUSHF/POPF");
        if (op == 0x9c) return push(x, x->flags & ~(RF | VM));
        u32 width = x->mode64 ? 8u : 4u;
        u64 flags;
        if (!stack_read(x, width, &flags)) return false;
        if (flags & (IOPL | NT)) return unsupported(x, "POPF flags");
        set_reg(x, X86_SP, width, x->gpr[X86_SP] + width);
        u64 change = RFLAGS_MASK & ~(RF | VM | (x->cpl ? IF : 0));
        x->flags = (x->flags & ~(change | RF)) | (flags & change) | 2;
        return true;
    }
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
        u64 address = take(d, address_size(d));
        if (x->stop != X86_RUNNING) return false;
        address = linear(d, (Operand){.address = address});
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
    case 0x63: {
        if (!x->mode64) return unsupported(x, "ARPL");
        ModRM m = modrm(d);
        u32 from = size == 8 ? 4u : size;
        u64 value;
        if (!operand_read(d, m.operand, from, &value)) return false;
        write_reg(d, m.reg, size, sign_extend(value, from));
        return true;
    }
    case 0x68: case 0x6a: {
        if (x->bootstrap16) {
            u32 n = op == 0x68 ? size : 1;
            u64 value = sign_extend(take(d, n), n);
            return x->stop == X86_RUNNING && ap_push(x, size, value);
        }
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
            if (!lock_ok(d, m.operand, m.group <= 1)) return false;
            if (op == 0xff && (m.group == 2 || m.group == 4)) {
                if (d->op16) return unsupported(x, "16-bit indirect branch");
                u64 target, ret = d->next;
                return operand_read(d, m.operand, x->mode64 ? 8u : 4u, &target) &&
                    jump(d, target) && (m.group != 2 || push(x, ret));
            }
            if (op == 0xff && m.group == 6) {
                if (d->op16) return unsupported(x, "16-bit push");
                u64 value;
                return operand_read(d, m.operand, x->mode64 ? 8u : 4u, &value) && push(x, value);
            }
            if (m.group > 1) return unsupported(x, "INC/DEC opcode group");
            return alu(d, m.operand, width, m.group ? DEC : INC, 1);
        }
        if (op == 0xf6 || op == 0xf7) {
            if (!lock_ok(d, m.operand, m.group == 2 || m.group == 3)) return false;
            if (m.group == 2) {
                u64 value;
                return operand_read_access(d, m.operand, width, WRITE, &value) &&
                    operand_write(d, m.operand, width, ~value);
            }
            if (m.group == 3) return alu(d, m.operand, width, NEG, 0);
            if (m.group >= 6) return divide(d, m.operand, width, m.group == 7);
            if (m.group == 4 || m.group == 5) {
                u64 value;
                if (!operand_read(d, m.operand, width, &value)) return false;
                bool is_signed = m.group == 5;
                __int128 signed_product = is_signed ? signed_value(x->gpr[X86_AX], width) * signed_value(value, width) : 0;
                unsigned __int128 product = is_signed ? (unsigned __int128)signed_product :
                    (unsigned __int128)(x->gpr[X86_AX] & mask_for(width)) * value;
                u64 high = (u64)(product >> (8 * width));
                bool overflow = is_signed ? signed_product != signed_value((u64)product, width) : high != 0;
                if (width == 1) set_reg(x, X86_AX, 2, (u64)product);
                else {
                    set_reg(x, X86_AX, width, (u64)product);
                    set_reg(x, X86_DX, width, high);
                }
                x->flags = (x->flags & ~(CF | OF)) | (overflow ? CF | OF : 0);
                return true;
            }
            if (m.group != 0) return unsupported(x, "unary ALU group");
        } else if (op == 0xc6 || op == 0xc7) {
            if (m.group != 0) return unsupported(x, "immediate MOV encoding");
        }
        u32 n = op == 0x83 ? 1u : width == 8 ? 4u : width;
        u64 value = sign_extend(take(d, n), n);
        if (op == 0xc6 || op == 0xc7) return operand_write(d, m.operand, width, value);
        if (!lock_ok(d, m.operand, m.group != CMP && m.group != TEST && op < 0xf6)) return false;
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
        u32 count = op <= 0xc1 ? take_byte(d) : op <= 0xd1 ? 1u : (u8)x->gpr[X86_CX];
        return shift(d, m.operand, (op & 1) ? size : 1u, m.group, count);
    }
    case 0x86: case 0x87: {
        ModRM m = modrm(d);
        return exchange(d, m, (op & 1) ? size : 1u, 0x87);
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
            if (m.operand.is_reg) return ud(x, "LEA needs a memory operand");
            set_reg(x, m.reg, size, effective(d, m.operand));
            return true;
        }
        if (op == 0x8e) {
            if (m.group == X86_CS || m.group > X86_GS) return unsupported(x, "segment destination");
            u64 desc;
            if (!operand_read(d, m.operand, 2, &a)) return false;
            if (x->bootstrap16 && !(x->cr0 & PE)) {
                x->seg[m.group] = (u16)a;
                if (m.group == X86_SS) x->irq_shadow = -2;
                return true;
            }
            if (x->mode64 && a < 4 && (m.group != X86_SS || (!x->cpl && !a))) {
                x->seg[m.group] = (u16)a;
                if (m.group == X86_FS) x->fs_base = 0;
                if (m.group == X86_GS) x->gs_base = 0;
                if (m.group == X86_SS) x->irq_shadow = -2;
                return true;
            }
            if (x->mode64 && m.group >= X86_FS) return unsupported(x, "non-null FS or GS selector");
            if (!descriptor(x, (u16)a, x->cpl, &desc)) return false;
            if ((desc & (0x0aull << 40)) != (0x02ull << 40))
                return fault(x, "segment must be writable data", a);
            if (!x->mode64 && ((desc & 0xff0000ffffff0000ull) ||
                (desc & 0x008f00000000ffffull) != 0x008f00000000ffffull ||
                (m.group == X86_SS && !(desc & (1ull << 54)))))
                return unsupported(x, "non-flat protected-mode data segment");
            x->seg[m.group] = (u16)a;
            if (m.group == X86_SS) x->irq_shadow = -2;
            return true;
        }
        if (!operand_read(d, m.operand, width, &a)) return false;
        write_reg(d, m.reg, width, a);
        return true;
    }
    case 0xc3: {
        if (x->bootstrap16) {
            u64 target;
            if (!ap_pop(x, size, &target)) return false;
            d->next = ((u32)x->seg[X86_CS] << 4) + target;
            return true;
        }
        if (d->op16) return unsupported(x, "16-bit return");
        u32 width = x->mode64 ? 8u : 4u;
        u64 target;
        if (!stack_read(x, width, &target) || !jump(d, target)) return false;
        set_reg(x, X86_SP, width, x->gpr[X86_SP] + width);
        return true;
    }
    case 0xca: case 0xcb: {
        if (!x->mode64 || !(d->rex & 8) || x->cpl) return unsupported(x, "far return outside ring-zero 64-bit mode");
        u64 extra = op == 0xca ? take(d, 2) : 0;
        if (x->stop != X86_RUNNING) return false;
        u64 sp = x->gpr[X86_SP], target, selector, desc;
        if (sp > USIZE_MAX - 15) return gp(x, "far return frame wraps", sp);
        if (!mem_read(x, sp, 8, READ, &target) || !mem_read(x, sp + 8, 8, READ, &selector) ||
            !descriptor(x, (u16)selector, 0, &desc)) return false;
        if (!code64(desc)) return unsupported(x, "far return requires 64-bit code segment");
        if (!jump(d, target)) return false;
        x->seg[X86_CS] = (u16)selector;
        x->gpr[X86_SP] = sp + 16 + extra;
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
    case 0xe3: return relative(d, 1, !read_reg(d, X86_CX, address_size(d)));
    case 0xe8: {
        if (x->bootstrap16) {
            u32 base = (u32)x->seg[X86_CS] << 4;
            u64 start = d->next + size;
            return relative(d, size, true) && ap_push(x, size, start - base);
        }
        u64 start = d->next;
        return relative(d, 4, true) && push(x, start + 4);
    }
    case 0xe9: case 0xeb: return relative(d, op == 0xe9 ? (x->bootstrap16 ? size : 4u) : 1u, true);
    case 0xea: {
        if (x->mode64) return unsupported(x, "far jump encoding");
        u64 target = take(d, size);
        u16 selector = (u16)take(d, 2);
        u64 desc;
        if (x->stop != X86_RUNNING) return false;
        if (x->bootstrap16 && !(x->cr0 & PE)) {
            x->seg[X86_CS] = selector;
            d->next = ((u32)selector << 4) + target;
            return true;
        }
        if (!descriptor(x, selector, 0, &desc)) return false;
        if (x->bootstrap16 && !(x->efer & LMA) && ((desc >> 53) & 3) == 2 && (desc & (8ull << 40)) &&
            !(desc & 0xff0000ffffff0000ull) && (desc & 0x008f00000000ffffull) == 0x008f00000000ffffull) {
            x->bootstrap16 = false;
            x->seg[X86_CS] = selector;
            d->next = target;
            return true;
        }
        if (!(x->efer & LMA) || ((desc >> 53) & 3) != 1 || !(desc & (8ull << 40)))
            return unsupported(x, "far jump other than entry to ring-zero 64-bit code");
        x->mode64 = true;
        x->seg[X86_CS] = selector;
        d->next = target;
        return true;
    }
    case 0xe4: case 0xe5: case 0xe6: case 0xe7:
    case 0xec: case 0xed: case 0xee: case 0xef: {
        u16 port = op < 0xec ? take_byte(d) : (u16)x->gpr[X86_DX];
        if (x->stop != X86_RUNNING || !privileged(x)) return false;
        u32 width = (op & 1) ? (d->op16 ? 2u : 4u) : 1u;
        if (op & 2) {
            X86Io event = x->out ? x->out(x->bus, port, width, (u32)(x->gpr[X86_AX] & mask_for(width))) : X86_IO_MISSING;
            if (event == X86_IO_EXIT) (void)stop(x, X86_EXITED, "guest exit device", port);
            if (event == X86_IO_REACHED) (void)stop(x, X86_REACHED, "serial marker", port);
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
    *x = (X86){.ram = ram, .ram_size = size, .rip = entry, .flags = 2, .cr0 = PE | 16,
               .event_at = USIZE_MAX, .bus_deadline = USIZE_MAX,
               .watch_low = USIZE_MAX,
               .dr = {[6] = 0xffff0ff0u, [7] = 0x400},
               .seg = {0x10, 8, 0x10, 0x10}, .apic = {
                   .base_msr = LAPIC_BASE | LAPIC_ENABLE | (1ull << 8), .spurious = 0xff, .timer_lvt = 1u << 16,
                   .timer_at = USIZE_MAX, .destination = 0xffffffffu,
                   .lvt = {0x10000, 0x10000, 0x10000, 0x10000, 0x10000},
               }};
    fpu_reset(&x->fpu);
    x->fpu.mxcsr = 0x1f80;
}

static u8 decode_head(Decode *d) {
    X86 *x = d->x;
    X86Decoded *entry = 0;
    u64 bytes = 0;
    if (x->mode64 && d->fetch_left >= 8) {
        // Validate against current physical bytes, including writes through aliases and DMA.
        bytes = little_get(x->ram + d->fetch_physical, 8);
        entry = &x->decoded[(d->next ^ (d->next >> 8) ^ (d->next >> 16)) & (X86_DECODED_ENTRIES - 1)];
#ifdef RT_DIAGNOSTICS
        x->decode_lookups++;
#endif
        if (entry->head && entry->bytes == bytes) {
            d->cached = entry;
            d->rex = entry->rex;
            d->segment = entry->segment;
            d->rep = entry->rep;
            d->op16 = (entry->flags & 1) != 0;
            d->addr32 = (entry->flags & 2) != 0;
            d->lock = (entry->flags & 4) != 0;
            d->length = entry->head;
            d->next += entry->head;
            d->fetch_physical += entry->head;
            d->fetch_left -= entry->head;
#ifdef RT_DIAGNOSTICS
            x->decode_hits++;
#endif
            return entry->opcode;
        }
    }
    u8 op;
    for (;;) {
        op = take_byte(d);
        if (x->stop != X86_RUNNING) break;
        if (op == 0x66) { d->op16 = true; d->rex = 0; }
        else if (op == 0x67 && (x->mode64 || x->bootstrap16)) { d->addr32 = true; d->rex = 0; }
        else if (op == 0xf2 || op == 0xf3) { d->rep = op; d->rex = 0; }
        else if (op == 0xf0) { d->lock = true; d->rex = 0; }
        else if (op == 0x2e || ((x->mode64 || x->bootstrap16) && (op == 0x26 || op == 0x36 || op == 0x3e || op == 0x64 || op == 0x65))) {
            d->segment = op; d->rex = 0;
        }
        else if (x->mode64 && op >= 0x40 && op <= 0x4f) d->rex = op;
        else break;
    }
    if (entry && d->length <= 8 && x->stop == X86_RUNNING) {
        *entry = (X86Decoded){.bytes = bytes, .head = (u8)d->length, .opcode = op, .rex = d->rex,
            .segment = d->segment, .rep = d->rep, .flags = (u8)(d->op16 | (d->addr32 << 1) | (d->lock << 2))};
        d->cached = entry;
    }
    return op;
}

#ifdef __APPLE__
static bool register_form(const X86 *x, u8 *rex, u8 *op, u32 *head) {
    const X86PageMemo *code = &x->code_page;
    u32 offset = (u32)(x->rip & PAGE_MASK);
    if (!code->watch_end || code->linear != (x->rip & ~PAGE_MASK) || offset > 4096 - 15) return false;
    const u8 *p = x->ram + code->physical + offset;
    u8 prefix = p[0] >= 0x40 && p[0] <= 0x4f ? p[0] : 0;
    u32 n = 1u + (prefix != 0);
    u8 opcode = p[n - 1], modrm_byte = p[n];
    bool branch = (opcode >= 0x70 && opcode <= 0x7f) || opcode == 0xeb || opcode == 0xe9;
    bool valid = branch || (opcode >= 0xb0 && opcode <= 0xbf) || opcode == 0x90;
    if (opcode <= 0x3d && (opcode & 7) <= 5) valid = (opcode & 7) >= 4 || modrm_byte >= 0xc0;
    if (opcode == 0x80 || opcode == 0x81 || opcode == 0x83 ||
        (opcode >= 0x88 && opcode <= 0x8b) || opcode == 0x84 || opcode == 0x85) valid = modrm_byte >= 0xc0;
    if (opcode == 0xfe || opcode == 0xff) valid = modrm_byte >= 0xc0 && modrm_byte < 0xd0;
    if (!valid) return false;
    if (branch) {
        u32 size = opcode == 0xe9 ? 4u : 1u;
        if (!canonical(x->rip + n + size + sign_extend(little_get(p + n, size), size))) return false;
    }
    *rex = prefix;
    *op = opcode;
    *head = n;
    return true;
}

bool x86_register_candidate(const X86 *x) {
    u8 rex, op;
    u32 head;
    return x->mode64 && x->cpl == 3 && x->stop == X86_RUNNING && !x->wait_sipi &&
        !x->irq_shadow && !x->in_repeat && !(x->flags & (RF | TF)) && !(x->dr[7] & 0xff) &&
        register_form(x, &rex, &op, &head);
}

u32 x86_run_registers(X86 *x, u32 quota) {
    for (u32 count = 0; count < quota; count++) {
        u8 rex, op;
        u32 head;
        if (!register_form(x, &rex, &op, &head)) return count;
        u32 offset = (u32)(x->rip & PAGE_MASK) + head;
        Decode d = {.x = x, .next = x->rip + head, .length = head, .rex = rex,
            .fetch_physical = x->code_page.physical + offset, .fetch_left = 4096 - offset};
        x->opcode = op;
        if (!execute(&d, op, 1)) die("emu: register worker violated its instruction contract");
        x->rip = d.next;
        x->ticks++;
        x->retired++;
    }
    return quota;
}
#endif

X86Stop x86_run(X86 *x, u64 budget, const u64 *until) {
    if (x->stop != X86_RUNNING) return x->stop;
#ifdef RT_DIAGNOSTICS
    if (x->code_page.watch_end) x->warm_slices++;
#endif
    for (;;) {
        if (until && x->rip == *until) return X86_REACHED;
        if (!budget) return X86_LIMIT;
        if (x->ticks >= x->event_at ||
            ((x->irq_pending || x->apic.ready) && x86_irq_ready(x))) return X86_EVENT;
        budget--;
        u32 debug = 0;
        if (__builtin_expect(((x->flags & (RF | TF)) | (x->dr[7] & 0xff)) != 0, 0)) {
            debug = debug_before(x);
            if (debug & DEBUG_STOP) return x->stop;
            if (debug & DEBUG_DELIVERED) {
                x->ticks++;
                continue;
            }
        }
        Decode d = {.x = x, .next = x->rip};
        const X86PageMemo *code = &x->code_page;
        if (code->watch_end && (d.next & ~PAGE_MASK) == code->linear) {
            u32 offset = (u32)(d.next & PAGE_MASK);
            d.fetch_physical = code->physical + offset;
            d.fetch_left = 4096 - offset;
#ifdef RT_DIAGNOSTICS
            x->fetch_hits++;
#endif
        }
        x->opcode = 0;
        u8 op = decode_head(&d);
        if (x->stop == X86_RUNNING) x->opcode = op;
        if (!execute(&d, op, budget + 1)) {
            if (debug & DEBUG_WATCH) x->debug_data = false;
            if (!deliver_exception(x)) return x->stop;
            x->ticks++;
            continue;
        }
        x->rip = x->mode64 ? d.next : (u32)d.next;
        budget -= d.extra_steps;
        x->ticks += 1 + d.extra_steps;
        if (x->irq_shadow) x->irq_shadow += x->irq_shadow < 0 ? 1 : -1;
        x->in_repeat = d.repeat;
        if (!d.repeat) x->retired++;
        if (__builtin_expect(debug != 0, 0) && !debug_after(x, debug, d.suppress_debug)) return x->stop;
        if (x->stop != X86_RUNNING) return x->stop;
    }
}
