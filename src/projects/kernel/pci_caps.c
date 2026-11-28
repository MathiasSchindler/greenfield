#include "pci.h"

bool pci_capabilities(const PciDevice *dev, u64 *positions) {
    *positions = 0;
    if (!(pci_read32(dev, 4) & (1u << 20))) return true;
    u8 at = (u8)pci_read32(dev, 0x34);
    u64 seen = 0;
    while (at) {
        u64 bit = 1ull << (at / 4);
        if (at < 0x40 || at % 4 || (seen & bit)) return false;
        seen |= bit;
        at = (u8)(pci_read32(dev, at) >> 8);
    }
    *positions = seen;
    return true;
}

u8 pci_capability(const PciDevice *dev, u64 positions, u8 id) {
    while (positions) {
        u8 at = (u8)(4 * (u32)__builtin_ctzll(positions));
        if ((u8)pci_read32(dev, at) == id) return at;
        positions &= positions - 1;
    }
    return 0;
}
