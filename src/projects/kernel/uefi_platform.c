#include "uefi_platform.h"
#include "cpu.h"
#include "drivers/rtl8168.h"
#include "drivers/xhci.h"
#include "kernel.h"
#include "net.h"
#include "vm.h"
#ifdef UEFI_AMDVI
#include "drivers/amdvi.h"
#endif

enum { FB_PAGES = UEFI_GOP_APERTURE / PAGE };
#define FB_VIRTUAL (1ull << 39)
#define XHCI_VIRTUAL (2ull << 39)
#define ECAM_VIRTUAL (3ull << 39)
enum { RTL8168_PD_SLOT = 256 * MiB / LARGE_PAGE };
#define RTL8168_VIRTUAL (ECAM_VIRTUAL + RTL8168_PD_SLOT * LARGE_PAGE)
static _Alignas(PAGE) u64 fb_pdpt[512], fb_pd[512], fb_pt[FB_PAGES];
static _Alignas(PAGE) u64 usb_pdpt[512], usb_pd[512], usb_pt[512];
static _Alignas(PAGE) u64 ecam_pdpt[512], ecam_pd[512], ecam_edge[2][512];
static _Alignas(PAGE) u64 rtl8168_pt[512];
static const AcpiInfo *uefi_devices;
static PciDevice uefi_xhci;
static const PciDevice *rtl8168_pci;
static const bool *rtl8168_ambiguous;
static bool efi_qemu;
static void (*record_pci)(const PciDevice *);
#ifdef UEFI_LENOVO_XHCI
static u32 iommu_pci_count, lenovo_xhci_count;
#endif
#if defined(UEFI_RTL8168_TEST) || defined(UEFI_RTL8168_NET)
static bool efi_iommu_pci;
#endif

volatile u32 *uefi_framebuffer_map(const UefiBoot *boot) {
    usize bytes;
    if (boot->width < 8 || boot->height < 12 || boot->pitch < boot->width ||
        boot->pixel_format > 1 || boot->framebuffer % sizeof(u32) ||
        boot->framebuffer < PHYS_LOW_LIMIT || boot->framebuffer > PTE_ADDR ||
        __builtin_mul_overflow((usize)boot->pitch * sizeof(u32), boot->height, &bytes) ||
        bytes > boot->framebuffer_size)
        panic("invalid UEFI framebuffer");
    usize offset = boot->framebuffer % PAGE;
    if (bytes > FB_PAGES * PAGE - offset) panic("UEFI framebuffer exceeds console aperture");
    usize pages = (offset + bytes + PAGE - 1) / PAGE;
    u64 physical = boot->framebuffer - offset;
    if (pages - 1 > (PTE_ADDR - physical) / PAGE) panic("UEFI framebuffer crosses physical address limit");
    vm_set_kernel_slot(1, (u64)fb_pdpt | PTE_WRITE | PTE_PRESENT);
    fb_pdpt[0] = (u64)fb_pd | PTE_WRITE | PTE_PRESENT;
    for (usize i = 0; i < pages; i++) {
        if (i % 512 == 0) fb_pd[i / 512] = (u64)&fb_pt[i] | PTE_WRITE | PTE_PRESENT;
        fb_pt[i] = (physical + i * PAGE) | PTE_PRESENT | PTE_WRITE | PTE_NX | PTE_UNCACHED;
    }
    return (volatile u32 *)(FB_VIRTUAL + offset);
}

static void uefi_record_pci(const PciDevice *dev) {
    record_pci(dev);
#if defined(UEFI_RTL8168_TEST) || defined(UEFI_RTL8168_NET)
    if (dev->class_code >> 8 == 0x0806 || (dev->vendor == 0x1af4 && dev->device == 0x1057))
        efi_iommu_pci = true;
#endif
#ifdef UEFI_BOOT_TRACE
    serial_text("kernel: PCI ");
    console_hex(dev->bus, 2);
    console_byte(':');
    console_hex(dev->slot, 2);
    console_byte('.');
    console_hex(dev->function, 1);
    console_byte(' ');
    console_hex(dev->vendor, 4);
    console_byte(':');
    console_hex(dev->device, 4);
    serial_text(" class=");
    console_hex(dev->class_code, 6);
    serial_text(" rev=");
    console_hex(dev->revision, 2);
    console_byte('\n');
#endif
    if (!uefi_xhci.config && dev->class_code == 0x0c0330 &&
        efi_qemu && dev->vendor == 0x1b36 && dev->device == 0x000d)
        uefi_xhci = *dev;
#ifdef UEFI_LENOVO_XHCI
    if (dev->class_code >> 8 == 0x0806) iommu_pci_count++;
    if (!efi_qemu && dev->class_code == 0x0c0330 && dev->vendor == 0x1022 &&
        dev->device == 0x43ef && pci_read32(dev, 0x2c) == 0x372817aau) {
        lenovo_xhci_count++;
        uefi_xhci = *dev;
    }
#endif
}

void uefi_pci_init(const AcpiInfo *info, bool qemu, void (*record)(const PciDevice *),
                   const PciDevice *rtl, const bool *ambiguous) {
    uefi_devices = info;
    efi_qemu = qemu;
    record_pci = record;
    rtl8168_pci = rtl;
    rtl8168_ambiguous = ambiguous;
    const PciEcam *range = &info->ecam;
    usize first = (usize)range->first_bus << 20, end = ((usize)range->last_bus + 1) << 20;
    if (range->base + first < PHYS_LOW_LIMIT) panic("PCI ECAM overlaps low memory");
    const u64 flags = PTE_WRITE | PTE_PRESENT | PTE_NX | PTE_UNCACHED;
    vm_set_kernel_slot(3, (u64)ecam_pdpt | PTE_WRITE | PTE_PRESENT);
    ecam_pdpt[0] = (u64)ecam_pd | PTE_WRITE | PTE_PRESENT;
    // The leaf PTE controls whether the BAR mapping is writable.
    ecam_pd[RTL8168_PD_SLOT] = (u64)rtl8168_pt | PTE_WRITE | PTE_PRESENT;
    u32 edge = 0;
    for (usize off = first / LARGE_PAGE * LARGE_PAGE; off < end; off += LARGE_PAGE) {
        u64 physical = range->base + off;
        if (off >= first && end - off >= LARGE_PAGE && physical % LARGE_PAGE == 0) {
            ecam_pd[off / LARGE_PAGE] = physical | flags | PDE_LARGE;
        } else {
            if (edge >= 2) panic("unsupported PCI ECAM alignment");
            u64 *pt = ecam_edge[edge++];
            ecam_pd[off / LARGE_PAGE] = (u64)pt | PTE_WRITE | PTE_PRESENT;
            for (usize p = max_size(first, off); p < min_size(end, off + LARGE_PAGE); p += PAGE)
                pt[(p - off) / PAGE] = (range->base + p) | flags;
        }
    }
    vm_activate_kernel();
    serial_text("kernel: PCI ECAM base=0x");
    console_hex(range->base, 16);
    serial_text(" buses=");
    console_hex(range->first_bus, 2);
    console_byte('-');
    console_hex(range->last_bus, 2);
    console_byte('\n');
    pci_enumerate((volatile u8 *)ECAM_VIRTUAL, range, uefi_record_pci);
}

static volatile u8 *uefi_rtl8168_map(u64 bar, bool write) {
    const PciEcam *range = &uefi_devices->ecam;
    u64 first = range->base + ((u64)range->first_bus << 20);
    u64 end = range->base + (((u64)range->last_bus + 1) << 20);
    if (bar >= (1ull << 32) || !vm_mmio_range(bar, PAGE) || (bar >= first && bar < end)) return 0;
    rtl8168_pt[0] = bar | PTE_PRESENT | PTE_NX | PTE_UNCACHED | (write ? PTE_WRITE : 0);
    __asm__ volatile("invlpg (%0)" :: "r"(RTL8168_VIRTUAL) : "memory");
    return (volatile u8 *)RTL8168_VIRTUAL;
}

static void uefi_rtl8168_unmap(void) {
    rtl8168_pt[0] = 0;
    __asm__ volatile("invlpg (%0)" :: "r"(RTL8168_VIRTUAL) : "memory");
}

void uefi_rtl8168_read(BootRtl8168Info *info) {
    if (info->state != BOOT_RTL8168_PCI_ONLY) return;
#ifdef UEFI_RTL8168_NET
    if (rtl8168_active()) {
        rtl8168_read_registers((const volatile u8 *)RTL8168_VIRTUAL, info);
        return;
    }
#endif
    volatile u8 *mmio = uefi_rtl8168_map(info->bar2, false);
    if (!mmio) { info->state = BOOT_RTL8168_BAD_BAR; return; }
    rtl8168_read_registers(mmio, info);
    uefi_rtl8168_unmap();
}

#ifdef UEFI_RTL8168_TEST
i64 uefi_rtl8168_test(BootRtl8168Load *load) {
    if (!efi_qemu || efi_iommu_pci || uefi_devices->ivrs_present ||
        uefi_devices->other_iommu_present) return BOOT_UNSUPPORTED;
    if (!rtl8168_pci->vendor) return BOOT_NOT_FOUND;
    if (*rtl8168_ambiguous) return BOOT_NO_SPACE;
    BootRtl8168Info info;
    rtl8168_read_pci(rtl8168_pci, &info);
    if (info.state != BOOT_RTL8168_PCI_ONLY && info.state != BOOT_RTL8168_MEM_OFF) return BOOT_RTL8168_TEST_PCI;
    volatile u8 *mmio = uefi_rtl8168_map(info.bar2, true);
    if (!mmio) return BOOT_RTL8168_TEST_PCI;
    i64 result = rtl8168_packet_test(rtl8168_pci, mmio, &info, clock_ns, load);
    uefi_rtl8168_unmap();
    return result;
}
#endif

static void uefi_map_usb(u64 address, usize size, bool write) {
    vm_set_kernel_slot(2, (u64)usb_pdpt | PTE_WRITE | PTE_PRESENT);
    usb_pdpt[0] = (u64)usb_pd | PTE_WRITE | PTE_PRESENT;
    usb_pd[0] = (u64)usb_pt | PTE_WRITE | PTE_PRESENT;
    for (usize i = 0; i < XHCI_LENOVO_APERTURE / PAGE; i++)
        usb_pt[i] = i < size / PAGE ? (address + i * PAGE) |
            (write ? PTE_WRITE : 0) | PTE_PRESENT | PTE_NX | PTE_UNCACHED : 0;
    vm_activate_kernel();
}

#ifdef UEFI_LENOVO_XHCI
static u64 amd_dma_base(const AmdIommu *unit) {
    u32 bus = unit->requester >> 8;
    if (bus < uefi_devices->ecam.first_bus || bus > uefi_devices->ecam.last_bus) return 0;
    PciDevice dev = {.config = (volatile u8 *)(ECAM_VIRTUAL + ((usize)unit->requester << 12))};
    u32 cap = unit->capability;
    u64 base = (u64)pci_read32(&dev, cap + 8) << 32 | (pci_read32(&dev, cap + 4) & ~0x3fffu);
    if ((pci_read32(&dev, 0) & 0xffffu) != 0x1022 || pci_read32(&dev, 8) >> 16 != 0x0806 ||
        (pci_read32(&dev, cap) & 0xffu) != 0x0f || base != unit->base) return 0;
    return base;
}

#ifdef UEFI_AMDVI
static u16 pci_requester(const PciDevice *dev) {
    return (u16)((u16)dev->bus << 8 | (u16)dev->slot << 3 | dev->function);
}

static bool quiesce_requester(const PciDevice *dev) {
    u32 pcie = 0, cap = pci_read32(dev, 0x34) & 0xff;
    for (u32 steps = 0; steps < 48 && cap; steps++) {
        if (cap < 0x40 || cap > 0xfc || cap % 4) return false;
        u32 value = pci_read32(dev, cap);
        if ((value & 0xff) == 0x10) { pcie = cap; break; }
        cap = value >> 8 & 0xff;
    }
    if ((!pcie && !efi_qemu) || pcie > 0xf4) return false;
    if (pcie && pci_read32(dev, pcie + 8) & (1u << 9)) return false; /* Phantom functions */
    for (u32 steps = 0, pos = 0x100; steps < 960 && pos; steps++) {
        if (pos < 0x100 || pos > 0xffc || pos % 4) return false;
        u32 ext = pci_read32(dev, pos);
        if (!ext || ext == 0xffffffffu) break;
        if ((ext & 0xffff) == 0x0f && (pos > 0xff8 || pci_read32(dev, pos + 4) & (1u << 31)))
            return false; /* ATS enabled */
        u32 next = ext >> 20;
        if (next && next <= pos) return false;
        pos = next;
    }
    u16 command = (u16)pci_read32(dev, 4) & (u16)~4u;
    pci_write16(dev, 4, command);
    if ((u16)pci_read32(dev, 4) != command) return false;
    if (!pcie) return true;
    u64 start = clock_ns();
    do {
        if (!(pci_read32(dev, pcie + 8) & (1u << 21))) return true;
        cpu_relax();
    } while (clock_ns() - start < 100000000);
    return false;
}

static const char *check_amd_dma_units(void) {
    const AcpiInfo *info = uefi_devices;
    if (info->other_iommu_present || !info->ivrs_units_valid || info->iommu_count != 1 || iommu_pci_count != 1)
        return "isolation requires one verified AMD-Vi unit";
    enum { APERTURE = 16 * KiB, SLOT = XHCI_LENOVO_APERTURE / PAGE };
    u64 addr = amd_dma_base(&info->iommu[0]);
    u64 ecam_first = info->ecam.base + (u64)info->ecam.first_bus * MiB;
    u64 ecam_end = info->ecam.base + ((u64)info->ecam.last_bus + 1) * MiB;
    if (!addr || !vm_mmio_range(addr, APERTURE) ||
        (addr < ecam_end && ecam_first < addr + APERTURE))
        return "unverified AMD-Vi MMIO aperture";
    if ((!efi_qemu && (!rtl8168_pci->config || lenovo_xhci_count != 1)) ||
        *rtl8168_ambiguous || !uefi_xhci.config)
        return "missing or ambiguous isolation requester";

    extern const u8 __rtl_dma_start[], __rtl_dma_end[], __rtl_tx_start[], __rtl_tx_end[];
    extern const u8 __xhci_dma_start[], __xhci_dma_end[];
    const PciDevice *pci[2] = {&uefi_xhci, rtl8168_pci};
    AmdDmaDevice domain[2] = {
        {pci_requester(pci[0]), 1, {{__xhci_dma_start, __xhci_dma_end, true}}},
        {pci_requester(pci[1]), 2, {{__rtl_dma_start, __rtl_dma_end, true}, {__rtl_tx_start, __rtl_tx_end, false}}},
    };
    usize count = rtl8168_pci->config ? 2 : 1;
    u8 flags = 0;
    for (usize i = 0; i < count; i++) {
        u8 policy;
        if (!acpi_dma_scope(info, domain[i].requester, &policy))
            return "AMD-Vi requester scope, alias, or reserved-memory policy is unsupported";
        flags = policy;
    }
    uefi_map_usb(0, 0, false);
    for (usize i = 0; i < APERTURE / PAGE; i++)
        usb_pt[SLOT + i] = (addr + i * PAGE) | PTE_WRITE | PTE_PRESENT | PTE_NX | PTE_UNCACHED;
    vm_activate_kernel();
    volatile u8 *mmio = (volatile u8 *)(XHCI_VIRTUAL + SLOT * PAGE);
    const char *failure = amdvi_preflight(mmio);
    if (failure) return failure;
    for (usize i = 0; i < count; i++)
        if (!quiesce_requester(pci[i])) return "could not quiesce AMD-Vi requester";
    failure = amdvi_start(mmio, flags, domain, count);
    if (failure) return failure;
    serial_text(count == 2 ? "kernel: AMD-Vi isolates RTL8168H and xHCI; other requesters passthrough\n" :
                             "kernel: AMD-Vi isolates xHCI; other requesters passthrough\n");
    return 0;
}
#else
static const char *check_amd_dma_units(void) {
    const AcpiInfo *info = uefi_devices;
    if (!info->ivrs_present)
        return iommu_pci_count ? "IOMMU is visible without a usable IVRS table" : 0;
    if (!info->ivrs_units_valid || info->iommu_count != iommu_pci_count)
        return "cannot verify AMD-Vi units from IVRS and PCI";
    for (u32 i = 0; i < info->iommu_count; i++) {
        const AmdIommu *unit = &info->iommu[i];
        u64 base = amd_dma_base(unit);
        if (!base || !vm_mmio_range(base, PAGE)) return "AMD-Vi PCI capability or MMIO range does not match IVRS";
        uefi_map_usb(base, PAGE, false);
        u64 control = *(const volatile u64 *)(XHCI_VIRTUAL + 0x18);
        uefi_map_usb(0, 0, false);
        if (control & 1) return "AMD-Vi is active; identity DMA is unsafe";
    }
    return 0;
}
#endif

static const char *check_amd_dma(void) {
    static bool checked;
    static const char *failure;
    if (!checked) {
        failure = check_amd_dma_units();
        checked = true;
    }
    return failure;
}
#endif

#ifdef UEFI_RTL8168_NET
void uefi_rtl8168_net_init(void) {
    if (efi_qemu && !rtl8168_pci->vendor) return;
    const char *failure = 0;
    if (!rtl8168_pci->vendor || *rtl8168_ambiguous) failure = "missing or ambiguous controller";
#ifndef UEFI_AMDVI
    else if (uefi_devices->other_iommu_present || (efi_qemu && (efi_iommu_pci || uefi_devices->ivrs_present)))
        failure = "unsupported IOMMU configuration";
#endif
    else failure = check_amd_dma();
    if (!failure) {
        BootRtl8168Info info;
        rtl8168_read_pci(rtl8168_pci, &info);
        volatile u8 *mmio = 0;
        if (info.state == BOOT_RTL8168_PCI_ONLY || info.state == BOOT_RTL8168_MEM_OFF)
            mmio = uefi_rtl8168_map(info.bar2, true);
        if (!mmio) failure = "unsupported PCI power state or BAR2 layout";
        else {
            i64 status = rtl8168_start(rtl8168_pci, mmio, &info, clock_ns);
            if (!status) {
                net_select_rtl8168();
#ifdef UEFI_RTL8168_MSI
                rtl8168_enable_msi(*lapic_reg(0x20) >> 24);
#endif
                serial_text(net_link() ? "kernel: RTL8168H ready, link up\n" :
                                         "kernel: RTL8168H ready, link down\n");
                return;
            }
            uefi_rtl8168_unmap();
            switch (status) {
            case BOOT_RTL8168_TEST_PCI: failure = "unsupported PCI state or DMA ownership"; break;
            case BOOT_RTL8168_TEST_IDENTITY: failure = "unsupported XID or invalid MAC address"; break;
            case BOOT_RTL8168_TEST_RESET: failure = "controller reset timed out"; break;
            case BOOT_RTL8168_TEST_PHY: failure = "PHY wake or autonegotiation restart failed"; break;
            case BOOT_RTL8168_TEST_STOP: failure = "DMA stop could not be confirmed"; break;
            default: failure = "unexpected startup error"; break;
            }
        }
    }
    serial_text("kernel: RTL8168H unavailable: ");
    serial_text(failure);
    console_byte('\n');
}
#endif

void uefi_keyboard_init(void) {
    boot_uefi_mark(BOOT_USB_START);
    serial_text("kernel: probing USB keyboard\n");
#ifndef UEFI_LENOVO_XHCI
    if (!efi_qemu) {
        serial_text("kernel: USB keyboard unavailable: only QEMU xHCI is supported\n");
        return;
    }
#endif
    if (!uefi_xhci.config) {
        serial_text(efi_qemu ? "kernel: USB keyboard unavailable: QEMU xHCI not found\n" :
                    "kernel: USB keyboard unavailable: AMD 1022:43ef xHCI with Lenovo subsystem not found\n");
        return;
    }
    const char *failure = 0;
#ifdef UEFI_LENOVO_XHCI
    if (!efi_qemu && lenovo_xhci_count != 1) failure = "ambiguous Lenovo xHCI controller";
    else failure = check_amd_dma();
    if (!failure)
        serial_text("kernel: experimental xHCI DMA preflight passed\n");
#endif
    u64 bar = 0;
    usize size = efi_qemu ? XHCI_QEMU_APERTURE : XHCI_LENOVO_APERTURE;
    if (!failure) {
        // Use the firmware assignment for the allowlisted controller without resizing BAR0.
        if (!pci_assigned_memory_bar0(&uefi_xhci, &bar) || bar % size || !vm_mmio_range(bar, size))
            failure = "unsupported xHCI BAR0 assignment";
        else {
            uefi_map_usb(bar, size, true);
#ifdef UEFI_LENOVO_XHCI
            if (!efi_qemu) {
                serial_text("kernel: attempting AMD 1022:43ef xHCI (Lenovo subsystem) at BAR0=0x");
                console_hex(bar, 16);
                console_byte('\n');
            }
#endif
            failure = xhci_keyboard_start(&uefi_xhci, (volatile void *)XHCI_VIRTUAL, size,
                                         *(const volatile u32 *)((usize)LAPIC_BASE + 0x20) >> 24,
                                         XHCI_VECTOR);
        }
    }
    if (failure) {
        serial_text("kernel: USB keyboard unavailable: ");
        serial_text(failure);
        console_byte('\n');
    } else {
        boot_uefi_mark(BOOT_USB_READY);
        serial_text("kernel: USB HID boot keyboard ready\n");
    }
#ifdef UEFI_AMDVI
    amdvi_report_events();
#endif
}

bool uefi_usb_info(BootUsbInfo *out) {
    if (!xhci_keyboard_info(out)) return false;
    out->bus = uefi_xhci.bus;
    out->slot = uefi_xhci.slot;
    out->function = uefi_xhci.function;
    return true;
}
