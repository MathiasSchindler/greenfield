#include "ramfs.h"

typedef struct RamFile {
    usize name_len, len;
    char name[BOOT_WORD];
    u8 data[BOOT_FILE_MAX];
} RamFile;

static RamFile files[BOOT_FILE_SLOTS];

static usize file_name_len(const char name[BOOT_WORD]) {
    for (usize i = 0; i < BOOT_WORD; i++) {
        char ch = name[i];
        if (!ch) {
            if ((i == 1 && name[0] == '.') ||
                (i == 2 && name[0] == '.' && name[1] == '.')) return 0;
            return i;
        }
        if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z') &&
            !(ch >= '0' && ch <= '9') && ch != '.' && ch != '_' && ch != '-') return 0;
    }
    return 0;
}

static RamFile *find(const char *name, usize len) {
    for (usize i = 0; i < BOOT_FILE_SLOTS; i++) {
        RamFile *f = &files[i];
        if (f->name_len != len) continue;
        usize j = 0;
        while (j < len && f->name[j] == name[j]) j++;
        if (j == len) return f;
    }
    return 0;
}

i64 ram_open(const char name[BOOT_WORD], bool truncate) {
    usize len = file_name_len(name);
    if (!len) return BOOT_INVALID;
    RamFile *f = find(name, len);
    if (!f) {
        for (usize i = 0; i < BOOT_FILE_SLOTS && !f; i++)
            if (!files[i].name_len) f = &files[i];
        if (!f) return BOOT_NO_SPACE;
        for (usize i = 0; i < len; i++) f->name[i] = name[i];
        f->name_len = len;
        f->len = 0;
    }
    if (truncate) f->len = 0;
    return (i64)(f - files) + 1;
}

i64 ram_list(usize slot, char name[BOOT_WORD]) {
    if (slot >= BOOT_FILE_SLOTS) return BOOT_INVALID;
    const RamFile *f = &files[slot];
    for (usize i = 0; i < f->name_len; i++) name[i] = f->name[i];
    name[f->name_len] = 0;
    return (i64)f->name_len;
}

i64 ram_read(BootFile *file) {
    usize len = file_name_len(file->name);
    if (!len) return BOOT_INVALID;
    const RamFile *f = find(file->name, len);
    if (!f) return BOOT_NOT_FOUND;
    for (usize i = 0; i < f->len; i++) file->data[i] = f->data[i];
    return (i64)f->len;
}

i64 ram_store(const BootFile *file, usize len) {
    if (len > BOOT_FILE_MAX) return BOOT_INVALID;
    i64 index = ram_open(file->name, true);
    return index < 0 ? index : ram_write((u32)index, file->data, len);
}

i64 ram_remove(const char name[BOOT_WORD]) {
    usize len = file_name_len(name);
    if (!len) return BOOT_INVALID;
    RamFile *f = find(name, len);
    if (!f) return BOOT_NOT_FOUND;
    f->name_len = 0;
    f->len = 0;
    return 0;
}

i64 ram_write(u32 file, const u8 *bytes, usize len) {
    if (!file || file > BOOT_FILE_SLOTS || !files[file - 1].name_len) return BOOT_INVALID;
    RamFile *f = &files[file - 1];
    if (len > BOOT_FILE_MAX - f->len) return BOOT_NO_SPACE;
    for (usize i = 0; i < len; i++) f->data[f->len + i] = bytes[i];
    f->len += len;
    return (i64)len;
}
