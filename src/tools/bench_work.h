#ifndef GREENFIELD_BENCH_WORK_H
#define GREENFIELD_BENCH_WORK_H

static inline void escape(const void *p) {
    __asm__ volatile("" : : "r"(p) : "memory");
}

static inline u64 mix(u64 x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static inline u64 compute(usize index, u32 work) {
    u64 x = (u64)index + 0x9e3779b97f4a7c15ull;
    for (u32 j = 0; j < work; j++) x = mix(x + j);
    return x;
}

#endif
