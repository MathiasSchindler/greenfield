#ifndef GREENFIELD_KERNEL_ACPI_H
#define GREENFIELD_KERNEL_ACPI_H

#include "uefi_boot.h"
#include "pci.h"
#include "kernel_boot.h"

typedef struct AmdIommu {
    u64 base;
    u16 requester, capability;
} AmdIommu;

typedef struct DmarUnit {
    u64 base;
    u16 segment;
    bool include_all;
} DmarUnit;

typedef struct AcpiIoApic {
    u32 base, gsi;
} AcpiIoApic;

typedef struct AcpiIsaIrq {
    u32 gsi;
    u16 flags;
    bool present;
} AcpiIsaIrq;

typedef struct AcpiInfo {
    u32 cpus, io_apics;
    u32 apic_ids[BOOT_MAX_CPUS];
    AcpiIoApic io_apic[4];
    AcpiIsaIrq isa[16];
    PciEcam ecam;
    bool ivrs_present, ivrs_valid, ivrs_units_valid, other_iommu_present;
    u32 iommu_count;
    AmdIommu iommu[4];
    bool dmar_present, dmar_valid, dmar_interrupt_remapping;
    u8 dmar_address_bits;
    u32 dmar_count;
    DmarUnit dmar[8];
#ifdef UEFI_AMDVI
    usize ivrs_size;
    u8 ivrs[4096];
#endif
    u16 reset_port;
    u8 reset_value;
} AcpiInfo;

const UefiMemory *uefi_memory_at(const UefiBoot *boot, usize offset);
bool acpi_discover(const UefiBoot *boot, AcpiInfo *info);
#ifdef UEFI_AMDVI
bool acpi_dma_scope(const AcpiInfo *info, u16 requester, u8 *flags);
#endif

#endif
