#include "vm.h"
#include <stdio.h>
#include <stdlib.h>

_Noreturn void panic(const char *message) {
    fprintf(stderr, "UEFI memory fixture: %s\n", message);
    exit(1);
}

int main(void) {
    static UefiMemory map[UEFI_MEMORY_MAP_CAPACITY / sizeof(UefiMemory)];
    usize count = sizeof map / sizeof map[0];
    const usize start = 4ull * GiB;
    for (usize i = 0; i < count; i++) {
        map[i].type = UEFI_CONVENTIONAL_MEMORY;
        map[i].physical = start + i * 2 * PAGE;
        map[i].pages = 1;
    }
    UefiBoot boot = {.map = (const u8 *)map, .map_size = sizeof map, .descriptor_size = sizeof map[0]};
    UefiRam ram = uefi_memory_init(&boot);
    if (ram.pages != count || ram.high_pages != count || ram.first != start ||
        ram.end != start + (2 * count - 1) * PAGE)
        panic("fragmented high-memory descriptors were lost");
    puts("PASS: UEFI accepts a full handoff map of nonadjacent high-memory ranges");
    return 0;
}
