#include "pc.h"

enum {
    PAGE = 4096, LARGE_PAGE = 2 * MiB, PML4 = 0x1000, PDPT = 0x2000, PD = 0x3000,
    PARAMS = 0x9000, COMMAND = 0xa000, GDT = 0xb000, STACK = 0x80000, LOW_END = 0x9fc00,
    SETUP_HEADER = 0x1f1, SETUP_END_BYTE = 0x201, HdrS = 0x202, INIT_SIZE = 0x260, E820 = 0x2d0,
};

bool linux_bzimage(const u8 *image, usize bytes) {
    return bytes >= HdrS + 4 && little_get(image + 0x1fe, 2) == 0xaa55 &&
        !memcmp(image + HdrS, "HdrS", 4);
}

static void e820(u8 *p, u64 start, u64 size, u32 type) {
    little_put(p, 8, start);
    little_put(p + 8, 8, size);
    little_put(p + 16, 4, type);
}

static void identity_tables(u8 *ram, usize size) {
    memset(ram + PML4, 0, 3 * PAGE);
    little_put(ram + PML4, 8, PDPT | 3);
    little_put(ram + PDPT, 8, PD | 3);
    for (usize offset = 0; offset < size; offset += LARGE_PAGE)
        little_put(ram + PD + offset / LARGE_PAGE * 8, 8, offset | 0x83);
}

static void acpi_checksum(u8 *table, u32 length, u32 offset) {
    u8 sum = 0;
    for (u32 i = 0; i < length; i++) sum = (u8)(sum + table[i]);
    table[offset] = (u8)(0u - sum);
}

static void acpi_header(u8 *table, const char *signature, u32 length, u8 revision) {
    memcpy(table, signature, 4);
    little_put(table + 4, 4, length);
    table[8] = revision;
    memcpy(table + 10, "GRNFLD", 6);
    memcpy(table + 16, "EMU APIC", 8);
    memcpy(table + 28, "GRNF", 4);
}

void linux_apic_tables(X86 *x, u8 cpus) {
    enum {
        TABLES = 0x9e000, ROOT = TABLES + 0x40, MADT = TABLES + 0x80,
        FADT = TABLES + 0x200, DSDT = TABLES + 0x340,
    };
    _Static_assert(MADT + 56 + 8 * PC_MAX_CPUS <= FADT && FADT + 276 <= DSDT,
                   "ACPI tables do not overlap at maximum CPU count");
    u8 *r = x->ram + TABLES, *root = x->ram + ROOT, *madt = x->ram + MADT;
    u8 *fadt = x->ram + FADT, *dsdt = x->ram + DSDT;
    static const u8 s5[] = {0x08, '_', 'S', '5', '_', 0x12, 6, 2, 0x0a, ACPI_S5, 0x0a, ACPI_S5};
    memset(r, 0, PAGE);
    memcpy(r, "RSD PTR ", 8);
    memcpy(r + 9, "GRNFLD", 6);
    r[15] = 2;
    little_put(r + 20, 4, 36);
    little_put(r + 24, 8, ROOT);
    acpi_checksum(r, 20, 8);
    acpi_checksum(r, 36, 32);
    acpi_header(root, "XSDT", 52, 1);
    little_put(root + 36, 8, MADT);
    little_put(root + 44, 8, FADT);
    acpi_checksum(root, 52, 9);
    u32 madt_length = 56u + 8u * cpus;
    acpi_header(madt, "APIC", madt_length, 1);
    little_put(madt + 36, 4, 0xfee00000);
    little_put(madt + 40, 4, 1); // PC/AT-compatible dual PIC.
    for (u8 id = 0; id < cpus; id++) {
        u8 *entry = madt + 44 + 8 * id;
        entry[1] = 8;
        entry[2] = entry[3] = id;
        little_put(entry + 4, 4, 1);
    }
    u8 *router = madt + 44 + 8 * cpus;
    router[0] = 1;
    router[1] = 12;
    router[2] = (u8)(cpus == 1 ? 0 : cpus);
    little_put(router + 4, 4, X86_IOAPIC_BASE);
    acpi_checksum(madt, madt_length, 9);
    acpi_header(fadt, "FACP", 276, 5);
    little_put(fadt + 40, 4, DSDT);
    little_put(fadt + 46, 2, 9); // SCI; the minimal board generates no ACPI runtime events.
    little_put(fadt + 56, 4, ACPI_PM_EVT);
    little_put(fadt + 64, 4, ACPI_PM_CTL);
    fadt[88] = 4;
    fadt[89] = 2;
    little_put(fadt + 140, 8, DSDT);
    acpi_checksum(fadt, 276, 9);
    acpi_header(dsdt, "DSDT", 36 + sizeof s5, 2);
    memcpy(dsdt + 36, s5, sizeof s5);
    acpi_checksum(dsdt, 36 + sizeof s5, 9);

    u8 *p = x->ram + PARAMS;
    little_put(p + 0x70, 8, TABLES);
    e820(p + E820, 0, TABLES, 1);
    e820(p + E820 + 20, TABLES, PAGE, 3);
    e820(p + E820 + 40, TABLES + PAGE, MiB - TABLES - PAGE, 2);
    e820(p + E820 + 60, MiB, x->ram_size - MiB, 1);
    p[0x1e8] = 4;
    x->apic.advertised = true;
}

const char *linux_load(X86 *x, u8 *ram, usize ram_size, const u8 *image, usize bytes,
                      const u8 *initrd, usize initrd_bytes, const char *command) {
    if (ram_size < 16 * MiB || ram_size > GiB || ram_size % LARGE_PAGE)
        return "Linux RAM must be 16..1024 MiB in 2 MiB units";
    if (bytes < INIT_SIZE + 4 || !linux_bzimage(image, bytes))
        return "missing or truncated Linux bzImage setup header";
    usize header_end = HdrS + image[SETUP_END_BYTE];
    if (header_end < INIT_SIZE + 4 || header_end > bytes || header_end > E820 ||
        little_get(image + 0x206, 2) < 0x20c || !(image[0x211] & 1) || !(image[0x236] & 1))
        return "need a protocol 2.12+ bzImage with a 64-bit entry";
    usize setup = (usize)(image[SETUP_HEADER] ? image[SETUP_HEADER] : 4) + 1;
    setup *= 512;
    if (setup < header_end || setup > bytes || bytes - setup <= 0x200)
        return "truncated Linux protected-mode payload";
    usize payload = bytes - setup;
    u64 align = little_get(image + 0x230, 4);
    if (!image[0x234] || align < PAGE || !power_of_two(align))
        return "need a relocatable Linux kernel with a valid load alignment";
    u64 base = little_get(image + 0x258, 8), extent = little_get(image + INIT_SIZE, 4);
    if (base < MiB || (base & (align - 1)) || base >= ram_size ||
        extent < payload || extent > ram_size - base)
        return "Linux preferred load and initialization range does not fit guest RAM";

    usize cmd_bytes = 0, cmd_max = min_size(little_get(image + 0x238, 4), PAGE - 1);
    while (cmd_bytes <= cmd_max && command[cmd_bytes]) cmd_bytes++;
    if (cmd_bytes > cmd_max) return "Linux command line exceeds the supported length";
    u64 initrd_base = 0;
    if (initrd_bytes) {
        u64 top = min_size(ram_size, little_get(image + 0x22c, 4) + 1);
        if (initrd_bytes > top) return "Linux initrd exceeds guest RAM or kernel address limit";
        initrd_base = (top - initrd_bytes) & ~(u64)(PAGE - 1);
        if (initrd_base < base + extent) return "Linux initrd overlaps the kernel initialization range";
    }

    memcpy(ram + base, image + setup, payload);
    if (initrd_bytes) memcpy(ram + initrd_base, initrd, initrd_bytes);
    memcpy(ram + COMMAND, command, cmd_bytes + 1);
    u8 *p = ram + PARAMS;
    memset(p, 0, PAGE);
    memcpy(p + SETUP_HEADER, image + SETUP_HEADER, header_end - SETUP_HEADER);
    p[0x210] = 0xff;
    little_put(p + 0x214, 4, base);
    little_put(p + 0x218, 4, initrd_base);
    little_put(p + 0x21c, 4, initrd_bytes);
    little_put(p + 0x228, 4, COMMAND);
    p[6] = 3; p[7] = 80; p[0xe] = 25; p[0xf] = 0x22; // 80x25 VGA text.
    little_put(p + 0x1e0, 4, (ram_size - MiB) / KiB);
    p[0x1e8] = 3;
    e820(p + E820, 0, LOW_END, 1);
    e820(p + E820 + 20, LOW_END, MiB - LOW_END, 2);
    e820(p + E820 + 40, MiB, ram_size - MiB, 1);
    identity_tables(ram, ram_size);
    memset(ram + GDT, 0, 16);
    little_put(ram + GDT + 16, 8, 0x00af9b000000ffffull);
    little_put(ram + GDT + 24, 8, 0x00cf93000000ffffull);
    x86_init(x, ram, ram_size, (u32)(base + 0x200));
    x->mode64 = true;
    x->cr0 = 0x80010011;
    x->cr3 = PML4;
    x->cr4 = 0x20;
    x->efer = 0x500;
    x->gdt = GDT;
    x->gdt_limit = 31;
    x->seg[X86_CS] = 0x10;
    x->seg[X86_DS] = x->seg[X86_ES] = x->seg[X86_SS] = 0x18;
    x->gpr[X86_SI] = PARAMS;
    x->gpr[X86_SP] = STACK;
    return 0;
}
