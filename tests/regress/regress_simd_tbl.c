// TBL, TBX, PMULL, EOR3: random registers, all sizes, overlapping operands,
// tables that wrap around from V31 to V0. The hash of all vector registers is
// what an arm64 CPU gives.
#include <stdint.h>
#include <stdio.h>

#define LOAD "ldp q0, q1, [%0, #0]\n ldp q2, q3, [%0, #32]\n ldp q4, q5, [%0, #64]\n ldp q6, q7, [%0, #96]\n ldp q8, q9, [%0, #128]\n ldp q10, q11, [%0, #160]\n ldp q12, q13, [%0, #192]\n ldp q14, q15, [%0, #224]\n ldp q16, q17, [%0, #256]\n ldp q18, q19, [%0, #288]\n ldp q20, q21, [%0, #320]\n ldp q22, q23, [%0, #352]\n ldp q24, q25, [%0, #384]\n ldp q26, q27, [%0, #416]\n ldp q28, q29, [%0, #448]\n ldp q30, q31, [%0, #480]\n "
#define STORE "\n stp q0, q1, [%0, #0]\n stp q2, q3, [%0, #32]\n stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]\n stp q8, q9, [%0, #128]\n stp q10, q11, [%0, #160]\n stp q12, q13, [%0, #192]\n stp q14, q15, [%0, #224]\n stp q16, q17, [%0, #256]\n stp q18, q19, [%0, #288]\n stp q20, q21, [%0, #320]\n stp q22, q23, [%0, #352]\n stp q24, q25, [%0, #384]\n stp q26, q27, [%0, #416]\n stp q28, q29, [%0, #448]\n stp q30, q31, [%0, #480]\n "
#define T(n, insn) static void t##n(uint64_t *r) { __asm__ volatile(".arch armv8.2-a+crypto+sha3\n" LOAD insn STORE \
    :: "r"(r) : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", \
    "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"); }
T(0, "tbl v20.8b, {v2.16b}, v21.8b")
T(1, "tbl v3.8b, {v3.16b}, v9.8b")
T(2, "tbl v10.8b, {v4.16b}, v4.8b")
T(3, "tbl v1.8b, {v31.16b}, v2.8b")
T(4, "tbl v8.8b, {v6.16b}, v8.8b")
T(5, "tbl v31.8b, {v31.16b}, v31.8b")
T(6, "tbl v20.16b, {v2.16b}, v21.16b")
T(7, "tbl v3.16b, {v3.16b}, v9.16b")
T(8, "tbl v10.16b, {v4.16b}, v4.16b")
T(9, "tbl v1.16b, {v31.16b}, v2.16b")
T(10, "tbl v8.16b, {v6.16b}, v8.16b")
T(11, "tbl v31.16b, {v31.16b}, v31.16b")
T(12, "tbl v20.8b, {v2.16b, v3.16b}, v21.8b")
T(13, "tbl v3.8b, {v3.16b, v4.16b}, v9.8b")
T(14, "tbl v10.8b, {v4.16b, v5.16b}, v4.8b")
T(15, "tbl v1.8b, {v30.16b, v31.16b}, v2.8b")
T(16, "tbl v8.8b, {v6.16b, v7.16b}, v8.8b")
T(17, "tbl v0.8b, {v31.16b, v0.16b}, v7.8b")
T(18, "tbl v20.16b, {v2.16b, v3.16b}, v21.16b")
T(19, "tbl v3.16b, {v3.16b, v4.16b}, v9.16b")
T(20, "tbl v10.16b, {v4.16b, v5.16b}, v4.16b")
T(21, "tbl v1.16b, {v30.16b, v31.16b}, v2.16b")
T(22, "tbl v8.16b, {v6.16b, v7.16b}, v8.16b")
T(23, "tbl v0.16b, {v31.16b, v0.16b}, v7.16b")
T(24, "tbl v20.8b, {v2.16b, v3.16b, v4.16b}, v21.8b")
T(25, "tbl v3.8b, {v3.16b, v4.16b, v5.16b}, v9.8b")
T(26, "tbl v10.8b, {v4.16b, v5.16b, v6.16b}, v4.8b")
T(27, "tbl v1.8b, {v29.16b, v30.16b, v31.16b}, v2.8b")
T(28, "tbl v1.8b, {v30.16b, v31.16b, v0.16b}, v5.8b")
T(29, "tbl v0.8b, {v31.16b, v0.16b, v1.16b}, v7.8b")
T(30, "tbl v20.16b, {v2.16b, v3.16b, v4.16b}, v21.16b")
T(31, "tbl v3.16b, {v3.16b, v4.16b, v5.16b}, v9.16b")
T(32, "tbl v10.16b, {v4.16b, v5.16b, v6.16b}, v4.16b")
T(33, "tbl v1.16b, {v29.16b, v30.16b, v31.16b}, v2.16b")
T(34, "tbl v1.16b, {v30.16b, v31.16b, v0.16b}, v5.16b")
T(35, "tbl v0.16b, {v31.16b, v0.16b, v1.16b}, v7.16b")
T(36, "tbl v20.8b, {v2.16b, v3.16b, v4.16b, v5.16b}, v21.8b")
T(37, "tbl v3.8b, {v3.16b, v4.16b, v5.16b, v6.16b}, v9.8b")
T(38, "tbl v10.8b, {v4.16b, v5.16b, v6.16b, v7.16b}, v4.8b")
T(39, "tbl v1.8b, {v28.16b, v29.16b, v30.16b, v31.16b}, v2.8b")
T(40, "tbl v1.8b, {v30.16b, v31.16b, v0.16b, v1.16b}, v5.8b")
T(41, "tbl v0.8b, {v31.16b, v0.16b, v1.16b, v2.16b}, v7.8b")
T(42, "tbl v20.16b, {v2.16b, v3.16b, v4.16b, v5.16b}, v21.16b")
T(43, "tbl v3.16b, {v3.16b, v4.16b, v5.16b, v6.16b}, v9.16b")
T(44, "tbl v10.16b, {v4.16b, v5.16b, v6.16b, v7.16b}, v4.16b")
T(45, "tbl v1.16b, {v28.16b, v29.16b, v30.16b, v31.16b}, v2.16b")
T(46, "tbl v1.16b, {v30.16b, v31.16b, v0.16b, v1.16b}, v5.16b")
T(47, "tbl v0.16b, {v31.16b, v0.16b, v1.16b, v2.16b}, v7.16b")
T(48, "tbx v20.8b, {v2.16b}, v21.8b")
T(49, "tbx v3.8b, {v3.16b}, v9.8b")
T(50, "tbx v10.8b, {v4.16b}, v4.8b")
T(51, "tbx v1.8b, {v31.16b}, v2.8b")
T(52, "tbx v8.8b, {v6.16b}, v8.8b")
T(53, "tbx v31.8b, {v31.16b}, v31.8b")
T(54, "tbx v20.16b, {v2.16b}, v21.16b")
T(55, "tbx v3.16b, {v3.16b}, v9.16b")
T(56, "tbx v10.16b, {v4.16b}, v4.16b")
T(57, "tbx v1.16b, {v31.16b}, v2.16b")
T(58, "tbx v8.16b, {v6.16b}, v8.16b")
T(59, "tbx v31.16b, {v31.16b}, v31.16b")
T(60, "tbx v20.8b, {v2.16b, v3.16b}, v21.8b")
T(61, "tbx v3.8b, {v3.16b, v4.16b}, v9.8b")
T(62, "tbx v10.8b, {v4.16b, v5.16b}, v4.8b")
T(63, "tbx v1.8b, {v30.16b, v31.16b}, v2.8b")
T(64, "tbx v8.8b, {v6.16b, v7.16b}, v8.8b")
T(65, "tbx v0.8b, {v31.16b, v0.16b}, v7.8b")
T(66, "tbx v20.16b, {v2.16b, v3.16b}, v21.16b")
T(67, "tbx v3.16b, {v3.16b, v4.16b}, v9.16b")
T(68, "tbx v10.16b, {v4.16b, v5.16b}, v4.16b")
T(69, "tbx v1.16b, {v30.16b, v31.16b}, v2.16b")
T(70, "tbx v8.16b, {v6.16b, v7.16b}, v8.16b")
T(71, "tbx v0.16b, {v31.16b, v0.16b}, v7.16b")
T(72, "tbx v20.8b, {v2.16b, v3.16b, v4.16b}, v21.8b")
T(73, "tbx v3.8b, {v3.16b, v4.16b, v5.16b}, v9.8b")
T(74, "tbx v10.8b, {v4.16b, v5.16b, v6.16b}, v4.8b")
T(75, "tbx v1.8b, {v29.16b, v30.16b, v31.16b}, v2.8b")
T(76, "tbx v1.8b, {v30.16b, v31.16b, v0.16b}, v5.8b")
T(77, "tbx v0.8b, {v31.16b, v0.16b, v1.16b}, v7.8b")
T(78, "tbx v20.16b, {v2.16b, v3.16b, v4.16b}, v21.16b")
T(79, "tbx v3.16b, {v3.16b, v4.16b, v5.16b}, v9.16b")
T(80, "tbx v10.16b, {v4.16b, v5.16b, v6.16b}, v4.16b")
T(81, "tbx v1.16b, {v29.16b, v30.16b, v31.16b}, v2.16b")
T(82, "tbx v1.16b, {v30.16b, v31.16b, v0.16b}, v5.16b")
T(83, "tbx v0.16b, {v31.16b, v0.16b, v1.16b}, v7.16b")
T(84, "tbx v20.8b, {v2.16b, v3.16b, v4.16b, v5.16b}, v21.8b")
T(85, "tbx v3.8b, {v3.16b, v4.16b, v5.16b, v6.16b}, v9.8b")
T(86, "tbx v10.8b, {v4.16b, v5.16b, v6.16b, v7.16b}, v4.8b")
T(87, "tbx v1.8b, {v28.16b, v29.16b, v30.16b, v31.16b}, v2.8b")
T(88, "tbx v1.8b, {v30.16b, v31.16b, v0.16b, v1.16b}, v5.8b")
T(89, "tbx v0.8b, {v31.16b, v0.16b, v1.16b, v2.16b}, v7.8b")
T(90, "tbx v20.16b, {v2.16b, v3.16b, v4.16b, v5.16b}, v21.16b")
T(91, "tbx v3.16b, {v3.16b, v4.16b, v5.16b, v6.16b}, v9.16b")
T(92, "tbx v10.16b, {v4.16b, v5.16b, v6.16b, v7.16b}, v4.16b")
T(93, "tbx v1.16b, {v28.16b, v29.16b, v30.16b, v31.16b}, v2.16b")
T(94, "tbx v1.16b, {v30.16b, v31.16b, v0.16b, v1.16b}, v5.16b")
T(95, "tbx v0.16b, {v31.16b, v0.16b, v1.16b, v2.16b}, v7.16b")
T(96, "pmull v1.8h, v2.8b, v3.8b")
T(97, "pmull2 v1.8h, v2.16b, v3.16b")
T(98, "pmull v1.1q, v2.1d, v3.1d")
T(99, "pmull2 v1.1q, v2.2d, v3.2d")
T(100, "eor3 v1.16b, v2.16b, v3.16b, v17.16b")
T(101, "pmull v4.8h, v4.8b, v5.8b")
T(102, "pmull2 v4.8h, v4.16b, v5.16b")
T(103, "pmull v4.1q, v4.1d, v5.1d")
T(104, "pmull2 v4.1q, v4.2d, v5.2d")
T(105, "eor3 v4.16b, v4.16b, v5.16b, v17.16b")
T(106, "pmull v6.8h, v7.8b, v6.8b")
T(107, "pmull2 v6.8h, v7.16b, v6.16b")
T(108, "pmull v6.1q, v7.1d, v6.1d")
T(109, "pmull2 v6.1q, v7.2d, v6.2d")
T(110, "eor3 v6.16b, v7.16b, v6.16b, v17.16b")
T(111, "pmull v8.8h, v8.8b, v8.8b")
T(112, "pmull2 v8.8h, v8.16b, v8.16b")
T(113, "pmull v8.1q, v8.1d, v8.1d")
T(114, "pmull2 v8.1q, v8.2d, v8.2d")
T(115, "eor3 v8.16b, v8.16b, v8.16b, v17.16b")
T(116, "pmull v31.8h, v30.8b, v29.8b")
T(117, "pmull2 v31.8h, v30.16b, v29.16b")
T(118, "pmull v31.1q, v30.1d, v29.1d")
T(119, "pmull2 v31.1q, v30.2d, v29.2d")
T(120, "eor3 v31.16b, v30.16b, v29.16b, v17.16b")
static void (*const tests[])(uint64_t *) = {t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, t14, t15, t16, t17, t18, t19, t20, t21, t22, t23, t24, t25, t26, t27, t28, t29, t30, t31, t32, t33, t34, t35, t36, t37, t38, t39, t40, t41, t42, t43, t44, t45, t46, t47, t48, t49, t50, t51, t52, t53, t54, t55, t56, t57, t58, t59, t60, t61, t62, t63, t64, t65, t66, t67, t68, t69, t70, t71, t72, t73, t74, t75, t76, t77, t78, t79, t80, t81, t82, t83, t84, t85, t86, t87, t88, t89, t90, t91, t92, t93, t94, t95, t96, t97, t98, t99, t100, t101, t102, t103, t104, t105, t106, t107, t108, t109, t110, t111, t112, t113, t114, t115, t116, t117, t118, t119, t120};

#define EXPECTED 0x724328bc026ea6ffull

int main(void) {
    uint64_t s = 88172645463325252ull, all = 0;
    for (int t = 0; t < (int) (sizeof(tests) / sizeof(*tests)); t++) {
        uint64_t h = 1469598103934665603ull;
        for (int k = 0; k < 50; k++) {
            uint64_t r[64];
            for (int i = 0; i < 64; i++) {
                s ^= s << 13; s ^= s >> 7; s ^= s << 17;
                r[i] = k & 1 ? s : s & 0x4f4f4f4f4f4f4f4full; // indices around the table sizes
            }
            tests[t](r);
            for (int i = 0; i < 64; i++)
                h = (h ^ r[i]) * 1099511628211ull;
        }
        if (EXPECTED == 0)
            printf("%d %016lx\n", t, h);
        all ^= h * (t + 1);
    }
    printf("%s vector table lookup and polynomial multiply: %016lx\n", all == EXPECTED ? "PASS" : "FAIL", all);
    return all != EXPECTED;
}
