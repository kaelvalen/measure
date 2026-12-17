/*
 * test_kernels.c — Native benchmark kernels for verifying measure-core
 *
 * Signature matches measure_bench_fn: uint64_t fn(uint64_t arg)
 */
#include <stdint.h>

/* Identical kernels for A/A calibration */
uint64_t kernel_identical_a(uint64_t n) {
    uint64_t acc = 0x9e3779b97f4a7c15ULL;
    uint64_t count = (n > 0) ? n : 128;
    for (uint64_t i = 0; i < count; ++i) {
        acc = (acc * 6364136223846793005ULL) ^ (i + 0x100000001b3ULL);
    }
    return acc;
}

uint64_t kernel_identical_b(uint64_t n) {
    uint64_t acc = 0x9e3779b97f4a7c15ULL;
    uint64_t count = (n > 0) ? n : 128;
    for (uint64_t i = 0; i < count; ++i) {
        acc = (acc * 6364136223846793005ULL) ^ (i + 0x100000001b3ULL);
    }
    return acc;
}

/* Clear real performance difference: 2x fewer serial dependency rounds */
uint64_t kernel_hash_slow(uint64_t n) {
    uint64_t x = n ^ 0xdeadbeefcafebabeULL;
    uint64_t count = (n > 0) ? n : 256;
    for (uint64_t i = 0; i < count * 2; ++i) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        x *= 2685821657736338717ULL;
    }
    return x;
}

uint64_t kernel_hash_fast(uint64_t n) {
    uint64_t x = n ^ 0xdeadbeefcafebabeULL;
    uint64_t count = (n > 0) ? n : 256;
    for (uint64_t i = 0; i < count; ++i) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        x *= 2685821657736338717ULL;
    }
    return x;
}

/* Branch-heavy (unpredictable streaming PRNG branch) vs branchless equivalent */
static uint64_t g_branch_state_a = 0x123456789abcdef1ULL;
static uint64_t g_branch_state_b = 0x123456789abcdef1ULL;

uint64_t kernel_branchy(uint64_t n) {
    uint64_t s = g_branch_state_a ^ (n | 1ULL);
    uint64_t acc = 0;
    uint64_t count = (n > 0) ? n : 256;
    for (uint64_t i = 0; i < count; ++i) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        uint64_t v = s * 2685821657736338717ULL;
        if (v & (1ULL << 63)) {
            __asm__ volatile("" ::: "memory");
            acc += (v & 0xffffULL) * 3ULL;
        } else {
            __asm__ volatile("" ::: "memory");
            acc ^= (v & 0xffffULL) + 7ULL;
        }
    }
    g_branch_state_a = s;
    return acc;
}

uint64_t kernel_branchless(uint64_t n) {
    uint64_t s = g_branch_state_b ^ (n | 1ULL);
    uint64_t acc = 0;
    uint64_t count = (n > 0) ? n : 256;
    for (uint64_t i = 0; i < count; ++i) {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        uint64_t v = s * 2685821657736338717ULL;
        uint64_t mask = (uint64_t)-((int64_t)(v >> 63));
        uint64_t a = acc + (v & 0xffffULL) * 3ULL;
        uint64_t b = acc ^ ((v & 0xffffULL) + 7ULL);
        acc = (a & mask) | (b & ~mask);
    }
    g_branch_state_b = s;
    return acc;
}

/* Verifies 16-byte ABI stack alignment across all stack_pad offsets */
uint64_t kernel_stack_align_check(uint64_t n) {
    volatile uint64_t buf[8] __attribute__((aligned(16)));
    uintptr_t addr = (uintptr_t)&buf[0];
    if ((addr & 15u) != 0) {
        return 0xBAD00000ULL | (addr & 15u);
    }
    uint64_t acc = n;
    for (int i = 0; i < 8; ++i) {
        buf[i] = acc + (uint64_t)i * 17ULL;
        acc ^= buf[i];
    }
    return acc;
}
