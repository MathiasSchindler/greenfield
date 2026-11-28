#include "pci.h"
#include "port.h"
#include "vm.h"

#define ECAM_VIRTUAL ((u64)PCI_ECAM_SLOT << 39)
#define BAR_VIRTUAL ((u64)PCI_MMIO_SLOT << 39)
enum { BAR_TABLES = 4 };
static PciEcam ecam_range;
static _Alignas(PAGE) u64 ecam_pdpt[512], ecam_pd[512], ecam_edge[2][512];
static _Alignas(PAGE) u64 bar_pdpt[512], bar_pd[512], bar_pt[BAR_TABLES][512];
static usize bar_pages;

u32 pci_read32(const PciDevice *dev, usize offset) {
    if (!dev->config) {
        out32(0xcf8, 0x80000000u | (u32)dev->bus << 16 | (u32)dev->slot << 11 |
            (u32)dev->function << 8 | (u32)offset);
        return in32(0xcfc);
    }
    return *(const volatile u32 *)(dev->config + offset);
}

void pci_write16(const PciDevice *dev, usize offset, u16 value) {
    if (!dev->config) {
        out32(0xcf8, 0x80000000u | (u32)dev->bus << 16 | (u32)dev->slot << 11 |
            (u32)dev->function << 8 | ((u32)offset & ~3u));
        out16((u16)(0xcfc + (offset & 3)), value);
        return;
    }
    *(volatile u16 *)(dev->config + offset) = value;
}

void pci_write32(const PciDevice *dev, usize offset, u32 value) {
    if (!dev->config) {
        out32(0xcf8, 0x80000000u | (u32)dev->bus << 16 | (u32)dev->slot << 11 |
            (u32)dev->function << 8 | (u32)offset);
        out32(0xcfc, value);
        return;
    }
    *(volatile u32 *)(dev->config + offset) = value;
}

void pci_map_init(void) {
    vm_set_kernel_slot(PCI_MMIO_SLOT, (u64)bar_pdpt | PTE_WRITE | PTE_PRESENT);
    bar_pdpt[0] = (u64)bar_pd | PTE_WRITE | PTE_PRESENT;
    for (usize i = 0; i < BAR_TABLES; i++) bar_pd[i] = (u64)bar_pt[i] | PTE_WRITE | PTE_PRESENT;
}

bool pci_ecam_init(const PciEcam *range) {
    if (!range->base || ecam_range.base || range->first_bus > range->last_bus || range->last_bus > 255)
        return false;
    usize first = (usize)range->first_bus << 20, end = ((usize)range->last_bus + 1) << 20;
    if (range->base % (1u << 20) || range->base > PTE_ADDR - end ||
        !vm_mmio_range(range->base + first, end - first)) return false;
    const u64 flags = PTE_WRITE | PTE_PRESENT | PTE_NX | PTE_UNCACHED;
    ecam_pdpt[0] = (u64)ecam_pd | PTE_WRITE | PTE_PRESENT;
    u32 edge = 0;
    for (usize off = first / LARGE_PAGE * LARGE_PAGE; off < end; off += LARGE_PAGE) {
        u64 base = range->base + off;
        if (off >= first && end - off >= LARGE_PAGE && base % LARGE_PAGE == 0)
            ecam_pd[off / LARGE_PAGE] = base | flags | PDE_LARGE;
        else {
            if (edge >= 2) return false;
            u64 *pt = ecam_edge[edge++];
            ecam_pd[off / LARGE_PAGE] = (u64)pt | PTE_WRITE | PTE_PRESENT;
            for (usize p = max_size(first, off); p < min_size(end, off + LARGE_PAGE); p += PAGE)
                pt[(p - off) / PAGE] = (range->base + p) | flags;
        }
    }
    vm_set_kernel_slot(PCI_ECAM_SLOT, (u64)ecam_pdpt | PTE_WRITE | PTE_PRESENT);
    ecam_range = *range;
    vm_activate_kernel();
    return true;
}

bool pci_q35_ecam_init(void) {
    const PciDevice host = {0};
    if (pci_read32(&host, 0) != 0x29c08086u) return false;
    u32 lo = pci_read32(&host, 0x60), hi = pci_read32(&host, 0x64);
    u32 length = lo >> 1 & 3;
    if (length == 3) return false;
    u32 buses = 256u >> length;
    u64 base = ((u64)hi << 32 | lo) & ~(((u64)buses << 20) - 1);
    if (!base) return false;
    if (!(lo & 1)) pci_write32(&host, 0x60, lo | 1);
    if (!(pci_read32(&host, 0x60) & 1)) return false;
    const PciEcam range = {base, 0, buses - 1};
    return pci_ecam_init(&range);
}

PciDevice pci_device(u8 bus, u8 slot, u8 function) {
    return (PciDevice){
        .config = ecam_range.base && bus >= ecam_range.first_bus && bus <= ecam_range.last_bus ?
            (volatile u8 *)(ECAM_VIRTUAL + ((usize)bus << 20) + ((usize)slot << 15) + ((usize)function << 12)) : 0,
        .bus = bus, .slot = slot, .function = function,
    };
}

static u32 scan(PciVisit *visit, u16 vendor, u16 first_id, u16 second_id, PciDevice *out) {
    u32 matches = 0;
    for (u32 bus = ecam_range.first_bus; bus <= (ecam_range.base ? ecam_range.last_bus : 255); bus++)
        for (u32 slot = 0; slot < 32; slot++) {
            PciDevice found = pci_device((u8)bus, (u8)slot, 0);
            if ((pci_read32(&found, 0) & 0xffffu) == 0xffffu) continue;
            u32 functions = pci_read32(&found, 12) & 0x00800000u ? 8 : 1;
            for (u32 fn = 0; fn < functions; fn++) {
                found = pci_device((u8)bus, (u8)slot, (u8)fn);
                u32 id = pci_read32(&found, 0);
                if ((id & 0xffffu) == 0xffffu) continue;
                u32 class_revision = pci_read32(&found, 8);
                found.vendor = (u16)id;
                found.device = (u16)(id >> 16);
                found.class_code = class_revision >> 8;
                found.revision = (u8)class_revision;
                if (visit) visit(&found);
                else if (found.vendor == vendor && (found.device == first_id || found.device == second_id)) {
                    if (!matches) *out = found;
                    matches++;
                }
            }
        }
    return matches;
}

void pci_enumerate(PciVisit *visit) { (void)scan(visit, 0, 0, 0, 0); }

u32 pci_find(u16 vendor, u16 first_id, u16 second_id, PciDevice *dev) {
    return scan(0, vendor, first_id, second_id, dev);
}

static bool memory_bar(const PciDevice *dev, u8 index, u64 *base, bool *wide) {
    if (index >= PCI_BARS || ((pci_read32(dev, 12) >> 16) & 0x7f)) return false;
    for (usize i = 0; i <= index; i++) {
        u32 low = pci_read32(dev, 16 + 4 * i), type = low & 7;
        if (i != index) {
            if (type == 4) i++;
            continue;
        }
        if (type != 0 && (type != 4 || index == PCI_BARS - 1)) return false;
        *wide = type == 4;
        *base = ((u64)(*wide ? pci_read32(dev, 20 + 4 * i) : 0) << 32) | (low & ~15u);
        return *base != 0;
    }
    return false;
}

bool pci_memory_bar(const PciDevice *dev, u8 index, u64 *base) {
    bool wide;
    return memory_bar(dev, index, base, &wide);
}

bool pci_assigned_memory_bar0(const PciDevice *dev, u64 *address) {
    return pci_memory_bar(dev, 0, address);
}

bool pci_probe_bar(const PciDevice *dev, u8 index, PciBar *bar) {
    u64 base;
    bool wide;
    if (!memory_bar(dev, index, &base, &wide)) return false;
    usize reg = 16 + 4 * (usize)index;
    u16 command = (u16)pci_read32(dev, 4);
    u32 low = pci_read32(dev, reg);
    /* BAR probing is only permitted while the driver owns a quiescent function. */
    pci_write16(dev, 4, (u16)(command & ~7u));
    if (pci_read32(dev, 4) & 7u) {
        pci_write16(dev, 4, command);
        return false;
    }
    pci_write32(dev, reg, (u32)-1);
    if (wide) pci_write32(dev, reg + 4, (u32)-1);
    u32 mask = pci_read32(dev, reg) & ~15u;
    u64 size = wide ? 0 - ((u64)pci_read32(dev, reg + 4) << 32 | mask) : (u32)(0u - mask);
    if (wide) pci_write32(dev, reg + 4, (u32)(base >> 32));
    pci_write32(dev, reg, low);
    pci_write16(dev, 4, command);
    if (!size || (size & (size - 1)) || (base & (size - 1))) return false;
    *bar = (PciBar){base, size};
    return true;
}

volatile u8 *pci_map_bar(const PciBar *bar, usize offset, usize size) {
    const u64 last_phys = PTE_ADDR | (PAGE - 1);
    if (!size || offset >= bar->size || size > bar->size - offset || bar->base > last_phys ||
        offset > last_phys - bar->base || size - 1 > last_phys - bar->base - offset) return 0;
    usize addr = bar->base + offset;
    usize start = addr & ~(usize)(PAGE - 1), end = (addr + size + PAGE - 1) & ~(usize)(PAGE - 1);
    if (!vm_mmio_range(start, end - start)) return 0;
    if ((start <= 0xfec00000 && end > 0xfec00000) || (start <= 0xfee00000 && end > 0xfee00000)) return 0;
    if (ecam_range.base && start < ecam_range.base + (((u64)ecam_range.last_bus + 1) << 20) &&
        end > ecam_range.base + ((u64)ecam_range.first_bus << 20)) return 0;
    usize pages = (end - start) / PAGE;
    for (usize at = 0; at + pages <= bar_pages; at++) {
        usize i = 0;
        while (i < pages && (bar_pt[(at + i) / 512][(at + i) % 512] & PTE_ADDR) == start + i * PAGE) i++;
        if (i == pages) return (volatile u8 *)(BAR_VIRTUAL + at * PAGE + addr - start);
    }
    if (pages > BAR_TABLES * 512 - bar_pages) return 0;
    usize first = bar_pages;
    for (usize i = 0; i < pages; i++, bar_pages++) {
        bar_pt[bar_pages / 512][bar_pages % 512] =
            (start + i * PAGE) | PTE_PRESENT | PTE_WRITE | PTE_NX | PTE_UNCACHED;
        __asm__ volatile("invlpg (%0)" :: "r"(BAR_VIRTUAL + bar_pages * PAGE) : "memory");
    }
    return (volatile u8 *)(BAR_VIRTUAL + first * PAGE + addr - start);
}

u8 pci_enable_msi(const PciDevice *dev, u32 apic_id, u8 vector) {
    u64 caps;
    if (apic_id >= 255 || !pci_capabilities(dev, &caps)) return 0;
    u32 msi = pci_capability(dev, caps, PCI_CAP_MSI), msix = pci_capability(dev, caps, PCI_CAP_MSIX);
    if (!msi) return 0;
    u16 cfg = (u16)(pci_read32(dev, msi) >> 16);
    bool wide = (cfg & 0x80) != 0, maskable = (cfg & 0x100) != 0;
    u32 mask = wide ? 16 : 12;
    if (msi + (maskable ? mask : wide ? 12u : 8u) > 0xfc) return 0;
    if (msix) pci_write16(dev, msix + 2, (u16)((pci_read32(dev, msix) >> 16) & 0x7fffu));
    pci_write16(dev, msi + 2, (u16)(cfg & ~0x71u));
    pci_write32(dev, msi + 4, 0xfee00000u | apic_id << 12);
    if (wide) pci_write32(dev, msi + 8, 0);
    pci_write16(dev, msi + (wide ? 12 : 8), vector);
    if (maskable) pci_write32(dev, msi + mask, pci_read32(dev, msi + mask) & ~1u);
    pci_write16(dev, msi + 2, (u16)((cfg & ~0x70u) | 1));
    return pci_read32(dev, msi) & (1u << 16) ? (u8)msi : 0;
}

void pci_disable_msi(const PciDevice *dev, u8 capability) {
    u16 control = (u16)(pci_read32(dev, capability) >> 16);
    pci_write16(dev, (usize)capability + 2, (u16)(control & ~1u));
    (void)pci_read32(dev, capability);
}

