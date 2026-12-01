#include "kernel.h"
#include "vm.h"

static u32 key[8];
static bool locked;

static u32 rotl(u32 v, u32 n) { return v << n | v >> (32 - n); }

static void quarter(u32 *a, u32 *b, u32 *c, u32 *d) {
    *a += *b; *d = rotl(*d ^ *a, 16);
    *c += *d; *b = rotl(*b ^ *c, 12);
    *a += *b; *d = rotl(*d ^ *a, 8);
    *c += *d; *b = rotl(*b ^ *c, 7);
}

static void chacha20(u32 out[16], const u32 seed[8]) {
    static const u32 constants[] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (u32 i = 0; i < 4; i++) out[i] = constants[i];
    for (u32 i = 0; i < 8; i++) out[i + 4] = seed[i];
    for (u32 i = 12; i < 16; i++) out[i] = 0;
    for (u32 i = 0; i < 10; i++) {
        quarter(out, out + 4, out + 8, out + 12);
        quarter(out + 1, out + 5, out + 9, out + 13);
        quarter(out + 2, out + 6, out + 10, out + 14);
        quarter(out + 3, out + 7, out + 11, out + 15);
        quarter(out, out + 5, out + 10, out + 15);
        quarter(out + 1, out + 6, out + 11, out + 12);
        quarter(out + 2, out + 7, out + 8, out + 13);
        quarter(out + 3, out + 4, out + 9, out + 14);
    }
    for (u32 i = 0; i < 4; i++) out[i] += constants[i];
    for (u32 i = 0; i < 8; i++) out[i + 4] += seed[i];
}

static void wipe(void *data, usize size) {
    volatile u8 *p = data;
    while (size--) *p++ = 0;
}

static void check_chacha20(void) {
    static const u32 zero[8];
    static const u32 expected[16] = {
        0xade0b876, 0x903df1a0, 0xe56a5d40, 0x28bd8653,
        0xb819d2bd, 0x1aed8da0, 0xccef36a8, 0xc70d778b,
        0x7c5941da, 0x8d485751, 0x3fe02477, 0x374ad8b8,
        0xf4b8436a, 0x1ca11815, 0x69b687c3, 0x8665eeb2
    };
    u32 out[16];
    chacha20(out, zero);
    for (u32 i = 0; i < 16; i++)
        if (out[i] != expected[i]) panic("ChaCha20 self-test failed");
}

static bool cpu_entropy(u64 words[4], bool seed) {
    for (u32 i = 0; i < 4; i++) {
        u8 ok = 0;
        for (u32 attempt = 0; attempt < (seed ? 128u : 10u) && !ok; attempt++) {
            if (seed) __asm__ volatile("rdseed %0; setc %1" : "=r"(words[i]), "=qm"(ok) :: "cc");
            else __asm__ volatile("rdrand %0; setc %1" : "=r"(words[i]), "=qm"(ok) :: "cc");
            if (!ok) cpu_relax();
        }
        if (!ok || (!seed && words[i] == ~(u64)0)) return false;
    }
    return words[0] != words[1] || words[0] != words[2] || words[0] != words[3];
}

void random_init(u8 *firmware, bool firmware_ok) {
    check_chacha20();
    u32 max, c, b, d;
    __asm__ volatile("cpuid" : "=a"(max), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    bool seed = false;
    if (max >= 7) {
        __asm__ volatile("cpuid" : "=a"(d), "=b"(b), "=c"(c) : "a"(7), "c"(0) : "rdx");
        seed = (b & (1u << 18)) != 0;
    }
    __asm__ volatile("cpuid" : "=a"(d), "=b"(b), "=c"(c) : "a"(1), "c"(0) : "rdx");
    u64 words[4];
    bool cpu_ok = (seed && cpu_entropy(words, true)) ||
                  ((c & (1u << 30)) && cpu_entropy(words, false));
    if (!cpu_ok && !firmware_ok) panic("no working hardware entropy source");
    const u8 *cpu = (const u8 *)words;
    u8 *bytes = (u8 *)key;
    for (usize i = 0; i < sizeof key; i++)
        bytes[i] = (u8)((cpu_ok ? cpu[i] : 0) ^ (firmware_ok ? firmware[i] : 0));
    wipe(words, sizeof words);
    if (firmware) wipe(firmware, sizeof key);
}

static void random_block(u32 block[16]) {
    while (__atomic_test_and_set(&locked, __ATOMIC_ACQUIRE)) cpu_relax();
    /* Reserve half of each block for rekeying; no output uses the new key bytes. */
    chacha20(block, key);
    for (u32 i = 0; i < 8; i++) key[i] = block[i];
    __atomic_clear(&locked, __ATOMIC_RELEASE);
}

void random_key(u8 dst[16]) {
    u32 block[16];
    random_block(block);
    const u8 *bytes = (const u8 *)(block + 8);
    for (usize i = 0; i < 16; i++) dst[i] = bytes[i];
    wipe(block, sizeof block);
}

i64 random_user(const VmSpace *vm, usize dst, usize len) {
    if (len > BOOT_RANDOM_MAX || !user_range(vm, dst, len, true)) return BOOT_INVALID;
    while (len) {
        u32 block[16];
        usize n = min_size(len, sizeof key);
        random_block(block);
        bool ok = copy_to_user(vm, dst, block + 8, n);
        wipe(block, sizeof block);
        if (!ok) return BOOT_INVALID;
        dst += n;
        len -= n;
    }
    return 0;
}
