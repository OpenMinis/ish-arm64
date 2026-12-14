// LDAPR{B,H,W,X} (FEAT_LRCPC): load-acquire, RCpc. The LSE atomics decode
// took its o3:opc=1100 for an unsupported atomic op and raised SIGILL; code
// built for armv8.3+ emits it unconditionally (Antigravity's agy died at
// startup on a Linux host). Each width loads, zero-extends into the whole
// register, and leaves the base register alone.
//
// Build: aarch64-linux-musl-gcc -static -O1 -o regress_ldapr regress_ldapr.c
// Run:   ish -f <rootfs> /tmp/regress_ldapr

#include <stdint.h>
#include <stdio.h>

static int failures;

static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// x9 = base, result in x8 (filled with junk first to see the zero-extension)
#define LDAPR(insn, ptr) ({ \
    uint64_t _r; const void *_p = (ptr); \
    __asm__ volatile("mov x8, #-1\n mov x9, %1\n .inst " #insn "\n mov %0, x8" \
                     : "=r"(_r) : "r"(_p) : "x8", "x9", "memory"); \
    _r; })

int main(void) {
    static const uint64_t v = 0x8877665544332211ull;
    // ldaprb w8, [x9]; ldaprh w8, [x9]; ldapr w8, [x9]; ldapr x8, [x9]
    check(LDAPR(0x38bfc128, &v) == 0x11, "ldaprb loads a byte, zero-extended");
    check(LDAPR(0x78bfc128, &v) == 0x2211, "ldaprh loads a halfword, zero-extended");
    check(LDAPR(0xb8bfc128, &v) == 0x44332211, "ldapr w loads a word, zero-extended");
    check(LDAPR(0xf8bfc128, &v) == 0x8877665544332211ull, "ldapr x loads a doubleword");
    const uint8_t *p = (const uint8_t *) &v + 4;
    check(LDAPR(0xb8bfc128, p) == 0x88776655, "ldapr w at an offset address");
    printf("PASS: %d    FAIL: %d\n", 5 - failures, failures);
    return failures != 0;
}
