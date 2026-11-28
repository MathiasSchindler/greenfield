#include "uefi_boot.h"
#include "../../projects/kernel/framebuffer.h"

typedef u64 Status;
typedef void *Handle;
typedef unsigned short u16;
typedef struct Guid { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct Header { u64 signature; u32 revision, size, crc, reserved; } Header;

typedef struct BootServices {
    Header header;
    void *raise_tpl, *restore_tpl;
    Status (*allocate_pages)(u32 policy, u32 type, usize pages, u64 *address);
    Status (*free_pages)(u64 address, usize pages);
    Status (*get_memory_map)(usize *size, void *map, usize *key, usize *stride, u32 *version);
    void *before_handle[11];
    Status (*handle_protocol)(Handle handle, const Guid *guid, void **interface);
    void *before_exit[9];
    Status (*exit_boot_services)(Handle image, usize key);
    void *next_monotonic_count;
    Status (*stall)(usize microseconds);
    void *before_locate[8];
    Status (*locate_protocol)(const Guid *guid, void *registration, void **interface);
} BootServices;

typedef struct TextOutput {
    void *reset;
    Status (*output)(struct TextOutput *self, const u16 *text);
} TextOutput;

typedef struct ConfigTable { Guid guid; void *table; } ConfigTable;
typedef struct SystemTable {
    Header header;
    const u16 *vendor;
    u32 revision;
    Handle input_handle;
    void *input;
    Handle output_handle;
    TextOutput *output;
    Handle error_handle;
    TextOutput *error;
    void *runtime;
    BootServices *boot;
    usize count;
    const ConfigTable *tables;
} SystemTable;

typedef struct GraphicsInfo {
    u32 version, width, height, format, masks[4], pitch;
} GraphicsInfo;

typedef struct GraphicsMode {
    u32 max_mode, mode;
    const GraphicsInfo *info;
    usize info_size;
    u64 framebuffer;
    usize framebuffer_size;
} GraphicsMode;

typedef struct Graphics {
    void *query, *set, *blt;
    const GraphicsMode *mode;
} Graphics;

typedef struct Rng {
    void *get_info;
    Status (*get_rng)(struct Rng *self, const Guid *algorithm, usize size, u8 *out);
} Rng;

_Static_assert(__builtin_offsetof(BootServices, handle_protocol) == 152 &&
               __builtin_offsetof(BootServices, exit_boot_services) == 232 &&
               __builtin_offsetof(BootServices, stall) == 248 &&
               __builtin_offsetof(BootServices, locate_protocol) == 320 &&
               __builtin_offsetof(SystemTable, boot) == 96, "x64 UEFI table layout");

typedef void (__attribute__((sysv_abi)) *KernelEntry)(UefiBoot *);
extern const u8 *const payload_base;
extern const usize payload_size;
static UefiBoot handoff;
static _Alignas(8) u8 memory_map[UEFI_MEMORY_MAP_CAPACITY];

static bool guid_equal(const Guid *a, const Guid *b) {
    const u8 *x = (const u8 *)a, *y = (const u8 *)b;
    for (usize i = 0; i < sizeof *a; i++) if (x[i] != y[i]) return false;
    return true;
}

static u64 read_le(const u8 *p, usize n) {
    u64 result = 0;
    for (usize i = 0; i < n; i++) result |= (u64)p[i] << (8 * i);
    return result;
}

static void report(SystemTable *st, const u16 *message) {
    if (st->output) (void)st->output->output(st->output, message);
}

static Status fail(SystemTable *st, const u16 *message) {
    report(st, message);
    if (st->output) (void)st->boot->stall(5000000);
    return (1ull << 63) | 1;
}

static void screen_text(const char *message) {
    for (; *message; message++) framebuffer_byte((u8)*message);
}

static _Noreturn void boot_failed(const char *message, Status status) {
    screen_text(message);
    if (status) {
        static const char digits[] = "0123456789abcdef";
        screen_text(" (EFI status 0x");
        for (u32 i = 0; i < 16; i++) framebuffer_byte((u8)digits[(status >> (60 - 4 * i)) & 15]);
        framebuffer_byte(')');
    }
    framebuffer_byte('\n');
    for (;;) __asm__ volatile("cli; hlt");
}

static KernelEntry load_kernel(BootServices *bs, Status *allocation) {
    const u8 *payload = payload_base;
    usize size = payload_size;
    if (size < 64 || read_le(payload, 7) != 0x010102464c457full ||
        read_le(payload + 16, 8) != 0x00000001003e0002ull ||
        read_le(payload + 52, 2) != 64 || read_le(payload + 54, 2) != 56)
        return 0;
    u64 entry = read_le(payload + 24, 8), ph = read_le(payload + 32, 8);
    usize count = (usize)read_le(payload + 56, 2);
    if (!count || count > 16 || ph < 64 || ph > size || count > (size - ph) / 56) return 0;

    u64 last = UEFI_KERNEL_BASE;
    bool executable_entry = false;
    for (usize i = 0; i < count; i++) {
        const u8 *p = payload + ph + i * 56;
        if (read_le(p, 4) != 1) return 0;
        u64 flags = read_le(p + 4, 4), off = read_le(p + 8, 8);
        u64 addr = read_le(p + 16, 8), bytes = read_le(p + 32, 8), mem = read_le(p + 40, 8);
        if (addr != read_le(p + 24, 8) || addr < last || addr % 4096 ||
            addr >= UEFI_KERNEL_BASE + UEFI_KERNEL_MAX || !mem ||
            mem > UEFI_KERNEL_BASE + UEFI_KERNEL_MAX - addr ||
            off > size || bytes > size - off || bytes > mem || (flags & 3) == 3)
            return 0;
        if ((flags & 1) && entry >= addr && entry - addr < bytes) executable_entry = true;
        last = addr + mem;
    }
    if (!executable_entry) return 0;
    usize pages = (usize)((last - UEFI_KERNEL_BASE + 4095) / 4096);
    u64 base = UEFI_KERNEL_BASE;
    *allocation = bs->allocate_pages(2, 1, pages, &base); /* AllocateAddress, LoaderCode. */
    if (*allocation) return 0;
    if (base != UEFI_KERNEL_BASE) {
        (void)bs->free_pages(base, pages);
        return 0;
    }
    u8 *dest = (u8 *)(usize)base;
    for (usize i = 0; i < pages * 4096; i++) dest[i] = 0;
    for (usize i = 0; i < count; i++) {
        const u8 *p = payload + ph + i * 56;
        const u8 *src = payload + read_le(p + 8, 8);
        dest = (u8 *)(usize)read_le(p + 16, 8);
        usize len = (usize)read_le(p + 32, 8);
        for (usize j = 0; j < len; j++) dest[j] = src[j];
    }
    return (KernelEntry)(usize)entry;
}

Status efi_main(Handle image, SystemTable *st) {
    static const Guid acpi = {0x8868e871, 0xe4f1, 0x11d3, {0xbc,0x22,0x00,0x80,0xc7,0x3c,0x88,0x81}};
    static const Guid gop = {0x9042a9de, 0x23dc, 0x4a38, {0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a}};
    static const Guid rng = {0x3152bca5, 0xeade, 0x433d, {0x86,0x2e,0xc0,0x1c,0xdc,0x29,0x1f,0x44}};
    BootServices *bs = st->boot;
    report(st, L"Greenfield: UEFI loader entered\r\n");
    void *protocol = 0;
    if ((!st->output_handle || bs->handle_protocol(st->output_handle, &gop, &protocol) || !protocol) &&
        (bs->locate_protocol(&gop, 0, &protocol) || !protocol))
        return fail(st, L"Greenfield: graphics output protocol unavailable\r\n");
    const GraphicsMode *mode = ((const Graphics *)protocol)->mode;
    if (!mode || !mode->info || mode->info_size < sizeof *mode->info ||
        !mode->framebuffer || mode->framebuffer % sizeof(u32) || mode->info->format > 1 ||
        mode->info->width < 8 || mode->info->height < 12 || mode->info->pitch < mode->info->width ||
        mode->framebuffer >= (1ull << 47) || mode->framebuffer_size > (1ull << 47) - mode->framebuffer ||
        mode->info->height > mode->framebuffer_size / sizeof(u32) / mode->info->pitch)
        return fail(st, L"Greenfield: unsupported GOP framebuffer\r\n");
    if ((u64)mode->info->pitch * mode->info->height >
        (UEFI_GOP_APERTURE - mode->framebuffer % 4096) / sizeof(u32))
        return fail(st, L"Greenfield: GOP mode exceeds the 64 MiB console aperture\r\n");
    handoff.framebuffer = mode->framebuffer;
    handoff.framebuffer_size = mode->framebuffer_size;
    handoff.width = mode->info->width;
    handoff.height = mode->info->height;
    handoff.pitch = mode->info->pitch;
    handoff.pixel_format = mode->info->format;
    framebuffer_init((volatile u32 *)(usize)handoff.framebuffer, handoff.width, handoff.height, handoff.pitch);
    screen_text("Greenfield: UEFI loader entered\nGreenfield: GOP ready; checking ACPI root\n");

    for (usize i = 0; i < st->count; i++)
        if (guid_equal(&st->tables[i].guid, &acpi)) handoff.rsdp = (usize)st->tables[i].table;
    if (!handoff.rsdp) boot_failed("Greenfield: ACPI 2 RSDP unavailable", 0);

    screen_text("Greenfield: loading kernel at 32 MiB\n");
    Status allocation = 0;
    KernelEntry entry = load_kernel(bs, &allocation);
    if (!entry)
        boot_failed(allocation ? "Greenfield: kernel load address unavailable" :
                                 "Greenfield: invalid embedded kernel ELF", allocation);

    u64 low = UEFI_AP_TRAMPOLINE_MAX;
    if (!bs->allocate_pages(1, UEFI_LOADER_DATA, 1, &low)) { /* AllocateMaxAddress. */
        if (low >= 4096 && low <= UEFI_AP_TRAMPOLINE_MAX - 4095 && !(low % 4096))
            handoff.ap_trampoline = (u32)low;
        else (void)bs->free_pages(low, 1);
    }

    protocol = 0;
    if (!bs->locate_protocol(&rng, 0, &protocol) && protocol) {
        Rng *source = protocol;
        handoff.entropy_available = !source->get_rng(source, 0, sizeof handoff.entropy, handoff.entropy);
    }

    report(st, L"Greenfield: leaving UEFI boot services\r\n");
    screen_text("Greenfield: leaving UEFI boot services\n");
    handoff.map = memory_map;
    for (u32 attempt = 1;; attempt++) {
        usize key, stride, size = sizeof memory_map;
        u32 version;
        Status status = bs->get_memory_map(&size, memory_map, &key, &stride, &version);
        if (status) boot_failed("Greenfield: GetMemoryMap failed", status);
        if (version != 1 || stride < sizeof(UefiMemory) || stride % _Alignof(UefiMemory) ||
            !size || size > sizeof memory_map || size % stride)
            boot_failed("Greenfield: invalid UEFI memory map", 0);
        handoff.map_size = size;
        handoff.descriptor_size = stride;
        status = bs->exit_boot_services(image, key);
        if (!status) {
            screen_text("Greenfield: boot services exited; entering kernel\n");
            entry(&handoff);
            boot_failed("Greenfield: kernel entry returned", 0);
        }
        /* Retry only for a stale map key. */
        if (status != ((1ull << 63) | 2) || attempt == 4)
            boot_failed("Greenfield: ExitBootServices failed", status);
    }
}
