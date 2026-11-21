#include "elf.h"

static u32 elf_u16(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8;
}

static u32 elf_u32(const u8 *p) {
    return elf_u16(p) | elf_u16(p + 2) << 16;
}

static usize elf_u64(const u8 *p) {
    return elf_u32(p) | (usize)elf_u32(p + 4) << 32;
}

bool elf_decode(const u8 *bytes, usize size, ElfProgram *program) {
    enum { EHDR = 64, PHDR = 56, PT_LOAD = 1, PF_X = 1, PF_W = 2, PF_R = 4 };
    if (size < EHDR || elf_u32(bytes) != 0x464c457fu ||
        bytes[4] != 2 || bytes[5] != 1 || bytes[6] != 1 ||
        elf_u16(bytes + 16) != 2 || elf_u16(bytes + 18) != 62 ||
        elf_u32(bytes + 20) != 1 || elf_u16(bytes + 52) != EHDR ||
        elf_u16(bytes + 54) != PHDR)
        return false;
    usize off = elf_u64(bytes + 32), count = elf_u16(bytes + 56);
    if (off < EHDR || off > size || !count || count > ELF_SEGMENTS || count > (size - off) / PHDR)
        return false;

    program->entry = elf_u64(bytes + 24);
    program->count = 0;
    bool entry_valid = false;
    for (usize i = 0; i < count; i++) {
        const u8 *p = bytes + off + i * PHDR;
        u32 type = elf_u32(p), flags = elf_u32(p + 4);
        if (type == 0) continue;
        if (type != PT_LOAD || (flags & ~7u) || !(flags & PF_R) || (flags & 3u) == 3u)
            return false;
        ElfLoad seg = {.addr = elf_u64(p + 16), .off = elf_u64(p + 8),
                       .filesz = elf_u64(p + 32), .memsz = elf_u64(p + 40),
                       .write = (flags & PF_W) != 0, .exec = (flags & PF_X) != 0};
        if (elf_u64(p + 48) != PAGE || seg.addr < USER_IMAGE || seg.addr >= USER_LIMIT ||
            seg.addr % PAGE || seg.off % PAGE || !seg.memsz || seg.memsz > USER_LIMIT - seg.addr ||
            seg.off > size || seg.filesz > size - seg.off || seg.filesz > seg.memsz)
            return false;
        for (usize j = 0; j < program->count; j++) {
            const ElfLoad *prior = &program->load[j];
            // Both starts are page-aligned, so byte-range overlap also detects shared pages.
            if (seg.addr < prior->addr + prior->memsz && prior->addr < seg.addr + seg.memsz)
                return false;
        }
        if (seg.exec && program->entry >= seg.addr && program->entry - seg.addr < seg.filesz)
            entry_valid = true;
        program->load[program->count++] = seg;
    }
    return entry_valid;
}
