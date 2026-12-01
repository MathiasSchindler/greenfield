#include "vm.h"
#include "cpu.h"
#include "pci.h"
#include "cpu_offsets.h"
#include "kernel.h"
#include "kernel_boot.h"
#include "net.h"
#ifdef GREENFIELD_UEFI
#include "acpi.h"
#endif

enum { MULTIBOOT_INFO_LIMIT = LARGE_PAGE, LOW_PAGES = PHYS_LOW_LIMIT / PAGE, CHUNK_PAGES = 4 * PAGE };
#define PHYS_PAGES (PHYS_LIMIT / PAGE)
#define DIRECT_BASE 0xffff800000000000ull
#define PTE_USER (1ull << 2)

extern const u8 __text_start[], __text_end[], __rodata_start[], __rodata_end[];
extern const u8 __data_start[], __data_end[], __bss_start[], __bss_end[];
extern const u8 __image_end[], __images_start[], __load_end[];
extern const u8 __kernel_stack[], __kernel_stack_top[], __trap_stack[], __trap_stack_top[];

static _Alignas(PAGE) u64 kernel_root[512], kernel_pdpt[512], kernel_pd[512];
static _Alignas(PAGE) u64 kernel_pt[PHYS_LOW_LIMIT / LARGE_PAGE][512];
static _Alignas(PAGE) u64 ap_stack_pt[512];
enum { PAGE_UNAVAILABLE, PAGE_FREE, PAGE_USED };
static u8 low_state[LOW_PAGES];
static u8 *high_state[PHYS_PAGES / CHUNK_PAGES];
static usize live_pages, next_free, page_limit = LOW_PAGES;
static usize tracked_pages, high_pages;
static usize permanent_pages, peak_used_pages, quarantined_pages;
static u64 alloc_failures;
typedef struct HighRange { u32 first, end; bool usable; } HighRange;
_Static_assert(PHYS_PAGES <= (u32)-1, "high range page indexes fit in 32 bits");
static HighRange high_ranges[
#ifdef GREENFIELD_UEFI
    UEFI_MEMORY_MAP_CAPACITY / sizeof(UefiMemory)
#else
    128
#endif
];
static usize high_count;
static bool trampoline_usable;
typedef struct FreeRun {
    struct FreeRun *next;
    usize pages;
} FreeRun;
enum { CACHE_PAGES = 16, CACHE_REFILL = 8, HUGE_PAGES = LARGE_PAGE / PAGE };
typedef struct PageCache {
    _Alignas(CACHE_LINE) u64 *pages[CACHE_PAGES];
    bool lock;
    u32 count;
} PageCache;
static PageCache caches[BOOT_MAX_CPUS];
static FreeRun *runs, *recycled;
static bool pool_online, caches_online, pool_lock;

static void acquire(bool *lock) {
    while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE)) cpu_relax();
}

static void release(bool *lock) { __atomic_clear(lock, __ATOMIC_RELEASE); }

static u64 physical(const void *p) {
    usize addr = (usize)p;
    return addr >= DIRECT_BASE ? addr - DIRECT_BASE : addr;
}

static u64 *mapped_page(usize addr) {
    return (u64 *)(addr < PHYS_LOW_LIMIT ? addr : DIRECT_BASE + addr);
}

static u8 state(usize i) {
    if (i < LOW_PAGES) return load_relaxed(&low_state[i]);
    const u8 *p = high_state[i / CHUNK_PAGES];
    return p ? (u8)((load_relaxed(&p[(i % CHUNK_PAGES) / 4]) >> ((i % 4) * 2)) & 3) : PAGE_UNAVAILABLE;
}

static void set_state(usize i, u8 value) {
    if (i < LOW_PAGES) { __atomic_store_n(&low_state[i], value, __ATOMIC_RELAXED); return; }
    u8 *p = &high_state[i / CHUNK_PAGES][(i % CHUNK_PAGES) / 4];
    u32 shift = (u32)((i % 4) * 2);
    u8 old = load_relaxed(p);
    do {
        u8 updated = (u8)((old & ~(3u << shift)) | ((u32)value << shift));
        if (__atomic_compare_exchange_n(p, &old, updated, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    } while (true);
}

static void mark_range(usize start, usize end, bool usable, usize first) {
    usize lo = max_size(first, (start + (usable ? PAGE - 1 : 0)) / PAGE);
    usize hi = (end + (usable ? 0 : PAGE - 1)) / PAGE;
    for (usize i = lo; i < min_size(hi, LOW_PAGES); i++)
        low_state[i] = usable ? PAGE_FREE : PAGE_UNAVAILABLE;
    lo = max_size(lo, LOW_PAGES);
    if (lo < hi) {
        if (high_count) {
            HighRange *last = &high_ranges[high_count - 1];
            if (last->usable == usable) {
                if (last->end == lo) { last->end = (u32)hi; return; }
                if (last->first == hi) { last->first = (u32)lo; return; }
            }
        }
        if (high_count == sizeof high_ranges / sizeof high_ranges[0]) panic("too many high memory ranges");
        high_ranges[high_count++] = (HighRange){(u32)lo, (u32)hi, usable};
    }
}

static u32 boot_u32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

void pages_init(u32 info) {
    if (info < PAGE || info > MULTIBOOT_INFO_LIMIT - 52) panic("invalid Multiboot info address");
    const u8 *boot = (const u8 *)(usize)info;
    u32 flags = boot_u32(boot);
    if (!(flags & (1u << 6))) panic("missing Multiboot memory map");
    if ((flags & (1u << 3)) && boot_u32(boot + 20)) panic("boot modules unsupported");
    usize size = boot_u32(boot + 44), addr = boot_u32(boot + 48);
    if (!size || addr < PAGE || addr >= MULTIBOOT_INFO_LIMIT || size > MULTIBOOT_INFO_LIMIT - addr)
        panic("invalid Multiboot memory map range");
    const u8 *map = (const u8 *)addr;
    const usize first = (usize)__image_end / PAGE;
    next_free = first;

    /* A reserved interval wins over usable RAM, even when entries overlap. */
    for (u32 pass = 0; pass < 2; pass++) {
        for (usize offset = 0; offset < size;) {
            const u8 *entry = map + offset;
            if (size - offset < 24) panic("truncated Multiboot memory map");
            usize len = boot_u32(entry);
            if (len < 20 || len > size - offset - 4) panic("invalid Multiboot map entry");
            offset += 4 + len;
            usize start = boot_u32(entry + 4) | (u64)boot_u32(entry + 8) << 32;
            usize bytes = boot_u32(entry + 12) | (u64)boot_u32(entry + 16) << 32;
            bool usable = boot_u32(entry + 20) == 1;
            if (!bytes || start >= PHYS_LIMIT || usable != (pass == 0)) continue;
            usize end = start + min_size(bytes, PHYS_LIMIT - start);
            if (usable ? start <= MB_AP_TRAMPOLINE && end >= MB_AP_TRAMPOLINE + PAGE
                       : start < MB_AP_TRAMPOLINE + PAGE && end > MB_AP_TRAMPOLINE)
                trampoline_usable = usable;
            mark_range(start, end, usable, first);
        }
    }
}

static void clear_pages(u64 *page, usize count) {
    usize words = count * PAGE / sizeof *page;
    __asm__ volatile("rep stosq" : "+D"(page), "+c"(words) : "a"(0ull) : "memory");
}

static void record_allocation(usize count) {
    usize used = __atomic_add_fetch(&live_pages, count, __ATOMIC_RELAXED) + load_relaxed(&permanent_pages);
    usize peak = load_relaxed(&peak_used_pages);
    while (used > peak && !__atomic_compare_exchange_n(&peak_used_pages, &peak, used, false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static u64 *early_page(void) {
    for (usize i = next_free; i < page_limit; i++) {
        if (i >= LOW_PAGES && !high_state[i / CHUNK_PAGES]) {
            i = (i / CHUNK_PAGES + 1) * CHUNK_PAGES - 1;
            continue;
        }
        if (state(i) != PAGE_FREE) continue;
        set_state(i, PAGE_USED);
        next_free = i + 1;
        return mapped_page(i * PAGE);
    }
    next_free = page_limit;
    return 0;
}

static FreeRun *run_at(usize first, usize pages, FreeRun *next) {
    FreeRun *run = (FreeRun *)mapped_page(first * PAGE);
    *run = (FreeRun){next, pages};
    return run;
}

static u64 *take_run(usize count, usize align, usize limit) {
    for (FreeRun **link = &runs; *link; link = &(*link)->next) {
        FreeRun *run = *link;
        usize first = physical(run) / PAGE, end = first + run->pages;
        usize start = (first + align - 1) & ~(align - 1);
        usize stop = min_size(end, limit);
        if (start >= stop || count > stop - start) continue;
        FreeRun *tail = run->next;
        if (start + count < end) tail = run_at(start + count, end - start - count, tail);
        if (start == first) *link = tail;
        else { run->pages = start - first; run->next = tail; }
        return mapped_page(start * PAGE);
    }
    return 0;
}

static u64 *take_page(void) {
    if (!recycled) return take_run(1, 1, page_limit);
    FreeRun *run = recycled;
    recycled = run->next;
    return (u64 *)run;
}

static void pool_init(void) {
    for (usize end = page_limit; end;) {
        if (state(end - 1) != PAGE_FREE) { end--; continue; }
        usize first = end - 1;
        while (first && state(first - 1) == PAGE_FREE) first--;
        runs = run_at(first, end - first, runs);
        end = first;
    }
    pool_online = true;
}

void vm_enable_page_caches(void) { caches_online = true; }

u64 *page_try_alloc(void) {
    u64 *page = 0;
    if (!pool_online) page = early_page();
    else if (!caches_online) {
        acquire(&pool_lock);
        page = take_page();
        release(&pool_lock);
    } else {
        u32 cpu = current_cpu()->id;
        PageCache *cache = &caches[cpu];
        acquire(&cache->lock);
        if (!cache->count) {
            acquire(&pool_lock);
            while (cache->count < CACHE_REFILL && (page = take_page()))
                cache->pages[cache->count++] = page;
            release(&pool_lock);
        }
        page = cache->count ? cache->pages[--cache->count] : 0;
        release(&cache->lock);
        for (u32 i = 0; !page && i < irq_cpu_count(); i++) if (i != cpu) {
            acquire(&caches[i].lock);
            if (caches[i].count) page = caches[i].pages[--caches[i].count];
            release(&caches[i].lock);
        }
    }
    if (!page) {
        __atomic_add_fetch(&alloc_failures, 1, __ATOMIC_RELAXED);
        return 0;
    }
    set_state(physical(page) / PAGE, PAGE_USED);
    record_allocation(1);
    clear_pages(page, 1);
    return page;
}

static u64 *page_alloc(void) {
    u64 *page = page_try_alloc();
    if (!page) panic("out of physical pages");
    return page;
}

u64 *vm_alloc_dma_pages(usize pages) {
    if (!pages || pages > LOW_PAGES) panic("invalid low-page allocation");
    acquire(&pool_lock);
    u64 *page = take_run(pages, 1, LOW_PAGES);
    release(&pool_lock);
    if (!page) { __atomic_add_fetch(&alloc_failures, 1, __ATOMIC_RELAXED); return 0; }
    usize first = physical(page) / PAGE;
    for (usize j = 0; j < pages; j++) set_state(first + j, PAGE_USED);
    record_allocation(pages);
    clear_pages(page, pages);
    return page;
}

#ifdef GREENFIELD_UEFI
void *vm_reserve_low_pages(usize pages) {
    u64 *page = vm_alloc_dma_pages(pages);
    if (page) {
        __atomic_add_fetch(&permanent_pages, pages, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&live_pages, pages, __ATOMIC_RELAXED);
    }
    return page;
}
#endif

static u64 *huge_page(void) {
    acquire(&pool_lock);
    u64 *page = take_run(HUGE_PAGES, HUGE_PAGES, page_limit);
    release(&pool_lock);
    if (!page) return 0;
    usize first = physical(page) / PAGE;
    for (usize i = 0; i < HUGE_PAGES; i++) set_state(first + i, PAGE_USED);
    record_allocation(HUGE_PAGES);
    clear_pages(page, HUGE_PAGES);
    return page;
}

static void free_huge(u64 *page) {
    usize first = physical(page) / PAGE;
    if (net_range_busy(first * PAGE, LARGE_PAGE)) {
        for (usize i = 0; i < HUGE_PAGES; i++) page_free(mapped_page((first + i) * PAGE));
        return;
    }
    for (usize i = 0; i < HUGE_PAGES; i++) set_state(first + i, PAGE_FREE);
    __atomic_sub_fetch(&live_pages, HUGE_PAGES, __ATOMIC_RELAXED);
    acquire(&pool_lock);
    runs = run_at(first, HUGE_PAGES, runs);
    release(&pool_lock);
}

static void quarantine_page(usize addr) {
    set_state(addr / PAGE, PAGE_UNAVAILABLE);
    __atomic_sub_fetch(&tracked_pages, 1, __ATOMIC_RELAXED);
    if (addr >= 4 * GiB) __atomic_sub_fetch(&high_pages, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&quarantined_pages, 1, __ATOMIC_RELAXED);
}

void vm_release_dma_pages(u64 *page, usize pages, bool stopped) {
    usize addr = (usize)page;
    if (!addr || addr % PAGE || addr >= PHYS_LOW_LIMIT || !pages || pages > (PHYS_LOW_LIMIT - addr) / PAGE)
        panic("invalid DMA page release");
    for (usize i = 0; i < pages; i++)
        if (state(addr / PAGE + i) != PAGE_USED) panic("DMA page is not allocated");
    if (stopped) {
        for (usize i = 0; i < pages; i++) set_state(addr / PAGE + i, PAGE_FREE);
        acquire(&pool_lock);
        runs = run_at(addr / PAGE, pages, runs);
        release(&pool_lock);
    } else {
        for (usize i = 0; i < pages; i++) quarantine_page(addr + i * PAGE);
    }
    __atomic_sub_fetch(&live_pages, pages, __ATOMIC_RELAXED);
}

void page_free(u64 *page) {
    usize addr = physical(page);
    if ((addr % PAGE) || addr >= PHYS_LIMIT || state(addr / PAGE) != PAGE_USED)
        panic("invalid physical page release");
    if (net_range_busy(addr, PAGE)) {
        /* An unconfirmed NIC reset must not put DMA-visible pages back in circulation. */
        quarantine_page(addr);
    } else {
        set_state(addr / PAGE, PAGE_FREE);
        if (!pool_online) next_free = min_size(next_free, addr / PAGE);
        else if (!caches_online) {
            acquire(&pool_lock);
            recycled = run_at(addr / PAGE, 1, recycled);
            release(&pool_lock);
        } else {
            PageCache *cache = &caches[current_cpu()->id];
            acquire(&cache->lock);
            if (cache->count == CACHE_PAGES) {
                acquire(&pool_lock);
                while (cache->count > CACHE_REFILL)
                    recycled = run_at(physical(cache->pages[--cache->count]) / PAGE, 1, recycled);
                release(&pool_lock);
            }
            cache->pages[cache->count++] = page;
            release(&cache->lock);
        }
    }
    __atomic_sub_fetch(&live_pages, 1, __ATOMIC_RELAXED);
}

void check_page_reuse(void) {
    u64 *page = page_alloc();
    for (usize i = 0; i < PAGE / sizeof *page; i++) page[i] = ~(u64)0;
    page_free(page);
    u64 *reused = page_alloc();
    if (reused != page) panic("first free physical page not reused");
    for (usize i = 0; i < PAGE / sizeof *reused; i++)
        if (reused[i]) panic("reused physical page not zeroed");
    page_free(reused);
}

static void switch_root(u64 *root) {
    __asm__ volatile("mov %0, %%cr3" :: "r"(physical(root)) : "memory");
}

void map_kernel(const u8 *start, const u8 *end, u64 flags) {
    for (usize addr = (usize)start; addr < (usize)end; addr += PAGE)
        kernel_pt[addr / LARGE_PAGE][addr / PAGE % 512] = addr | flags | PTE_PRESENT;
}

static u64 *boot_page(void) {
    u64 *page = page_alloc();
    live_pages--;
    permanent_pages++;
    return page;
}

static void map_high_memory(void) {
    usize limit = LOW_PAGES;
    for (usize r = 0; r < high_count; r++) {
        usize end = high_ranges[r].end;
        if (high_ranges[r].usable) limit = max_size(limit, end);
        for (usize i = high_ranges[r].first; i < end;) {
            usize chunk = i / CHUNK_PAGES;
            usize stop = min_size(end, (chunk + 1) * CHUNK_PAGES);
            if (high_ranges[r].usable && !high_state[chunk]) high_state[chunk] = (u8 *)boot_page();
            if (high_state[chunk]) for (; i < stop; i++)
                set_state(i, high_ranges[r].usable ? PAGE_FREE : PAGE_UNAVAILABLE);
            i = stop;
        }
    }
    if (limit == LOW_PAGES) return;
    u64 *pdpt = boot_page();
    kernel_root[256] = physical(pdpt) | PTE_PRESENT | PTE_WRITE | PTE_NX;
    for (usize first = LOW_PAGES; first < limit; first += 512) {
        if (!high_state[first / CHUNK_PAGES]) {
            first = (first / CHUNK_PAGES + 1) * CHUNK_PAGES - 512;
            continue;
        }
        usize last = first + 512, addr = first * PAGE;
        usize page = first;
        while (page < last && state(page) != PAGE_FREE) page++;
        if (page == last) continue;
        usize gb = addr >> 30, slot = (addr / LARGE_PAGE) % 512;
        if (!pdpt[gb]) pdpt[gb] = physical(boot_page()) | PTE_PRESENT | PTE_WRITE;
        u64 *pd = mapped_page(pdpt[gb] & PTE_ADDR);
        while (page < last && state(page) == PAGE_FREE) page++;
        u64 flags = PTE_PRESENT | PTE_WRITE | PTE_NX;
        usize mapped = 0;
        if (page == last && state(first) == PAGE_FREE) {
            pd[slot] = addr | flags | PDE_LARGE;
            mapped = 512;
        } else {
            u64 *pt = boot_page();
            for (usize i = first; i < last; i++) {
                if (state(i) != PAGE_FREE) continue;
                pt[i - first] = i * PAGE | flags;
                mapped++;
            }
            pd[slot] = physical(pt) | PTE_PRESENT | PTE_WRITE;
        }
        tracked_pages += mapped;
        if (addr >= 4 * GiB) high_pages += mapped;
    }
    page_limit = limit;
    switch_root(kernel_root);
}

void paging_init(void) {
    kernel_root[0] = (u64)kernel_pdpt | PTE_WRITE | PTE_PRESENT;
    kernel_pdpt[0] = (u64)kernel_pd | PTE_WRITE | PTE_PRESENT;
    for (usize i = 0; i < PHYS_LOW_LIMIT / LARGE_PAGE; i++)
        kernel_pd[i] = (u64)kernel_pt[i] | PTE_WRITE | PTE_PRESENT;
    map_kernel(__text_start, __text_end, 0);
    map_kernel(__rodata_start, __rodata_end, PTE_NX);
    map_kernel(__data_start, __data_end, PTE_NX | PTE_WRITE);
    map_kernel(__images_start, __load_end, PTE_NX);
    map_kernel(__bss_start, __bss_end, PTE_NX | PTE_WRITE);
    map_kernel(__kernel_stack, __kernel_stack_top, PTE_NX | PTE_WRITE);
    map_kernel(__trap_stack, __trap_stack_top, PTE_NX | PTE_WRITE);
    for (usize base = next_free / 512; base < PHYS_LOW_LIMIT / LARGE_PAGE; base++) {
        usize first = base * 512, end = first + 512;
        usize i = first;
        while (i < end && low_state[i] == PAGE_FREE) i++;
        if (i == end) {
            kernel_pd[base] = first * PAGE | PTE_NX | PTE_WRITE | PTE_PRESENT | PDE_LARGE;
            tracked_pages += 512;
        } else {
            for (i = max_size(first, next_free); i < end; i++) {
                if (low_state[i] != PAGE_FREE) continue;
                kernel_pt[base][i % 512] = i * PAGE | PTE_NX | PTE_WRITE | PTE_PRESENT;
                tracked_pages++;
            }
        }
    }
    switch_root(kernel_root);
    map_high_memory();
    pool_init();
}

bool vm_ap_stack(u32 slot, usize *syscall, usize *trap) {
    enum { PAGES = AP_STACK_SIZE / PAGE, STRIDE = 2 * (PAGES + 1) };
    _Static_assert((BOOT_MAX_CPUS - 1) * STRIDE <= 512, "AP stacks fit in one page table");
    usize first = (usize)slot * STRIDE + 1;
    u64 *pages[2 * PAGES];
    for (usize i = 0; i < 2 * PAGES; i++) {
        pages[i] = page_try_alloc();
        if (!pages[i]) {
            while (i) page_free(pages[--i]);
            return false;
        }
    }
    for (usize i = 0; i < 2 * PAGES; i++)
        ap_stack_pt[first + i + (i >= PAGES)] = physical(pages[i]) | PTE_PRESENT | PTE_WRITE | PTE_NX;
    live_pages -= 2 * PAGES; /* Permanent supervisor stacks, not process allocations. */
    permanent_pages += 2 * PAGES;
    kernel_pd[PHYS_LOW_LIMIT / LARGE_PAGE] = physical(ap_stack_pt) | PTE_PRESENT | PTE_WRITE;
    *syscall = PHYS_LOW_LIMIT + (first + PAGES) * PAGE;
    *trap = *syscall + (PAGES + 1) * PAGE;
    return true;
}

#ifdef GREENFIELD_UEFI
UefiRam uefi_memory_init(const UefiBoot *boot) {
    if (!boot->map || !boot->map_size || boot->map_size > UEFI_MEMORY_MAP_CAPACITY ||
        boot->descriptor_size < sizeof(UefiMemory) ||
        boot->descriptor_size % 8 || boot->map_size % boot->descriptor_size)
        panic("invalid UEFI memory map");
    next_free = LARGE_PAGE / PAGE;
    UefiRam ram = {.first = PHYS_LIMIT};
    const usize high = (4ull << 30) / PAGE;
    for (usize i = 0; i < boot->map_size; i += boot->descriptor_size) {
        const UefiMemory *m = uefi_memory_at(boot, i);
        if (m->type != UEFI_CONVENTIONAL_MEMORY || m->physical % PAGE ||
            m->physical >= PHYS_LIMIT) continue;
        usize first = (usize)m->physical / PAGE;
        usize end = first + min_size((usize)m->pages, PHYS_PAGES - first);
        first = max_size(first, next_free);
        if (first >= end) continue;
        mark_range(first * PAGE, end * PAGE, true, next_free);
        ram.pages += end - first;
        if (end > high) ram.high_pages += end - max_size(first, high);
        ram.first = min_size(ram.first, first * PAGE);
        ram.end = max_size(ram.end, end * PAGE);
    }
    if (!ram.pages) panic("no eligible UEFI conventional memory");
    return ram;
}

#endif

bool vm_all_pages_reclaimed(void) { return !load_relaxed(&live_pages); }
u64 *vm_permanent_page(void) {
    u64 *page = page_try_alloc();
    if (page) {
        __atomic_add_fetch(&permanent_pages, 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&live_pages, 1, __ATOMIC_RELAXED);
    }
    return page;
}

bool vm_mmio_range(usize start, usize size) {
    if (start < PHYS_LOW_LIMIT || !size || start % PAGE || size % PAGE ||
        start > PTE_ADDR || size - PAGE > PTE_ADDR - start) return false;
    for (usize addr = start; addr < min_size(start + size, PHYS_LIMIT); addr += PAGE)
        if (state(addr / PAGE) != PAGE_UNAVAILABLE) return false;
    return true;
}
BootMemInfo vm_memory_info(void) {
    usize tracked = load_relaxed(&tracked_pages);
    usize free = tracked - load_relaxed(&live_pages) - load_relaxed(&permanent_pages);
    return (BootMemInfo){.total_kib = tracked * (PAGE / KiB), .free_kib = free * (PAGE / KiB),
        .high_kib = load_relaxed(&high_pages) * (PAGE / KiB),
        .peak_used_kib = load_relaxed(&peak_used_pages) * (PAGE / KiB),
        .alloc_failures = load_relaxed(&alloc_failures),
        .quarantined_kib = load_relaxed(&quarantined_pages) * (PAGE / KiB)};
}
bool vm_trampoline_usable(void) { return trampoline_usable; }
void vm_set_low_page(usize addr, u64 pte) { kernel_pt[0][addr / PAGE] = pte; }
void vm_set_kernel_slot(usize slot, u64 pte) { kernel_root[slot] = pte; }
void vm_set_kernel_pdpt_slot(usize slot, u64 pte) { kernel_pdpt[slot] = pte; }
usize vm_kernel_root(void) { return (usize)kernel_root; }
void vm_activate_kernel(void) { switch_root(kernel_root); }
void vm_activate(const VmSpace *s) { switch_root(s->root); }

void vm_switch_space(Cpu *cpu, VmSpace *space) {
    VmSpace *old = cpu->active_vm;
    if (old == space) return;
    u32 bit = 1u << cpu->id;
    if (space) __atomic_fetch_or(&space->active_cpus, bit, __ATOMIC_SEQ_CST);
    switch_root(space ? space->root : kernel_root);
    if (old) __atomic_fetch_and(&old->active_cpus, ~bit, __ATOMIC_SEQ_CST);
    cpu->active_vm = space;
}

static void shootdown_space(const VmSpace *space) {
    /* Publish PTE changes before sampling CPUs that may have loaded this root. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    tlb_shootdown(__atomic_load_n(&space->active_cpus, __ATOMIC_ACQUIRE));
}

void *vm_alloc_args(VmSpace *s) {
    _Static_assert(sizeof(BootArgs) <= PAGE, "boot arguments fit on one page");
    s->args = page_try_alloc();
    if (s->args) {
        s->pt[(USER_ARGS - USER_IMAGE) / PAGE] = physical(s->args) | PTE_PRESENT | PTE_USER | PTE_NX;
        s->user_pages++;
    }
    return s->args;
}

i64 vm_load(VmSpace *s, const u8 *image, const u8 *end, usize *entry) {
    ElfProgram program;
    if (!elf_decode(image, (usize)end - (usize)image, &program)) return BOOT_INVALID;
    if (!(s->root = page_try_alloc()) || !(s->pdpt = page_try_alloc()) ||
        !(s->pd = page_try_alloc()) || !(s->pt = page_try_alloc())) goto exhausted;

    u64 branch = PTE_WRITE | PTE_USER | PTE_PRESENT;
    s->root[0] = physical(s->pdpt) | branch;
    s->root[256] = kernel_root[256];
#ifdef GREENFIELD_UEFI
    s->root[1] = kernel_root[1];
#endif
    s->root[PCI_ECAM_SLOT] = kernel_root[PCI_ECAM_SLOT];
    s->root[PCI_MMIO_SLOT] = kernel_root[PCI_MMIO_SLOT];
#if defined(GREENFIELD_UEFI) || defined(EMU_RTL8153_NET)
    s->root[2] = kernel_root[2];
#endif
    s->pdpt[0] = kernel_pdpt[0];
    s->pdpt[3] = kernel_pdpt[3];
    s->pdpt[USER_IMAGE >> 30] = physical(s->pd) | branch;
    s->pd[0] = physical(s->pt) | branch;
    for (usize addr = USER_STACK; addr < USER_STACK_TOP; addr += PAGE) {
        u64 *page = page_try_alloc();
        if (!page) goto exhausted;
        s->pt[(addr - USER_IMAGE) / PAGE] = physical(page) | PTE_NX | branch;
        s->user_pages++;
    }
    for (usize i = 0; i < program.count; i++) {
        const ElfLoad *seg = &program.load[i];
        u64 flags = PTE_USER | PTE_PRESENT;
        if (seg->write) flags |= PTE_WRITE;
        if (!seg->exec) flags |= PTE_NX;
        for (usize offset = 0; offset < seg->memsz; offset += PAGE) {
            u8 *page = (u8 *)page_try_alloc();
            if (!page) goto exhausted;
            if (offset < seg->filesz) {
                usize n = min_size(PAGE, seg->filesz - offset);
                const u8 *src = image + seg->off + offset;
                u8 *dst = page;
                __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) :: "memory");
            }
            s->pt[(seg->addr + offset - USER_IMAGE) / PAGE] = physical(page) | flags;
            s->user_pages++;
        }
    }
    *entry = program.entry;
    return 0;

exhausted:
    vm_destroy(s);
    return BOOT_NO_MEMORY;
}

static void destroy_tables(u64 *pdpt, usize first, usize end, bool owned) {
    if (!pdpt) return;
    for (usize i = first >> 30; i < end >> 30; i++) {
        if (!(pdpt[i] & PTE_PRESENT)) continue;
        u64 *pd = mapped_page(pdpt[i] & PTE_ADDR);
        for (usize j = 0; j < 512; j++) {
            if (!(pd[j] & PTE_PRESENT)) continue;
            if (pd[j] & PDE_LARGE) {
                if (!owned) panic("unexpected shared huge page");
                free_huge(mapped_page(pd[j] & PTE_ADDR));
                continue;
            }
            u64 *pt = mapped_page(pd[j] & PTE_ADDR);
            if (owned) for (usize k = 0; k < 512; k++)
                if (pt[k] & PTE_PRESENT) page_free(mapped_page(pt[k] & PTE_ADDR));
            page_free(pt);
        }
        page_free(pd);
        pdpt[i] = 0;
    }
}

void vm_destroy(VmSpace *s) {
    if (__atomic_load_n(&s->active_cpus, __ATOMIC_ACQUIRE)) panic("destroyed active address space");
    if (s->pt) for (usize i = 0; i < (USER_STACK_TOP - USER_IMAGE) / PAGE; i++)
        if (s->pt[i] & PTE_PRESENT) page_free(mapped_page(s->pt[i] & PTE_ADDR));
    destroy_tables(s->pdpt, BOOT_QUERY_SNAPSHOT, BOOT_QUERY_SNAPSHOT + PHYS_LIMIT, false);
    destroy_tables(s->pdpt, USER_THREAD_BASE, USER_THREAD_BASE + (1ull << 30), true);
    if (s->root) for (usize i = USER_HEAP >> 39; i < USER_HEAP_LIMIT >> 39; i++) {
        if (!s->root[i]) continue;
        u64 *pdpt = mapped_page(s->root[i] & PTE_ADDR);
        destroy_tables(pdpt, 0, 1ull << 39, true);
        page_free(pdpt);
    }
    for (usize i = 0; i < sizeof s->regions / sizeof *s->regions; i++)
        if (s->regions[i]) page_free((u64 *)s->regions[i]);
    if (s->args) page_free(s->args);
    if (s->pt) page_free(s->pt);
    if (s->pd) page_free(s->pd);
    if (s->pdpt) page_free(s->pdpt);
    if (s->root) page_free(s->root);
    u8 *dst = (u8 *)s;
    usize n = sizeof *s;
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(0u) : "memory");
}

static u64 *walk_user(const VmSpace *s, usize addr, u32 *level) {
    u64 *table = s->root;
    for (*level = 39; ; *level -= 9) {
        u64 *entry = &table[(addr >> *level) & 511];
        u64 pte = *entry;
        if (!(pte & PTE_PRESENT)) return 0;
        if (*level == 12 || (*level == 21 && (pte & PDE_LARGE))) return entry;
        table = mapped_page(pte & PTE_ADDR);
    }
}

static u64 *user_pte(const VmSpace *s, usize addr) {
    u32 level;
    return walk_user(s, addr, &level);
}

static u64 *user_pde(VmSpace *s, usize addr, bool create) {
    u64 branch = PTE_PRESENT | PTE_USER | PTE_WRITE;
    u64 *pml4e = &s->root[addr >> 39];
    if (!*pml4e) {
        if (!create) return 0;
        u64 *pdpt = page_try_alloc();
        if (!pdpt) return 0;
        *pml4e = physical(pdpt) | branch;
    }
    u64 *pdpe = &mapped_page(*pml4e & PTE_ADDR)[(addr >> 30) & 511];
    if (!*pdpe) {
        if (!create) return 0;
        u64 *pd = page_try_alloc();
        if (!pd) return 0;
        *pdpe = physical(pd) | branch;
    }
    return &mapped_page(*pdpe & PTE_ADDR)[addr / LARGE_PAGE % 512];
}

static u64 *create_user_pte(VmSpace *s, usize addr) {
    u64 *pde = user_pde(s, addr, true);
    if (!pde || (*pde & PDE_LARGE)) return 0;
    if (!*pde) {
        u64 *pt = page_try_alloc();
        if (!pt) return 0;
        *pde = physical(pt) | PTE_PRESENT | PTE_USER | PTE_WRITE;
    }
    return mapped_page(*pde & PTE_ADDR) + (addr / PAGE % 512);
}

static bool split_boundaries(VmSpace *s, usize start, usize end) {
    usize left = start & ~(usize)(LARGE_PAGE - 1), right = (end - 1) & ~(usize)(LARGE_PAGE - 1);
    u64 *pdes[2] = { start % LARGE_PAGE ? user_pde(s, left, false) : 0,
                    end % LARGE_PAGE ? user_pde(s, right, false) : 0 };
    if (pdes[0] == pdes[1]) pdes[1] = 0;
    u64 *tables[2] = {0, 0};
    for (usize i = 0; i < 2; i++) {
        if (!pdes[i] || !(*pdes[i] & PDE_LARGE)) continue;
        if (!(tables[i] = page_try_alloc())) {
            if (tables[0]) page_free(tables[0]);
            return false;
        }
    }
    for (usize i = 0; i < 2; i++) if (tables[i]) {
        u64 old = *pdes[i], base = old & PTE_ADDR, flags = old & ~(PTE_ADDR | PDE_LARGE);
        for (usize j = 0; j < HUGE_PAGES; j++) tables[i][j] = (base + j * PAGE) | flags;
        __atomic_store_n(pdes[i], physical(tables[i]) | PTE_PRESENT | PTE_USER | PTE_WRITE, __ATOMIC_RELEASE);
    }
    return true;
}

static void protect_range(VmSpace *s, Region r, bool write) {
    for (usize addr = r.start; addr < r.start + r.size;) {
        u64 *pte = user_pte(s, addr);
        bool huge = (*pte & PDE_LARGE) != 0;
        if (write) __atomic_fetch_or(pte, PTE_WRITE, __ATOMIC_RELAXED);
        else __atomic_fetch_and(pte, ~PTE_WRITE, __ATOMIC_RELAXED);
        addr += huge ? LARGE_PAGE : PAGE;
    }
    shootdown_space(s);
}

bool vm_seal(VmSpace *s, usize start, usize size) {
    if (s->sealed.size || !size || size > PHYS_LIMIT || start % VM_GRANULE || size % VM_GRANULE ||
        start < USER_HEAP || start >= USER_HEAP_LIMIT || size > USER_HEAP_LIMIT - start ||
        !user_range(s, start, size, true) || !split_boundaries(s, start, start + size)) return false;
    s->sealed = (Region){start, size};
    protect_range(s, s->sealed, false);
    return true;
}

void vm_unseal(VmSpace *s) {
    if (s->sealed.size) protect_range(s, s->sealed, true);
    s->sealed = (Region){0};
}

bool vm_share_snapshot(VmSpace *worker, const VmSpace *source) {
    for (usize off = 0; off < source->sealed.size; off += PAGE) {
        u64 *dst = create_user_pte(worker, BOOT_QUERY_SNAPSHOT + off);
        if (!dst) return false;
        *dst = user_physical(source, source->sealed.start + off) | PTE_PRESENT | PTE_USER | PTE_NX;
    }
    worker->shared_size = source->sealed.size;
    return true;
}

static usize user_leaf_physical(u64 entry, usize addr) {
    return (entry & PTE_ADDR) + (entry & PDE_LARGE ? (addr % LARGE_PAGE) & ~(usize)(PAGE - 1) : 0);
}

usize user_physical(const VmSpace *s, usize addr) {
    const u64 *pte = user_pte(s, addr);
    if (!pte || !(*pte & PTE_USER)) panic("user physical translation without a user mapping");
    return user_leaf_physical(*pte, addr);
}

static bool user_range_mapped(const VmSpace *s, usize start, usize len, bool write) {
    if (!len) return true;
    if (!((start >= USER_IMAGE && start < USER_ARGS + PAGE && len <= USER_ARGS + PAGE - start) ||
          (start >= USER_HEAP && start < USER_HEAP_LIMIT && len <= USER_HEAP_LIMIT - start) ||
          (start >= USER_THREAD_BASE && start < USER_THREAD_END && len <= USER_THREAD_END - start)))
        return false;
    u64 expect = PTE_PRESENT | PTE_USER | (write ? PTE_WRITE : 0);
    for (usize addr = start & ~(usize)(PAGE - 1); addr < start + len;) {
        const u64 *pte = user_pte(s, addr);
        if (!pte || (*pte & expect) != expect) return false;
        addr = *pte & PDE_LARGE ? (addr | (LARGE_PAGE - 1)) + 1 : addr + PAGE;
    }
    return true;
}

#ifdef UEFI_RTL8168_TX_SG
bool user_image_readonly(const VmSpace *s, usize start, usize len) {
    if (!len || start < USER_IMAGE || start >= USER_LIMIT || len > USER_LIMIT - start) return false;
    const u64 expect = PTE_PRESENT | PTE_USER;
    for (usize addr = start & ~(usize)(PAGE - 1); addr < start + len; addr += PAGE) {
        const u64 *pte = user_pte(s, addr);
        if (!pte || (*pte & (expect | PTE_WRITE)) != expect) return false;
    }
    return true;
}
#endif

/* Access to mutable mappings stays serialized across validation and copying. */
static void mappings_enter(const VmSpace *s) {
    if (s->mapping_lock)
        while (__atomic_test_and_set(s->mapping_lock, __ATOMIC_ACQUIRE)) kernel_relax();
}

static void mappings_leave(const VmSpace *s) {
    if (s->mapping_lock) release(s->mapping_lock);
}

bool user_range(const VmSpace *s, usize start, usize len, bool write) {
    mappings_enter(s);
    bool valid = user_range_mapped(s, start, len, write);
    mappings_leave(s);
    return valid;
}

extern bool user_copy_raw(void *dst, const void *src, usize len);
extern bool user_read_word(u32 *dst, const void *src);
extern bool smap_test_read(usize src);

bool copy_from_user(const VmSpace *s, void *dst, usize src, usize len) {
    if (!len) return true;
    mappings_enter(s);
    bool copied = user_range_mapped(s, src, len, false) && user_copy_raw(dst, (const void *)src, len);
    mappings_leave(s);
    return copied;
}

bool copy_to_user(const VmSpace *s, usize dst, const void *src, usize len) {
    if (!len) return true;
    mappings_enter(s);
    bool copied = user_range_mapped(s, dst, len, true) && user_copy_raw((void *)dst, src, len);
    mappings_leave(s);
    return copied;
}

bool user_read32(const VmSpace *s, usize src, u32 *out) {
    if (src % sizeof *out) return false;
    mappings_enter(s);
    bool copied = user_range_mapped(s, src, sizeof *out, false) && user_read_word(out, (const void *)src);
    mappings_leave(s);
    return copied;
}

bool user_fixed_word(const VmSpace *s, usize addr) {
    /* Only the image, initial stack and arguments have fixed mappings until teardown. */
    _Static_assert(USER_ARGS + PAGE - USER_IMAGE <= LARGE_PAGE, "fixed user words share one page table");
    if (addr < USER_IMAGE || addr >= USER_ARGS + PAGE || addr % sizeof(u32)) return false;
    const u64 mask = PTE_PRESENT | PTE_USER;
    return (load_relaxed(&s->pt[(addr - USER_IMAGE) / PAGE]) & mask) == mask;
}

bool user_read_fixed32(const VmSpace *s, usize src, u32 *out) {
    return user_fixed_word(s, src) && user_read_word(out, (const void *)src);
}

bool vm_user_entry(const VmSpace *s, usize ip) {
    return ip >= USER_IMAGE && ip < USER_LIMIT && user_range(s, ip, 1, false) &&
           !(*user_pte(s, ip) & PTE_NX);
}

void user_copy_check(void) {
    u64 cr4;
    u8 byte;
    __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    if (user_copy_raw(&byte, (const void *)USER_HEAP, 1))
        panic("user-copy page fault did not reach its fixup");
    if (cr4 & (1u << 21)) {
        usize text = USER_IMAGE;
        if (!user_copy_raw(&byte, (const void *)text, 1) || smap_test_read(text))
            panic("SMAP user-copy check failed");
        serial_text("kernel: SMAP self-test passed: blocked an unguarded user read\n");
    }
}

static Region *region_at(const VmSpace *s, usize index) {
    return &s->regions[index / REGIONS_PER_PAGE][index % REGIONS_PER_PAGE];
}

/* Lock order: BKL (if held), reservation lock, allocator locks. The reservation
   lock never spans a shootdown or a wait for a CPU to leave the address space. */
static i64 reserve_locked(VmSpace *s, usize size) {
    if (s->region_count == VM_REGIONS) return BOOT_NO_SPACE;
    usize index = 0, addr = USER_HEAP;
    for (; index < s->region_count; index++) {
        const Region *r = region_at(s, index);
        if (size <= r->start - addr) break;
        addr = r->start + r->size;
    }
    if (size > USER_HEAP_LIMIT - addr) return BOOT_NO_SPACE;
    Region **page = &s->regions[s->region_count / REGIONS_PER_PAGE];
    if (!*page && !(*page = (Region *)page_try_alloc())) return BOOT_NO_MEMORY;
    for (usize i = s->region_count; i > index; i--) *region_at(s, i) = *region_at(s, i - 1);
    *region_at(s, index) = (Region){addr, size};
    s->region_count++;
    __atomic_fetch_add(&s->reserved_size, size, __ATOMIC_RELAXED);
    return (i64)addr;
}

i64 vm_reserve_range(VmSpace *s, usize size) {
    if (!size || size % VM_GRANULE || size > USER_HEAP_LIMIT - USER_HEAP)
        return BOOT_INVALID;
    acquire(&s->reservation_lock);
    i64 result = reserve_locked(s, size);
    release(&s->reservation_lock);
    return result;
}

static usize region_index(const VmSpace *s, usize start) {
    usize lo = 0, hi = s->region_count;
    while (lo < hi) {
        usize mid = (lo + hi) / 2;
        const Region *r = region_at(s, mid);
        if (r->start + r->size <= start) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool clear_mappings(u64 *table, u32 level, usize start, usize end, bool *changed) {
    usize span = (usize)1 << level;
    for (usize addr = start; addr < end;) {
        usize stop = min_size(end, (addr | (span - 1)) + 1);
        u64 *entry = &table[(addr >> level) & 511];
        u64 pte = *entry;
        if ((pte & PTE_PRESENT) &&
            (level == 12 || (level == 21 && (pte & PDE_LARGE)) ||
             clear_mappings(mapped_page(pte & PTE_ADDR), level - 9, addr, stop, changed))) {
            __atomic_fetch_and(entry, ~PTE_PRESENT, __ATOMIC_RELAXED);
            *changed = true;
        }
        addr = stop;
    }
    for (usize i = 0; i < 512; i++) if (table[i] & PTE_PRESENT) return false;
    return true;
}

static void reclaim_mappings(VmSpace *s, u64 *table, u32 level, usize start, usize end) {
    usize span = (usize)1 << level;
    for (usize addr = start; addr < end;) {
        usize stop = min_size(end, (addr | (span - 1)) + 1);
        u64 *entry = &table[(addr >> level) & 511];
        u64 pte = *entry;
        addr = stop;
        if (!pte) continue;
        u64 *page = mapped_page(pte & PTE_ADDR);
        bool huge = level == 21 && (pte & PDE_LARGE);
        if (level != 12 && !huge) {
            usize first = max_size(start, (stop - 1) & ~(span - 1));
            reclaim_mappings(s, page, level - 9, first, stop);
        }
        if (pte & PTE_PRESENT) continue;
        *entry = 0;
        if (huge) { free_huge(page); __atomic_sub_fetch(&s->user_pages, HUGE_PAGES, __ATOMIC_RELAXED); }
        else {
            page_free(page);
            if (level == 12) __atomic_sub_fetch(&s->user_pages, 1, __ATOMIC_RELAXED);
        }
    }
}

static void vm_unmap_range(VmSpace *s, usize start, usize end) {
    bool changed = false;
    /* Keep the detached physical addresses until all affected CPUs acknowledge. */
    clear_mappings(s->root, 39, start, end, &changed);
    if (!changed) return;
    shootdown_space(s);
    reclaim_mappings(s, s->root, 39, start, end);
}

static bool commit_range(VmSpace *s, usize start, usize end, bool huge) {
    const u64 flags = PTE_PRESENT | PTE_WRITE | PTE_USER | PTE_NX;
    for (usize addr = start; addr < end;) {
        if (huge && !(addr % LARGE_PAGE) && end - addr >= LARGE_PAGE) {
            u64 *pde = user_pde(s, addr, true);
            if (!pde) goto fail;
            if (!*pde) {
                u64 *page = huge_page();
                if (page) {
                    __atomic_store_n(pde, physical(page) | flags | PDE_LARGE, __ATOMIC_RELEASE);
                    __atomic_add_fetch(&s->user_pages, HUGE_PAGES, __ATOMIC_RELAXED);
                    addr += LARGE_PAGE;
                    continue;
                }
            }
        }
        u64 *pte = create_user_pte(s, addr);
        u64 *page = pte ? page_try_alloc() : 0;
        if (!page) goto fail;
        __atomic_store_n(pte, physical(page) | flags, __ATOMIC_RELEASE);
        __atomic_add_fetch(&s->user_pages, 1, __ATOMIC_RELAXED);
        addr += PAGE;
    }
    return true;
fail:
    vm_unmap_range(s, start, end);
    return false;
}

usize vm_thread_stack(VmSpace *s, u32 slot) {
    if (slot >= USER_THREAD_SLOTS) return 0;
    usize top = USER_THREAD_BASE + ((usize)slot + 1) * USER_THREAD_STRIDE;
    mappings_enter(s);
    bool committed = commit_range(s, top - USER_THREAD_STACK, top, true);
    mappings_leave(s);
    return committed ? top : 0;
}

static i64 change_mappings(VmSpace *s, bool may_net, u64 op, usize start, usize size) {
    if (!size || start % VM_GRANULE || size % VM_GRANULE ||
        start < USER_HEAP || start >= USER_HEAP_LIMIT || size > USER_HEAP_LIMIT - start)
        return BOOT_INVALID;
    usize end = start + size;
    if (s->sealed.size && start < s->sealed.start + s->sealed.size && end > s->sealed.start)
        return BOOT_NO_SPACE;
    acquire(&s->reservation_lock);
    usize index = region_index(s, start);
    Region r = index == s->region_count ? (Region){0} : *region_at(s, index);
    release(&s->reservation_lock);
    if (start < r.start || end > r.start + r.size) return BOOT_INVALID;
    if (op != BOOT_VM_COMMIT) {
        if (op == BOOT_VM_RELEASE && (start != r.start || size != r.size)) return BOOT_INVALID;
        if (may_net) for (usize addr = start; addr < end;) {
            u32 level;
            const u64 *pte = walk_user(s, addr, &level);
            usize next = min_size(end, (addr | (((usize)1 << level) - 1)) + 1);
            if (pte && net_range_busy(user_leaf_physical(*pte, addr), next - addr)) return BOOT_NO_SPACE;
            addr = next;
        }
        if (!split_boundaries(s, start, end)) return BOOT_NO_SPACE;
        vm_unmap_range(s, start, end);
        if (op == BOOT_VM_RELEASE) {
            acquire(&s->reservation_lock);
            index = region_index(s, start);
            if (index == s->region_count || region_at(s, index)->start != start)
                panic("VM reservation changed during unmap");
            __atomic_fetch_sub(&s->reserved_size, size, __ATOMIC_RELAXED);
            for (usize i = index + 1; i < s->region_count; i++) *region_at(s, i - 1) = *region_at(s, i);
            s->region_count--;
            release(&s->reservation_lock);
        }
        return 0;
    }

    // Commit fresh pages only; validate the full input before installing any mappings.
    for (usize addr = start; addr < end;) {
        u32 level;
        if (walk_user(s, addr, &level)) return BOOT_INVALID;
        addr = (addr | (((usize)1 << level) - 1)) + 1;
    }
    return commit_range(s, start, end, true) ? 0 : BOOT_NO_SPACE;
}

i64 vm_change(VmSpace *s, bool may_net, u64 op, usize start, usize size) {
    mappings_enter(s);
    i64 result = change_mappings(s, may_net, op, start, size);
    mappings_leave(s);
    return result;
}

