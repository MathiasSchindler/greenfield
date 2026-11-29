#include "acpi.h"

const UefiMemory *uefi_memory_at(const UefiBoot *boot, usize offset) {
    return (const UefiMemory *)(boot->map + offset);
}

static const u8 *acpi_range(const UefiBoot *boot, u64 address, usize size) {
    if (!address || address >= (1ull << 47) || !size) return 0;
    for (usize i = 0; i < boot->map_size; i += boot->descriptor_size) {
        const UefiMemory *m = uefi_memory_at(boot, i);
        if (m->type != UEFI_ACPI_RECLAIM && m->type != UEFI_ACPI_NVS) continue;
        if (address < m->physical || m->pages > ((u64)-1 >> 12)) continue;
        u64 offset = address - m->physical, bytes = m->pages << 12;
        if (offset <= bytes && size <= bytes - offset) return (const u8 *)(usize)address;
    }
    return 0;
}

static u32 le32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static u16 le16(const u8 *p) { return (u16)(p[0] | (u16)p[1] << 8); }

static u64 le64(const u8 *p) { return le32(p) | (u64)le32(p + 4) << 32; }

static bool sig(const u8 *p, const char *name, usize n) {
    for (usize i = 0; i < n; i++) if (p[i] != (u8)name[i]) return false;
    return true;
}

static bool checksum(const u8 *p, usize size) {
    u8 sum = 0;
    for (usize i = 0; i < size; i++) sum = (u8)(sum + p[i]);
    return sum == 0;
}

static const u8 *sdt(const UefiBoot *boot, u64 address, usize *size) {
    const u8 *p = acpi_range(boot, address, 36);
    if (!p) return 0;
    *size = le32(p + 4);
    if (*size < 36 || *size > 1024 * 1024) return 0;
    p = acpi_range(boot, address, *size);
    return p && checksum(p, *size) ? p : 0;
}

static bool madt_cpu(AcpiInfo *info, u32 apic_id) {
    u32 kept = info->cpus < BOOT_MAX_CPUS ? info->cpus : BOOT_MAX_CPUS;
    for (u32 i = 0; i < kept; i++) if (info->apic_ids[i] == apic_id) return false;
    if (kept < BOOT_MAX_CPUS) info->apic_ids[kept] = apic_id;
    info->cpus++;
    return true;
}

static bool madt(const u8 *p, usize len, AcpiInfo *info) {
    /* Online Capable without Enabled requires CPU hotplug support. */
    enum { MADT_CPU_ENABLED = 1 };
    if (len < 44) return false;
    for (usize at = 44; at < len;) {
        if (len - at < 2) return false;
        usize entry = p[at + 1];
        if (entry < 2 || entry > len - at) return false;
        switch (p[at]) {
        case 0:
            if (entry != 8) return false;
            if ((le32(p + at + 4) & MADT_CPU_ENABLED) && !madt_cpu(info, p[at + 3])) return false;
            break;
        case 1:
            if (entry != 12 || info->io_apics == sizeof info->io_apic / sizeof *info->io_apic)
                return false;
            info->io_apic[info->io_apics++] = (AcpiIoApic){le32(p + at + 4), le32(p + at + 8)};
            break;
        case 2: {
            if (entry != 10 || p[at + 2] || p[at + 3] >= 16) return false;
            AcpiIsaIrq *irq = &info->isa[p[at + 3]];
            u16 flags = (u16)(p[at + 8] | (u16)p[at + 9] << 8);
            if (irq->present || flags > 15 || (flags & 3) == 2 || (flags >> 2) == 2) return false;
            *irq = (AcpiIsaIrq){le32(p + at + 4), flags, true};
            break;
        }
        case 9:
            if (entry != 16) return false;
            if ((le32(p + at + 8) & MADT_CPU_ENABLED) && !madt_cpu(info, le32(p + at + 4))) return false;
            break;
        }
        at += entry;
    }
    return info->cpus != 0;
}

static bool mcfg(const u8 *p, usize len, AcpiInfo *info) {
    if (len < 60 || (len - 44) % 16) return false;
    for (usize at = 44; at < len; at += 16) {
        u64 base = le64(p + at);
        u32 segment = (u32)p[at + 8] | (u32)p[at + 9] << 8;
        u32 first = p[at + 10], last = p[at + 11];
        if (!base || base % (1024 * 1024) || first > last ||
            base > (1ull << 52) - ((u64)last + 1) * 1024 * 1024) return false;
        if (segment) continue;
        if (info->ecam.base) return false;
        info->ecam = (PciEcam){base, first, last};
    }
    return info->ecam.base != 0;
}

static bool ivrs_units(const u8 *p, usize len, AcpiInfo *info) {
    for (usize at = 48; at < len;) {
        const u8 *block = p + at;
        if (len - at < 4) return false;
        usize length = (usize)block[2] | (usize)block[3] << 8;
        if (length < 4 || length > len - at) return false;
        at += length;
        u8 type = block[0];
        if (type >= 0x20 && type <= 0x22) {
            if (length < 32) return false;
            continue;
        }
        if (type != 0x10 && type != 0x11 && type != 0x40) return false;
        if (length < (type == 0x10 ? 24u : 40u) || block[16] || block[17]) return false;
        AmdIommu unit = {
            .base = le64(block + 8),
            .requester = (u16)(block[4] | (u16)block[5] << 8),
            .capability = (u16)(block[6] | (u16)block[7] << 8),
        };
        if (!unit.base || unit.base % 16384 || unit.capability < 0x40 ||
            unit.capability > 0xf4 || unit.capability % 4) return false;
        u32 i = 0;
        for (; i < info->iommu_count; i++) {
            if (info->iommu[i].requester == unit.requester) {
                if (info->iommu[i].base != unit.base || info->iommu[i].capability != unit.capability)
                    return false;
                break;
            }
            if (info->iommu[i].base == unit.base) return false;
        }
        if (i == info->iommu_count) {
            if (i == sizeof info->iommu / sizeof info->iommu[0]) return false;
            info->iommu[info->iommu_count++] = unit;
        }
    }
    return info->iommu_count != 0;
}

static bool dmar_units(const u8 *p, usize len, AcpiInfo *info) {
    if (len < 48 || p[36] < 31 || p[36] >= 64) return false;
    u32 count = 0;
    for (usize at = 48; at < len;) {
        if (len - at < 4) return false;
        const u8 *block = p + at;
        usize length = le16(block + 2);
        if (length < 4 || length > len - at) return false;
        at += length;
        if (le16(block) != 0) continue;
        if (length < 16 || count == sizeof info->dmar / sizeof *info->dmar) return false;
        DmarUnit unit = {.base = le64(block + 8), .segment = le16(block + 6), .include_all = (block[4] & 1) != 0};
        if (!unit.base || unit.base % 4096 || unit.base >= (1ull << 52)) return false;
        for (u32 i = 0; i < count; i++) {
            const DmarUnit *other = &info->dmar[i];
            if (other->base == unit.base || (other->segment == unit.segment && other->include_all && unit.include_all))
                return false;
        }
        for (usize scope = 16; scope < length;) {
            if (length - scope < 2) return false;
            usize size = block[scope + 1];
            if (size < 8 || size % 2 || size > length - scope) return false;
            for (usize path = scope + 6; path < scope + size; path += 2)
                if (block[path] >= 32 || block[path + 1] >= 8) return false;
            scope += size;
        }
        info->dmar[count++] = unit;
    }
    if (!count) return false;
    info->dmar_count = count;
    info->dmar_address_bits = (u8)(p[36] + 1);
    info->dmar_interrupt_remapping = (p[37] & 1) != 0;
    return true;
}

#ifdef UEFI_AMDVI
bool acpi_dma_scope(const AcpiInfo *info, u16 requester, u8 *flags) {
    bool found = false;
    for (usize at = 48; at < info->ivrs_size;) {
        const u8 *block = info->ivrs + at;
        usize end = le16(block + 2);
        at += end;
        if (block[0] >= 0x20 && block[0] <= 0x22) return false;
        bool covered = false, range = false, alias = false;
        u16 first = 0, target = 0;
        for (usize pos = block[0] == 0x10 ? 24 : 40; pos < end;) {
            const u8 *entry = block + pos;
            u8 type = entry[0];
            usize size = type < 0x40 ? 4 : 8;
            if (size > end - pos) return false;
            pos += size;
            u16 id = le16(entry + 1);
            if (range && type != 0 && type != 0x40 && type != 4) return false;
            switch (type) {
            case 0: case 0x40: break;
            case 1: covered = true; break;
            case 2: case 0x46: covered |= requester == id; break;
            case 3: case 0x43: case 0x47:
                first = id;
                range = true;
                alias = type == 0x43;
                target = alias ? le16(entry + 5) : 0;
                break;
            case 4:
                if (!range || id < first || (alias && (requester == target ||
                    (requester >= first && requester <= id)))) return false;
                covered |= !alias && requester >= first && requester <= id;
                range = false;
                break;
            case 0x42:
                if (requester == id || requester == le16(entry + 5)) return false;
                break;
            case 0x48:
                if (requester == le16(entry + 5)) return false;
                break;
            default: return false;
            }
        }
        if (!covered || range || (found && (*flags & 15u) != (block[1] & 15u))) return false;
        *flags = block[1];
        found = true;
    }
    return found;
}
#endif

bool acpi_discover(const UefiBoot *boot, AcpiInfo *info) {
    const u8 *p = acpi_range(boot, boot->rsdp, 36);
    if (!p || !sig(p, "RSD PTR ", 8) || p[15] < 2 || !checksum(p, 20)) return false;
    usize len = le32(p + 20);
    if (len < 36 || len > 4096) return false;
    p = acpi_range(boot, boot->rsdp, len);
    if (!p || !checksum(p, len)) return false;
    p = sdt(boot, le64(p + 24), &len);
    if (!p || !sig(p, "XSDT", 4) || (len - 36) % 8) return false;
    for (usize i = 36; i < len; i += 8) {
        u64 addr = le64(p + i);
        const u8 *head = acpi_range(boot, addr, 36);
        if (!head) continue;
        bool is_dmar = sig(head, "DMAR", 4);
        if (is_dmar || sig(head, "VIOT", 4)) info->other_iommu_present = true;
        bool is_madt = sig(head, "APIC", 4), is_mcfg = sig(head, "MCFG", 4);
        bool is_ivrs = sig(head, "IVRS", 4), is_fadt = sig(head, "FACP", 4);
        if (!is_madt && !is_mcfg && !is_ivrs && !is_dmar && !is_fadt) continue;
        usize size;
        const u8 *table = sdt(boot, addr, &size);
        if (is_fadt) {
            if (table && size >= 129 && (le32(table + 112) & (1u << 10)) &&
                table[116] == 1 && table[117] == 8 && !table[118] && table[119] <= 1) {
                u64 port = le64(table + 120);
                if (port && port <= 65535) {
                    info->reset_port = (u16)port;
                    info->reset_value = table[128];
                }
            }
            continue;
        }
        if (is_ivrs) {
            info->ivrs_valid = !info->ivrs_present && table && size >= 48;
            info->ivrs_units_valid = info->ivrs_valid && ivrs_units(table, size, info);
#ifdef UEFI_AMDVI
            if (info->ivrs_units_valid && size <= sizeof info->ivrs) {
                for (usize j = 0; j < size; j++) info->ivrs[j] = table[j];
                info->ivrs_size = size;
            }
#endif
            info->ivrs_present = true;
            continue;
        }
        if (is_dmar) {
            info->dmar_valid = !info->dmar_present && table && dmar_units(table, size, info);
            if (!info->dmar_valid) info->dmar_count = 0;
            info->dmar_present = true;
            continue;
        }
        if (!table || !(is_madt ? madt(table, size, info) : mcfg(table, size, info))) return false;
    }
    return info->cpus != 0 && info->ecam.base;
}
