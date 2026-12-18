// Regression test: the SIMD/FP instructions Geekbench 7's workloads use that
// the gadget decoder lacked (found with a SIGILL probe over every encoding in
// the binary): FCVTZS/FCVTZU/SCVTF/UCVTF (vector, fixed-point), SQSHL/UQSHL/
// SQSHLU (vector, immediate), SQABS/SQNEG (vector), SQADD/SQSUB/UQADD/UQSUB
// (scalar S/D), SQXTN/UQXTN/SQXTUN (scalar), SRSHR/URSHR (scalar), FCVT[NMAP][SU] (SIMD scalar), FCVT to
// and from half precision; and two that a differential probe (every encoding
// on fixed register contents, native Linux vs ish) found wrong: FMSUB/FNMSUB
// with Ra = 9..11, which the SSHLL/USHLL decoder's mask swallowed (Structure
// from Motion's essential-matrix check failed), and PMULL with Vd = Vn (the
// helper wrote over its input). Each is run on fixed inputs and compared with
// the value the same program printed under the hypervisor engine (native
// execution), so the gadgets are checked for correctness, not just presence.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
typedef union { uint64_t u[2]; uint32_t w[4]; float f[4]; double d[2]; int32_t i[4]; int64_t l[2]; uint16_t h[8]; int16_t s[8]; int8_t b[16]; } V;
static const struct { const char *name; uint64_t hi, lo; } expected[] = {
    {"fcvtzs .4s #8", 0x000000007fffffffull, 0xfffffd4000000180ull},
    {"fcvtzs .2s #16", 0x0000000000000000ull, 0xfffd400000018000ull},
    {"fcvtzs .4s #31", 0x0020c49b7fffffffull, 0x7fffffff80000000ull},
    {"fcvtzu .4s #4", 0x0000000000000030ull, 0x0000002c00000000ull},
    {"fcvtzs .2d #16", 0xfffffffe1dbf3605ull, 0x000000000003243full},
    {"fcvtzu .2d #3", 0x0000000000000000ull, 0x0000000000000019ull},
    {"scvtf .4s #24", 0xc300000043000000ull, 0xb400000033800000ull},
    {"scvtf .4s #4", 0x4c800000bee00000ull, 0x4d0000003ea00000ull},
    {"ucvtf .2s #7", 0x0000000000000000ull, 0x4b8000003d200000ull},
    {"scvtf .2d #20", 0xc29fffffffffffc0ull, 0x42323456789abcdfull},
    {"ucvtf .2d #64", 0x3fe0000000000000ull, 0x3df0000000000000ull},
    {"fcvt s,h", 0x0000000000000000ull, 0x000000003f800000ull},
    {"fcvt d,h", 0x0000000000000000ull, 0x3ff0000000000000ull},
    {"fcvt h,s", 0x0000000000000000ull, 0x0000000000003e00ull},
    {"fcvt h,d", 0x0000000000000000ull, 0x0000000000004248ull},
    {"fcvtas s", 0x0000000000000000ull, 0x0000000000000002ull},
    {"fcvtau s", 0x0000000000000000ull, 0x0000000000000000ull},
    {"fcvtns d", 0x0000000000000000ull, 0x0000000000000003ull},
    {"fcvtms s", 0x0000000000000000ull, 0x0000000000000001ull},
    {"fcvtps s", 0x0000000000000000ull, 0x0000000000000002ull},
    {"fcvtpu d", 0x0000000000000000ull, 0x0000000000000004ull},
    {"sqadd s", 0x0000000000000000ull, 0x0000000000000006ull},
    {"sqsub s", 0x0000000000000000ull, 0x00000000fffffffcull},
    {"uqadd s", 0x0000000000000000ull, 0x0000000000000006ull},
    {"uqsub s", 0x0000000000000000ull, 0x0000000000000004ull},
    {"sqadd d", 0x0000000000000000ull, 0x0123456889abcdefull},
    {"sqsub d", 0x0000000000000000ull, 0x0123456689abcdefull},
    {"srshr d #15", 0x0000000000000000ull, 0x000002468acf1358ull},
    {"urshr d #1", 0x0000000000000000ull, 0x0091a2b3c4d5e6f8ull},
    {"uqshl .8h #2", 0xffff48d0ffff0004ull, 0xffffffffffff0190ull},
    {"uqshl .4h #15", 0x0000000000000000ull, 0xffffffffffffffffull},
    {"sqshl .8h #3", 0x80007ffffff80008ull, 0x80007ffffce00320ull},
    {"sqshl .16b #2", 0xec14f808807f807full, 0x0c00807f807ffc04ull},
    {"sqshlu .8h #8", 0x0000ffff00000100ull, 0x0000ffff00006400ull},
    {"sqshlu .4s #1", 0x00000000fffffffeull, 0x0000000000000002ull},
    {"uqshl .2d #4", 0xffffffffffffffffull, 0x123456789abcdef0ull},
    {"sqabs .8h", 0x1234123400010001ull, 0x7fff7fff00640064ull},
    {"sqneg .8h", 0x1234edcc0001ffffull, 0x7fff80010064ff9cull},
    {"sqabs .4s", 0x7fffffff7fffffffull, 0x0000000200000001ull},
    {"sqneg .4s", 0x7fffffff80000001ull, 0x00000002ffffffffull},
    {"sqabs .16b", 0x0505020240406464ull, 0x030032327f7f0101ull},
    {"sqneg .8b", 0x0000000000000000ull, 0xfd0032ce7f8101ffull},
    {"sqabs .2d", 0x7fffffffffff0000ull, 0x0123456789abcdefull},
    {"sqneg .2d", 0x8000000000000001ull, 0xffffffff00000000ull},
    {"fmsub s Ra=9", 0x0000000000000000ull, 0x00000000bd4ccccdull},
    {"fnmsub s Ra=9", 0x0000000000000000ull, 0x00000000be800000ull},
    {"fmsub d Ra=9", 0x0000000000000000ull, 0xbfcb698fe69270b0ull},
    {"fnmsub d Ra=10", 0x0000000000000000ull, 0x3fcb698fe69270b0ull},
    {"pmull .8h in place", 0x0b3807e904ae03a9ull, 0x02ec009900aa0033ull},
    {"pmull2 .8h in place", 0x003b1313183a1c2full, 0x1f2c15370ca60fa5ull},
    {"pmull .1q in place", 0x0b3723d2b9558e40ull, 0x55ffcd9966883333ull},
    {"sqxtn h,s", 0x0000000000000000ull, 0x0000000000000001ull},
    {"sqxtn s,d", 0x0000000000000000ull, 0x000000007fffffffull},
    {"sqxtn b,h", 0x0000000000000000ull, 0x0000000000000064ull},
    {"uqxtn h,s", 0x0000000000000000ull, 0x0000000000000005ull},
    {"sqxtun h,s", 0x0000000000000000ull, 0x0000000000000001ull},
    {"sqxtun s,d", 0x0000000000000000ull, 0x00000000ffffffffull},
};
static int fail;
static void pr(const char *name, V v) {
    for (unsigned i = 0; i < sizeof expected / sizeof expected[0]; i++) {
        if (strcmp(expected[i].name, name)) continue;
        if (v.u[1] != expected[i].hi || v.u[0] != expected[i].lo) {
            printf("FAIL %-20s got %016llx %016llx want %016llx %016llx\n", name, (unsigned long long) v.u[1], (unsigned long long) v.u[0],
                   (unsigned long long) expected[i].hi, (unsigned long long) expected[i].lo);
            fail = 1;
        }
        return;
    }
    printf("FAIL %s: no expected value\n", name); fail = 1;
}
#define RUN1(name, insn, in) do { V o = {{0xdeadbeefdeadbeefull, 0xdeadbeefdeadbeefull}}; __asm__ volatile("ldr q1, [%1]\n ldr q0, [%0]\n " insn "\n str q0, [%0]" :: "r"(&o), "r"(&in) : "v0","v1","memory"); pr(name, o); } while (0)
#define RUN2(name, insn, a, b) do { V o = {{0xdeadbeefdeadbeefull, 0xdeadbeefdeadbeefull}}; __asm__ volatile("ldr q1, [%1]\n ldr q2, [%2]\n ldr q0, [%0]\n " insn "\n str q0, [%0]" :: "r"(&o), "r"(&a), "r"(&b) : "v0","v1","v2","v9","v10","memory"); pr(name, o); } while (0)
int main(void) {
    V fs = {.f = {1.5f, -2.75f, 1e9f, -0.001f}};
    V fs2 = {.f = {-1.5f, 2.75f, 3.0f, 1e-3f}};
    V fd = {.d = {3.14159, -123456.789}};
    V is = {.i = {1, -2, 0x7fffffff, (int32_t) 0x80000000}};
    V hs = {.h = {0x3c00, 0xc200, 0x7c00, 0x0001, 0x3555, 0, 0, 0}};   // 1.0, -3.0, inf, denormal, 1/3
    V is2 = {.i = {5, 0x7ffffff0, -7, 0x40000000}};
    V ls = {.l = {0x123456789abcdefLL, -0x7fffffffffff0000LL}};
    V ls2 = {.l = {0x100000000LL, 0x7fffffffffffffffLL}};
    V hh = {.s = {100, -100, 0x7fff, -0x8000, 1, -1, 0x1234, -0x1234}};
    V bb = {.b = {1, -1, 127, -128, 50, -50, 0, 3, 100, -100, 64, -64, 2, -2, 5, -5}};
    RUN1("fcvtzs .4s #8", "fcvtzs v0.4s, v1.4s, #8", fs);
    RUN1("fcvtzs .2s #16", "fcvtzs v0.2s, v1.2s, #16", fs);
    RUN1("fcvtzs .4s #31", "fcvtzs v0.4s, v1.4s, #31", fs2);
    RUN1("fcvtzu .4s #4", "fcvtzu v0.4s, v1.4s, #4", fs2);
    RUN1("fcvtzs .2d #16", "fcvtzs v0.2d, v1.2d, #16", fd);
    RUN1("fcvtzu .2d #3", "fcvtzu v0.2d, v1.2d, #3", fd);
    RUN1("scvtf .4s #24", "scvtf v0.4s, v1.4s, #24", is);
    RUN1("scvtf .4s #4", "scvtf v0.4s, v1.4s, #4", is2);
    RUN1("ucvtf .2s #7", "ucvtf v0.2s, v1.2s, #7", is2);
    RUN1("scvtf .2d #20", "scvtf v0.2d, v1.2d, #20", ls);
    RUN1("ucvtf .2d #64", "ucvtf v0.2d, v1.2d, #64", ls2);
    RUN1("fcvt s,h", "fcvt s0, h1", hs);
    RUN1("fcvt d,h", "fcvt d0, h1", hs);
    RUN1("fcvt h,s", "fcvt h0, s1", fs);
    RUN1("fcvt h,d", "fcvt h0, d1", fd);
    RUN1("fcvtas s", "fcvtas s0, s1", fs);
    RUN1("fcvtau s", "fcvtau s0, s1", fs2);
    RUN1("fcvtns d", "fcvtns d0, d1", fd);
    RUN1("fcvtms s", "fcvtms s0, s1", fs);
    RUN1("fcvtps s", "fcvtps s0, s1", fs);
    RUN1("fcvtpu d", "fcvtpu d0, d1", fd);
    RUN2("sqadd s", "sqadd s0, s1, s2", is, is2);
    RUN2("sqsub s", "sqsub s0, s1, s2", is, is2);
    RUN2("uqadd s", "uqadd s0, s1, s2", is, is2);
    RUN2("uqsub s", "uqsub s0, s1, s2", is2, is);
    RUN2("sqadd d", "sqadd d0, d1, d2", ls, ls2);
    RUN2("sqsub d", "sqsub d0, d1, d2", ls, ls2);
    RUN1("srshr d #15", "srshr d0, d1, #15", ls);
    RUN1("urshr d #1", "urshr d0, d1, #1", ls);
    RUN1("uqshl .8h #2", "uqshl v0.8h, v1.8h, #2", hh);
    RUN1("uqshl .4h #15", "uqshl v0.4h, v1.4h, #15", hh);
    RUN1("sqshl .8h #3", "sqshl v0.8h, v1.8h, #3", hh);
    RUN1("sqshl .16b #2", "sqshl v0.16b, v1.16b, #2", bb);
    RUN1("sqshlu .8h #8", "sqshlu v0.8h, v1.8h, #8", hh);
    RUN1("sqshlu .4s #1", "sqshlu v0.4s, v1.4s, #1", is);
    RUN1("uqshl .2d #4", "uqshl v0.2d, v1.2d, #4", ls);
    RUN1("sqabs .8h", "sqabs v0.8h, v1.8h", hh);
    RUN1("sqneg .8h", "sqneg v0.8h, v1.8h", hh);
    RUN1("sqabs .4s", "sqabs v0.4s, v1.4s", is);
    RUN1("sqneg .4s", "sqneg v0.4s, v1.4s", is);
    RUN1("sqabs .16b", "sqabs v0.16b, v1.16b", bb);
    RUN1("sqneg .8b", "sqneg v0.8b, v1.8b", bb);
    RUN1("sqabs .2d", "sqabs v0.2d, v1.2d", ls);
    RUN1("sqneg .2d", "sqneg v0.2d, v1.2d", ls2);
    // decoder masks: FMSUB/FNMSUB with Ra = 9 were taken for SSHLL/USHLL; PMULL in place
    V nine = {.f = {0.1f, 9.0f, 10.0f, 11.0f}}, nined = {.d = {0.1, 9.0}};
    V p1 = {.u = {0x8877665544332211ull, 0x01ffeeddccbbaa99ull}}, p2 = {.u = {0x17131d0d0b070503ull, 0x3b352f2b29251f1dull}};
    RUN2("fmsub s Ra=9", "ldr q9, [%2]\n fmsub s0, s1, s2, s9", fs, nine);
    RUN2("fnmsub s Ra=9", "ldr q9, [%2]\n fnmsub s0, s1, s2, s9", fs2, nine);
    RUN2("fmsub d Ra=9", "ldr q9, [%2]\n fmsub d0, d1, d2, d9", fd, nined);
    RUN2("fnmsub d Ra=10", "ldr q10, [%2]\n fnmsub d0, d1, d2, d10", fd, nined);
    RUN2("pmull .8h in place", "mov v0.16b, v1.16b\n pmull v0.8h, v0.8b, v2.8b", p1, p2);
    RUN2("pmull2 .8h in place", "mov v0.16b, v2.16b\n pmull2 v0.8h, v1.16b, v0.16b", p1, p2);
    RUN2("pmull .1q in place", "mov v0.16b, v1.16b\n pmull v0.1q, v0.1d, v2.1d", p1, p2);
    RUN1("sqxtn h,s", "sqxtn h0, s1", is);
    RUN1("sqxtn s,d", "sqxtn s0, d1", ls);
    RUN1("sqxtn b,h", "sqxtn b0, h1", hh);
    RUN1("uqxtn h,s", "uqxtn h0, s1", is2);
    RUN1("sqxtun h,s", "sqxtun h0, s1", is);
    RUN1("sqxtun s,d", "sqxtun s0, d1", ls2);
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
