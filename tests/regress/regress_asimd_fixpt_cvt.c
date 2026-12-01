// Regression: SCVTF/UCVTF/FCVTZS/FCVTZU (vector, fixed-point).
//
// Only the scalar fixed-point forms were decoded, so the first vector one
// killed the guest with SIGILL. Flutter's software raster path (Skia) runs
// `ucvtf v.4s, v.4s, #16` on its first frame. Each case is checked against
// the same conversion done in scalar C, for single and double, 128 and 64
// bits (the 64-bit form clears the register's upper half).
//
// Usage: regress_asimd_fixpt_cvt
// Prints one line per failing case and "PASS" or "FAIL". Exit 0 on pass.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;

static void check_bits(const char *name, const void *got, const void *want, size_t size) {
    if (memcmp(got, want, size) == 0)
        return;
    const uint32_t *g = got, *w = want;
    printf("FAIL %s:", name);
    for (size_t i = 0; i < size / 4; i++)
        printf(" %08x/%08x", g[i], w[i]);
    printf(" (got/want)\n");
    failures++;
}

int main(void) {
    uint32_t u32[4] = {0x10000, 0x18000, 0xffffffffu, 3};
    int32_t s32[4] = {-0x10000, 0x8000, -1, 0x7fffffff};
    uint64_t u64[2] = {0x300, 0xffffffffffffffffull};
    int64_t s64[2] = {-0x180, 0x7fffffffffffffffll};
    float f32[4] = {1.5f, -2.25f, 100000.0f, 0.03125f};
    double f64[2] = {2.75, -3.5};

    float got_f[4], want_f[4];
    double got_d[2], want_d[2];
    uint32_t got_w[4], want_w[4];
    uint64_t got_x[2], want_x[2];

    __asm__ volatile("ldr q0, [%1]\n ucvtf v0.4s, v0.4s, #16\n str q0, [%0]"
                     :: "r"(got_f), "r"(u32) : "v0", "memory");
    for (int i = 0; i < 4; i++)
        want_f[i] = (float) u32[i] * 0x1p-16f;
    check_bits("ucvtf v.4s #16", got_f, want_f, sizeof(got_f));

    __asm__ volatile("ldr q0, [%1]\n scvtf v0.4s, v0.4s, #16\n str q0, [%0]"
                     :: "r"(got_f), "r"(s32) : "v0", "memory");
    for (int i = 0; i < 4; i++)
        want_f[i] = (float) s32[i] * 0x1p-16f;
    check_bits("scvtf v.4s #16", got_f, want_f, sizeof(got_f));

    __asm__ volatile("ldr q0, [%1]\n ucvtf v0.2d, v0.2d, #8\n str q0, [%0]"
                     :: "r"(got_d), "r"(u64) : "v0", "memory");
    for (int i = 0; i < 2; i++)
        want_d[i] = (double) u64[i] * 0x1p-8;
    check_bits("ucvtf v.2d #8", got_d, want_d, sizeof(got_d));

    __asm__ volatile("ldr q0, [%1]\n scvtf v0.2d, v0.2d, #7\n str q0, [%0]"
                     :: "r"(got_d), "r"(s64) : "v0", "memory");
    for (int i = 0; i < 2; i++)
        want_d[i] = (double) s64[i] * 0x1p-7;
    check_bits("scvtf v.2d #7", got_d, want_d, sizeof(got_d));

    __asm__ volatile("ldr q0, [%1]\n fcvtzs v0.4s, v0.4s, #4\n str q0, [%0]"
                     :: "r"(got_w), "r"(f32) : "v0", "memory");
    for (int i = 0; i < 4; i++)
        want_w[i] = (uint32_t) (int32_t) (f32[i] * 16.0f);
    check_bits("fcvtzs v.4s #4", got_w, want_w, sizeof(got_w));

    __asm__ volatile("ldr q0, [%1]\n fcvtzu v0.4s, v0.4s, #4\n str q0, [%0]"
                     :: "r"(got_w), "r"(f32) : "v0", "memory");
    for (int i = 0; i < 4; i++)
        want_w[i] = f32[i] < 0 ? 0 : (uint32_t) (f32[i] * 16.0f);
    check_bits("fcvtzu v.4s #4", got_w, want_w, sizeof(got_w));

    __asm__ volatile("ldr q0, [%1]\n fcvtzs v0.2d, v0.2d, #3\n str q0, [%0]"
                     :: "r"(got_x), "r"(f64) : "v0", "memory");
    for (int i = 0; i < 2; i++)
        want_x[i] = (uint64_t) (int64_t) (f64[i] * 8.0);
    check_bits("fcvtzs v.2d #3", got_x, want_x, sizeof(got_x));

    // The 64-bit form converts two lanes and clears the upper half.
    uint32_t pair[4] = {0x20000, 0x30000, 0, 0};
    uint32_t junk[4] = {0xdeadbeef, 0xdeadbeef, 0xdeadbeef, 0xdeadbeef};
    __asm__ volatile("ldr q0, [%2]\n ldr d1, [%1]\n ucvtf v0.2s, v1.2s, #16\n str q0, [%0]"
                     :: "r"(got_f), "r"(pair), "r"(junk) : "v0", "v1", "memory");
    want_f[0] = 2.0f;
    want_f[1] = 3.0f;
    memset(&want_f[2], 0, 2 * sizeof(float));
    check_bits("ucvtf v.2s #16", got_f, want_f, sizeof(got_f));

    printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
