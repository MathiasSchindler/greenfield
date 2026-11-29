#include "amdvi.h"
#include "kernel.h"
#include "vm.h"

enum {
    DEVICE_TABLE = 0x00, COMMAND_RING = 0x08, EVENT_RING = 0x10, CONTROL = 0x18,
    EXCLUSION_BASE = 0x20, FEATURES = 0x30,
    COMMAND_HEAD = 0x2000, COMMAND_TAIL = 0x2008, EVENT_HEAD = 0x2010, EVENT_TAIL = 0x2018,
    STATUS = 0x2020, EVENT_OVERFLOW = 1, EVENT_PENDING = 2,
    EVENT_RUNNING = 8, COMMAND_RUNNING = 16,
    ENABLE = 1, EVENT_ENABLE = 4, COHERENT = 1 << 10, COMMAND_ENABLE = 1 << 12,
    INVALIDATE_ALL = 8, INVALIDATE_DTE = 2, INVALIDATE_PAGES = 3, COMPLETION_WAIT = 1,
    IA_SUPPORT = 1 << 6, ADDRESS_MODE = 2, COMMAND_BYTES = PAGE, DYNAMIC_DOMAIN = AMDVI_MAX_DOMAINS + 1,
    DEVICE_PAGES = 512, EVENT_PAGES = 2, LOG_BYTES = EVENT_PAGES * PAGE
};
#define DMA_READ (1ull << 61)
#define DMA_WRITE (1ull << 62)
#define ENTRY_VALID 1ull
#define TRANSLATION_VALID 2ull

typedef struct Dte { u64 word[4]; } Dte;
typedef struct AmdRecord { u64 lo, hi; } AmdRecord;
_Static_assert(sizeof(Dte) * 65536 == DEVICE_PAGES * PAGE, "AMD-Vi requester table");
_Static_assert(sizeof(AmdRecord) == 16, "AMD-Vi command and event record size");

static volatile u8 *base;
static Dte *device_table;
static AmdRecord *command_ring;
static volatile u64 *command_done;
static usize command_tail;
static struct DynamicDomain { u64 *root; u16 requester; } dynamic_domains[2];
static const volatile AmdRecord *events;
static usize event_head;

static u64 read_reg(volatile u8 *mmio, usize reg) { return *(volatile u64 *)(mmio + reg); }
static void write_reg(volatile u8 *mmio, usize reg, u64 value) { *(volatile u64 *)(mmio + reg) = value; }

static u64 permissions(DmaDirection direction) {
    return (direction & DMA_TO_DEVICE ? DMA_READ : 0) | (direction & DMA_FROM_DEVICE ? DMA_WRITE : 0);
}

static bool map_region(u64 *root, const AmdDmaRegion *region, u64 **pool, const u64 *limit) {
    usize first = (usize)region->start, end = (usize)region->end;
    if (!first || first >= end || end > PHYS_LOW_LIMIT || (first | end) % PAGE ||
        region->direction < DMA_TO_DEVICE || region->direction > DMA_BIDIRECTIONAL) return false;
    for (usize p = first; p < end; p += PAGE) {
        u64 *entry = &root[p / LARGE_PAGE];
        if (!*entry) {
            if (*pool == limit) return false;
            *entry = (usize)*pool | (1u << 9) | DMA_READ | DMA_WRITE | ENTRY_VALID;
            *pool += PAGE / sizeof(u64);
        }
        u64 *leaf = (u64 *)(*entry & PTE_ADDR);
        usize index = p % LARGE_PAGE / PAGE;
        if (leaf[index]) return false;
        leaf[index] = p | permissions(region->direction) | ENTRY_VALID;
    }
    return true;
}

const char *amdvi_preflight(volatile u8 *mmio) {
    if ((read_reg(mmio, CONTROL) & (ENABLE | COMMAND_ENABLE | EVENT_ENABLE)) ||
        (read_reg(mmio, STATUS) & (COMMAND_RUNNING | EVENT_RUNNING)))
        return "AMD-Vi firmware translation or queues are already active";
    if (!(read_reg(mmio, FEATURES) & IA_SUPPORT))
        return "AMD-Vi does not support global invalidation";
    if (read_reg(mmio, EXCLUSION_BASE) & 1) return "AMD-Vi has an enabled DMA exclusion range";
    return 0;
}

const char *amdvi_start(volatile u8 *mmio, u8 flags, const AmdDmaDevice *devices, usize count) {
    if (!count || count > AMDVI_MAX_DOMAINS) return "invalid AMD-Vi domain count";

    /* Each driver's image is at most 2 MiB and can span two 2 MiB page-table windows. */
    const usize pages = DEVICE_PAGES + 2 + EVENT_PAGES + 1 + 3 * count;
    u8 *memory = vm_reserve_low_pages(pages);
    if (!memory) return "no contiguous low memory for AMD-Vi tables";
    Dte *table = (Dte *)memory;
    AmdRecord *commands = (AmdRecord *)(memory + DEVICE_PAGES * PAGE);
    volatile u64 *completion = (volatile u64 *)(memory + (DEVICE_PAGES + 1) * PAGE);
    const volatile AmdRecord *log = (const volatile AmdRecord *)(memory + (DEVICE_PAGES + 2) * PAGE);
    u64 *pool = (u64 *)(memory + (DEVICE_PAGES + 2 + EVENT_PAGES) * PAGE);
    const u64 *limit = (const u64 *)(memory + pages * PAGE);
    // A valid translation through an empty root denies DMA; a zero DTE passes it through.
    u64 blocked = (usize)pool | (ADDRESS_MODE << 9) | DMA_READ | DMA_WRITE |
        ENTRY_VALID | TRANSLATION_VALID;
    pool += PAGE / sizeof *pool;
    for (usize i = 0; i < 65536; i++) table[i].word[0] = blocked;
    for (usize i = 0; i < count; i++) {
        const AmdDmaDevice *dev = &devices[i];
        if (table[dev->requester].word[1] || !dev->regions || dev->regions > 2 || pool == limit)
            return "invalid AMD-Vi DMA domain layout";
        u64 *root = pool;
        pool += PAGE / sizeof *pool;
        for (usize r = 0; r < dev->regions; r++)
            if (!map_region(root, &dev->region[r], &pool, limit)) return "invalid AMD-Vi DMA region layout";
        Dte *dte = &table[dev->requester];
        dte->word[0] = (usize)root | (ADDRESS_MODE << 9) | DMA_READ | DMA_WRITE |
            ENTRY_VALID | TRANSLATION_VALID;
        dte->word[1] = i + 1;
    }
    commands[0] = (AmdRecord){(u64)INVALIDATE_ALL << 60, 0};
    for (usize i = 0; i < count; i++)
        commands[i + 1] = (AmdRecord){(u64)INVALIDATE_DTE << 60 | devices[i].requester, 0};
    commands[count + 1] = (AmdRecord){(u64)COMPLETION_WAIT << 60 | (usize)completion | 1, 1};
    __asm__ volatile("sfence" ::: "memory");

    write_reg(mmio, DEVICE_TABLE, (usize)table | (DEVICE_PAGES - 1));
    write_reg(mmio, COMMAND_RING, (usize)commands | (8ull << 56));
    write_reg(mmio, EVENT_RING, (usize)log | (9ull << 56));
    write_reg(mmio, COMMAND_HEAD, 0);
    write_reg(mmio, COMMAND_TAIL, 0);
    write_reg(mmio, EVENT_HEAD, 0);
    write_reg(mmio, EVENT_TAIL, 0);
    write_reg(mmio, STATUS, EVENT_OVERFLOW | EVENT_PENDING);
    u64 control = ENABLE | EVENT_ENABLE | COHERENT | COMMAND_ENABLE |
        ((flags & 1u) << 1) | ((flags & 6u) << 7) | ((flags & 8u) << 8);
    write_reg(mmio, CONTROL, control);
    write_reg(mmio, COMMAND_TAIL, (count + 2) * sizeof *commands);
    u64 start = clock_ns();
    while (*completion != 1 && clock_ns() - start < 100000000) cpu_relax();
    if (*completion != 1 || !(read_reg(mmio, CONTROL) & ENABLE) || read_reg(mmio, EVENT_TAIL) ||
        (read_reg(mmio, STATUS) & (EVENT_RUNNING | COMMAND_RUNNING)) != (EVENT_RUNNING | COMMAND_RUNNING))
        return "AMD-Vi enable or invalidation did not complete; devices remain disabled";
    base = mmio;
    device_table = table;
    command_ring = commands;
    command_done = completion;
    command_tail = (count + 2) * sizeof *commands;
    events = log;
    return 0;
}

static void append_command(AmdRecord command) {
    command_ring[command_tail / sizeof command] = command;
    command_tail = (command_tail + sizeof command) % COMMAND_BYTES;
}

/* All runtime domain operations are serialized by the BKL. */
static void complete_commands(void) {
    *command_done = 0;
    append_command((AmdRecord){(u64)COMPLETION_WAIT << 60 | (usize)command_done | 1, 1});
    __asm__ volatile("sfence" ::: "memory");
    write_reg(base, COMMAND_TAIL, command_tail);
    u64 start = clock_ns();
    while (*command_done != 1) {
        if (clock_ns() - start >= 100000000)
            panic("AMD-Vi invalidation timed out; DMA memory cannot be reused");
        cpu_relax();
    }
}

bool amdvi_claim_dynamic(u16 requester) {
    if (!base) return false;
    const usize count = sizeof dynamic_domains / sizeof *dynamic_domains;
    for (usize i = 0; i < count; i++)
        if (dynamic_domains[i].root && dynamic_domains[i].requester == requester) return true;
    if (device_table[requester].word[1]) return false;
    usize index = 0;
    while (index < count && dynamic_domains[index].root) index++;
    if (index == count) return false;
    u64 *root = vm_reserve_low_pages(1);
    if (!root) return false;
    dynamic_domains[index] = (struct DynamicDomain){root, requester};
    device_table[requester].word[1] = DYNAMIC_DOMAIN + index;
    device_table[requester].word[0] = (u64)root | (ADDRESS_MODE << 9) | DMA_READ | DMA_WRITE |
        ENTRY_VALID | TRANSLATION_VALID;
    append_command((AmdRecord){(u64)INVALIDATE_DTE << 60 | requester, 0});
    complete_commands();
    return true;
}

static u64 *dynamic_pte(u64 *root, u64 address, bool create) {
    u64 *entry = &root[address / LARGE_PAGE];
    if (!*entry) {
        if (!create) return 0;
        u64 *table = vm_reserve_low_pages(1);
        if (!table) return 0;
        *entry = (u64)table | (1u << 9) | DMA_READ | DMA_WRITE | ENTRY_VALID;
    }
    return (u64 *)(*entry & PTE_ADDR) + address % LARGE_PAGE / PAGE;
}

static struct DynamicDomain *dynamic_domain(u16 requester, u64 address, usize pages) {
    if (!address || address % PAGE || address >= PHYS_LOW_LIMIT ||
        !pages || pages > (PHYS_LOW_LIMIT - address) / PAGE) return 0;
    for (usize i = 0; i < sizeof dynamic_domains / sizeof *dynamic_domains; i++)
        if (dynamic_domains[i].root && dynamic_domains[i].requester == requester)
            return &dynamic_domains[i];
    return 0;
}

static void invalidate_domain(const struct DynamicDomain *domain) {
    /* S and PDE set; the all-pages address invalidates leaf and directory caches. */
    u64 id = DYNAMIC_DOMAIN + (u64)(domain - dynamic_domains);
    append_command((AmdRecord){(u64)INVALIDATE_PAGES << 60 | id << 32,
                              0x7ffffffffffff003ull});
    complete_commands();
}

bool amdvi_map(u16 requester, u64 address, usize pages, DmaDirection direction) {
    const struct DynamicDomain *domain = dynamic_domain(requester, address, pages);
    if (!domain) return false;
    for (usize i = 0; i < pages; i++) {
        u64 *entry = dynamic_pte(domain->root, address + i * PAGE, true);
        if (!entry || *entry) return false;
    }
    u64 flags = permissions(direction) | ENTRY_VALID;
    for (usize i = 0; i < pages; i++) {
        u64 page = address + i * PAGE;
        *dynamic_pte(domain->root, page, false) = page | flags;
    }
    invalidate_domain(domain);
    return true;
}

void amdvi_unmap(u16 requester, u64 address, usize pages) {
    const struct DynamicDomain *domain = dynamic_domain(requester, address, pages);
    if (!domain) panic("invalid AMD-Vi unmap");
    for (usize i = 0; i < pages; i++) {
        u64 *entry = dynamic_pte(domain->root, address + i * PAGE, false);
        if (!entry || !(*entry & ENTRY_VALID)) panic("AMD-Vi unmap of unmapped page");
        *entry = 0;
    }
    invalidate_domain(domain);
}

void amdvi_report_events(void) {
    if (!base) return;
    u64 status = read_reg(base, STATUS);
    usize tail = read_reg(base, EVENT_TAIL) & (LOG_BYTES - sizeof(AmdRecord));
    if (event_head == tail && !(status & (EVENT_OVERFLOW | EVENT_PENDING))) return;
    for (usize i = 0; event_head != tail && i < 16; i++) {
        const volatile AmdRecord *event = &events[event_head / sizeof *event];
        u64 lo = event->lo, hi = event->hi;
        serial_text("kernel: AMD-Vi event type=0x");
        console_hex(lo >> 60, 1);
        serial_text(" requester=0x");
        console_hex((u16)lo, 4);
        serial_text(" address=0x");
        console_hex(hi, 16);
        console_byte('\n');
        event_head = (event_head + sizeof *event) % LOG_BYTES;
    }
    write_reg(base, EVENT_HEAD, event_head);
    if (status & EVENT_OVERFLOW) serial_text("kernel: AMD-Vi event log overflowed\n");
    /* Clear the sticky indication only when caught up; new records are checked by tail too. */
    write_reg(base, STATUS, status & (EVENT_OVERFLOW | (event_head == tail ? EVENT_PENDING : 0)));
}
