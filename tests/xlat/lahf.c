// lahf after flag-setting ops (cmp, add, sub, test, inc, dec, shifts):
// AH = SF ZF 0 AF 0 PF 1 CF, from whatever lazy state the op left. And
// CPUID 0x80000001 ECX bit 0, which Go's runtime checks before an
// x86-64-v2 build (Antigravity's agy) will start. Pure user-mode code: the
// same program built natively is the reference (on x86_64 hardware: Rosetta's
// AF is wrong).  gcc -O1 -static lahf.c
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>

#define LAHF_AFTER(op, a, b) ({ \
    uint64_t _x = (a), _ah; \
    __asm__ volatile(op "\n lahf\n movzbl %%ah, %%eax\n mov %%rax, %0" \
                     : "=r"(_ah), "+r"(_x) : "r"((uint64_t) (b)) : "rax", "cc"); \
    (unsigned) _ah; })

int main(void) {
    unsigned a, b, c, d;
    __get_cpuid(0x80000001, &a, &b, &c, &d);
    printf("cpuid lahf_lm=%u\n", c & 1);
    static const uint64_t v[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fffffffffffffffull,
                                 0x8000000000000000ull, 0xffffffffffffffffull, 0x0f, 0x10};
    const unsigned n = sizeof(v) / sizeof(v[0]);
    for (unsigned i = 0; i < n; i++) {
        for (unsigned j = 0; j < n; j++) {
            printf("%016llx %016llx: cmp %02x add %02x sub %02x test %02x cmpb %02x\n",
                   (unsigned long long) v[i], (unsigned long long) v[j],
                   LAHF_AFTER("cmp %2, %1", v[i], v[j]), LAHF_AFTER("add %2, %1", v[i], v[j]),
                   LAHF_AFTER("sub %2, %1", v[i], v[j]), LAHF_AFTER("test %2, %1", v[i], v[j]),
                   LAHF_AFTER("cmpb %b2, %b1", v[i], v[j]));
        }
        printf("%016llx: inc %02x dec %02x neg %02x shl1 %02x\n", (unsigned long long) v[i],
               LAHF_AFTER("inc %1", v[i], 0), LAHF_AFTER("dec %1", v[i], 0),
               LAHF_AFTER("neg %1", v[i], 0), LAHF_AFTER("shl $1, %1", v[i], 0) & ~0x10u);  // a shift leaves AF undefined
    }
    return 0;
}
