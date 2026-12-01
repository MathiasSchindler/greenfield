#ifndef GREENFIELD_KERNEL_VM_H
#define GREENFIELD_KERNEL_VM_H

#include "elf.h"
#include "kernel_boot.h"

enum { PHYS_LOW_LIMIT = 64 * 1024 * 1024, VM_REGIONS = 4096 };
enum { AP_STACK_SIZE = 16 * 1024 };
#define PHYS_LIMIT (64ull << 30)
#define PTE_PRESENT (1ull << 0)
#define PTE_WRITE (1ull << 1)
#define PTE_UNCACHED ((1ull << 3) | (1ull << 4))
#define PDE_LARGE (1ull << 7)
#define PTE_NX (1ull << 63)
#define PTE_ADDR 0x000ffffffffff000ull

typedef struct Region {
    usize start, size;
} Region;
enum { REGIONS_PER_PAGE = PAGE / sizeof(Region) };

typedef struct VmSpace {
    u64 *root, *pdpt, *pd, *pt, *args;
    usize user_pages, shared_size, reserved_size, region_count;
    Region *regions[VM_REGIONS / REGIONS_PER_PAGE];
    Region sealed;
    u32 active_cpus;
    bool reservation_lock;
    bool *mapping_lock;
} VmSpace;

struct Cpu;
void pages_init(u32 info);
void paging_init(void);
void vm_enable_page_caches(void);
bool vm_ap_stack(u32 slot, usize *syscall, usize *trap);
void check_page_reuse(void);
bool vm_all_pages_reclaimed(void);
BootMemInfo vm_memory_info(void);
bool vm_mmio_range(usize start, usize size);
bool vm_trampoline_usable(void);
void vm_set_low_page(usize addr, u64 pte);
void vm_set_kernel_slot(usize slot, u64 pte);
void vm_set_kernel_pdpt_slot(usize slot, u64 pte);
void map_kernel(const u8 *start, const u8 *end, u64 flags);
usize vm_kernel_root(void);
void vm_activate_kernel(void);
#ifdef GREENFIELD_UEFI
void *vm_reserve_low_pages(usize pages);
#endif
#ifdef GREENFIELD_UEFI
#include "uefi_boot.h"
typedef struct UefiRam {
    usize pages, high_pages, first, end;
} UefiRam;
UefiRam uefi_memory_init(const UefiBoot *boot);
#endif

u64 *page_try_alloc(void);
u64 *vm_alloc_dma_pages(usize pages);
void vm_release_dma_pages(u64 *page, usize pages, bool stopped);
u64 *vm_permanent_page(void);
void page_free(u64 *page);
void vm_activate(const VmSpace *s);
void vm_switch_space(struct Cpu *cpu, VmSpace *space);
i64 vm_load(VmSpace *s, const u8 *image, const u8 *end, usize *entry);
void vm_destroy(VmSpace *s);
void *vm_alloc_args(VmSpace *s);
bool user_range(const VmSpace *s, usize start, usize len, bool write);
bool user_read32(const VmSpace *s, usize src, u32 *out);
bool user_fixed_word(const VmSpace *s, usize addr);
bool user_read_fixed32(const VmSpace *s, usize src, u32 *out);
bool vm_user_entry(const VmSpace *s, usize ip);
usize vm_thread_stack(VmSpace *s, u32 slot);
#ifdef UEFI_RTL8168_TX_SG
bool user_image_readonly(const VmSpace *s, usize start, usize len);
#endif
bool copy_from_user(const VmSpace *s, void *dst, usize src, usize len);
bool copy_to_user(const VmSpace *s, usize dst, const void *src, usize len);
void user_copy_check(void);
void random_init(u8 *firmware, bool firmware_ok);
void random_key(u8 dst[16]);
i64 random_user(const VmSpace *s, usize dst, usize len);
usize user_physical(const VmSpace *s, usize addr);
i64 vm_reserve_range(VmSpace *s, usize size);
i64 vm_change(VmSpace *s, bool may_net, u64 op, usize start, usize size);
bool vm_seal(VmSpace *s, usize start, usize size);
void vm_unseal(VmSpace *s);
bool vm_share_snapshot(VmSpace *worker, const VmSpace *source);

#endif
