// Regression test: the scalar floating-point compares by register (FCMEQ,
// FCMGE, FCMGT, FACGE, FACGT Sd/Dd, Sn/Dn, Sm/Dm - AdvSIMD scalar three
// same, opcodes 0x1c/0x1d). The gadget decoder had only the #0.0 forms, so
// Geekbench 7's Asset Compression died with an illegal instruction (fcmgt
// s7, s4, s2) under the JIT; the hypervisor engine ran it. Each op on singles
// and doubles, incl. NaN and signed zero, against the C answer.
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#define OP_S(op, a, b) ({ uint32_t r; float x = a, y = b; __asm__("fmov s4, %w1\n fmov s2, %w2\n " op " s7, s4, s2\n fmov %w0, s7" : "=r"(r) : "r"(*(uint32_t *) &x), "r"(*(uint32_t *) &y) : "s2", "s4", "s7"); r; })
#define OP_D(op, a, b) ({ uint64_t r; double x = a, y = b; __asm__("fmov d4, %1\n fmov d2, %2\n " op " d7, d4, d2\n fmov %0, d7" : "=r"(r) : "r"(*(uint64_t *) &x), "r"(*(uint64_t *) &y) : "d2", "d4", "d7"); r; })
static int fail;
static void chk(const char *what, uint64_t got, int want) {
    uint64_t w = want ? ~0ull : 0;
    if (got != w) { printf("FAIL %s: got %llx want %llx\n", what, (unsigned long long) got, (unsigned long long) w); fail = 1; }
}
static void chk32(const char *what, uint32_t got, int want) { chk(what, got == 0xffffffffu ? ~0ull : got, want); }
int main(void) {
    double pairs[][2] = {{1, 2}, {2, 1}, {2, 2}, {-3, 1}, {1, -3}, {-1, -1}, {0, -0.0}, {NAN, 1}, {1, NAN}, {-2.5, 2.5}, {INFINITY, -INFINITY}};
    char buf[64];
    for (unsigned i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
        volatile double a = pairs[i][0], b = pairs[i][1];
        volatile float fa = (float) a, fb = (float) b;
        snprintf(buf, sizeof buf, "%g,%g", a, b);
        chk32("fcmeq s", OP_S("fcmeq", fa, fb), fa == fb); chk("fcmeq d", OP_D("fcmeq", a, b), a == b);
        chk32("fcmge s", OP_S("fcmge", fa, fb), fa >= fb); chk("fcmge d", OP_D("fcmge", a, b), a >= b);
        chk32("fcmgt s", OP_S("fcmgt", fa, fb), fa > fb);  chk("fcmgt d", OP_D("fcmgt", a, b), a > b);
        chk32("facge s", OP_S("facge", fa, fb), fabsf(fa) >= fabsf(fb)); chk("facge d", OP_D("facge", a, b), fabs(a) >= fabs(b));
        chk32("facgt s", OP_S("facgt", fa, fb), fabsf(fa) > fabsf(fb));  chk("facgt d", OP_D("facgt", a, b), fabs(a) > fabs(b));
        if (fail) { printf("  at pair %s\n", buf); return 1; }
    }
    puts("PASS fcmp scalar register");
    return 0;
}
