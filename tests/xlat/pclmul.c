// pclmulqdq: the carry-less product of the qwords imm bits 0 and 4 pick, for
// every imm, a register and a memory source, checked against a reference in
// C; CPUID.1:ECX bit 1 must say it is there (Antigravity's agy checks it and
// will not start without it). The same program built natively is the
// reference for the hardware.  gcc -O1 -static -mpclmul pclmul.c
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t lo, hi; } u128;

static u128 ref(uint64_t a, uint64_t b) {
    u128 r = {0, 0};
    for (int i = 0; i < 64; i++) {
        if (!(b >> i & 1))
            continue;
        r.lo ^= a << i;
        if (i)
            r.hi ^= a >> (64 - i);
    }
    return r;
}

#define PCLMUL(imm, d, s, out) do { \
    __asm__ volatile("movdqu %1, %%xmm0\n movdqu %2, %%xmm1\n pclmulqdq $" #imm ", %%xmm1, %%xmm0\n movdqu %%xmm0, %0" \
                     : "=m"(out) : "m"(d), "m"(s) : "xmm0", "xmm1"); \
} while (0)
#define PCLMUL_MEM(imm, d, s, out) do { \
    __asm__ volatile("movdqu %1, %%xmm0\n pclmulqdq $" #imm ", %2, %%xmm0\n movdqu %%xmm0, %0" \
                     : "=m"(out) : "m"(d), "m"(s) : "xmm0"); \
} while (0)

int main(void) {
    unsigned a, b, c, d;
    __get_cpuid(1, &a, &b, &c, &d);
    printf("cpuid pclmul=%u\n", c >> 1 & 1);
    static const uint64_t vals[] = {0, 1, 3, 0x8000000000000000ull, 0xffffffffffffffffull,
                                    0x87, 0xc200000000000000ull, 0x0123456789abcdefull,
                                    0xfedcba9876543210ull, 0x5555555555555555ull};
    const unsigned n = sizeof(vals) / sizeof(vals[0]);
    unsigned bad = 0, total = 0;
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = 0; j < n; j++) {
            u128 x = {vals[i], vals[(i + 3) % n]}, y = {vals[j], vals[(j + 7) % n]}, out;
            u128 e;
#define ONE(imm, M) \
            M(imm, x, y, out); \
            e = ref((imm & 1) ? x.hi : x.lo, (imm & 0x10) ? y.hi : y.lo); \
            total++; \
            if (out.lo != e.lo || out.hi != e.hi) { \
                if (bad++ < 8) \
                    printf("BAD %s imm=%#x %016llx*%016llx = %016llx%016llx want %016llx%016llx\n", #M, imm, \
                           (unsigned long long) ((imm & 1) ? x.hi : x.lo), \
                           (unsigned long long) ((imm & 0x10) ? y.hi : y.lo), \
                           (unsigned long long) out.hi, (unsigned long long) out.lo, \
                           (unsigned long long) e.hi, (unsigned long long) e.lo); \
            }
            ONE(0x00, PCLMUL) ONE(0x01, PCLMUL) ONE(0x10, PCLMUL) ONE(0x11, PCLMUL)
            ONE(0x00, PCLMUL_MEM) ONE(0x01, PCLMUL_MEM) ONE(0x10, PCLMUL_MEM) ONE(0x11, PCLMUL_MEM)
        }
    }
    printf("pclmulqdq %u/%u match\n", total - bad, total);
    return bad != 0;
}
