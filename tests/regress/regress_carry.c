// Multi-word arithmetic: MUL/UMULH pairs and ADDS/ADCS, SUBS/SBCS chains run as
// fused gadgets (gen_carry_chain(), gen_mul_wide()). Random sequences on random
// registers; the hash of all registers and flags is what an arm64 CPU gives.
#include <stdint.h>
#include <stdio.h>

#define T(n, body) static void t##n(uint64_t *r) { __asm__ volatile( \
    "ldr x8, [%0, #96]\n msr nzcv, x8\n ldp x0, x1, [%0]\n ldp x2, x3, [%0, #16]\n" \
    "ldp x4, x5, [%0, #32]\n ldp x6, x7, [%0, #48]\n ldp x9, x10, [%0, #64]\n ldp x11, x12, [%0, #80]\n" \
    body "\n mrs x8, nzcv\n str x8, [%0, #96]\n stp x0, x1, [%0]\n stp x2, x3, [%0, #16]\n" \
    "stp x4, x5, [%0, #32]\n stp x6, x7, [%0, #48]\n stp x9, x10, [%0, #64]\n stp x11, x12, [%0, #80]" \
    :: "r"(r) : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "memory", "cc"); }
T(0, "adds x9, x3, x0; adcs x1, x6, x6; adcs x1, x3, x1; adcs x9, x6, x0; adcs x10, x1, x3; adcs x11, x11, x10; adcs x0, x10, x10; adcs x3, x0, x9; adds x4, x9, x9; adds x1, x9, x12")
T(1, "sbc x6, x5, x7; adds x2, x12, x3; adds x5, x2, x7; adcs x6, x0, x11; adcs x1, x9, x10; adcs x5, x5, x12; adcs x5, x10, x7; adcs x10, x7, x1; adcs x1, x4, x7; adcs x12, x11, x1")
T(2, "adc x11, x7, xzr; adcs x7, x5, x5; subs x6, x9, x4; sbcs x2, x6, x9; sbcs x4, x12, x6; adc x6, x3, x3; sbcs x10, x2, x2; umulh x10, x5, x2; mul x10, x5, x2; umulh x0, x6, x1; mul x6, x1, x6")
T(3, "adcs x5, x10, x10; adds x5, x10, x0; adcs x4, x5, x10; adcs x7, x12, x2; adcs x9, x0, x3; adcs x9, x5, x2; adcs x12, x9, x0; adcs x9, x4, x11; adcs x1, x12, x4; adcs x9, x5, x2; adcs x12, x3, x3; adcs x9, x7, x5; adcs x12, x0, x0; adcs x4, x7, x4; adcs x3, x12, x10")
T(4, "adds x3, x7, x10; adcs x10, x0, x7; adcs x11, x5, x11; adcs x1, x11, x1; adcs x6, x12, x3; adcs x7, x2, x6; adcs x11, x5, x1; adcs x12, x6, x7; adcs x6, x12, x1")
T(5, "adcs x5, x2, x9; adcs x9, x2, x0; adcs x0, x12, x11; adcs x1, x9, x12; adcs x2, x6, x3; adcs x3, x0, x4; adcs x3, x4, x9; adcs x3, x10, x5; adcs x4, x9, x6")
T(6, "subs x9, x9, x0; sbcs x7, x2, x10; sbcs x0, x2, x2; sbcs x2, x7, x10; madd x5, x11, x9, x9; adds x1, x7, x5; adcs x10, x9, x10; adcs x9, x3, x12; adcs x4, x7, x9; adcs x9, x7, x9; adcs x3, x12, x9; adcs x4, x9, x3; adcs x7, x2, x6; adcs x1, x6, x7")
T(7, "adc x6, xzr, xzr; adds x1, x6, x7; adcs x2, x11, x3; adcs x2, x12, x6; adcs x9, x6, x5; adcs x6, x3, x5; adcs x5, x1, x12; adcs x5, x0, x5; adcs x9, x7, x7; adcs x12, x0, x6; mul x4, x9, x1")
T(8, "subs x0, x2, x4; mul x9, x9, x10; umulh x1, x10, x9; umulh x4, x4, x4; mul x1, x4, x4; sbcs x1, x7, x0; adc x0, x9, xzr; adcs x2, x3, x4; umulh x4, x2, x4; mul x11, x4, x2; madd x3, x9, x7, x3")
T(9, "umulh x3, x9, x6; mul x7, x9, x6; subs x5, x0, x0; mul x0, x1, x11; umulh x11, x1, x11; sbcs x2, x2, x2; subs x0, x5, x6; sbcs x1, x7, x4; sbcs x9, x11, x3; sbcs x3, x9, x0; sbcs x1, x4, x1")
T(10, "madd x6, x0, x4, x4; madd x9, x2, x11, x12; umulh x10, x12, x7; mul x5, x7, x12; adc x12, x12, xzr; madd x0, x11, x10, x12; adcs x0, x0, x2; adds x7, x1, x12; adcs x9, x9, x1; adcs x11, x9, x1; adcs x12, x12, x7; adcs x4, x1, x4; adcs x3, x12, x3; adcs x3, x12, x11; adcs x7, x7, x6; adcs x1, x7, x11")
T(11, "adc x11, x3, xzr; adcs xzr, x4, x4; umulh x11, x1, x12; adcs x7, x7, x7; sbcs x7, x1, x9; subs x11, x9, x4; sbcs x1, x12, x5; sbcs x3, x7, x7; sbcs x6, x0, x2; sbcs x0, x7, x11; sbcs x7, x6, x4; sbcs x12, x2, x6; umulh x6, x5, x0; mul x1, x5, x0")
T(12, "adcs x4, x0, x4; adcs x1, x0, x11; adcs x4, x11, x2; adcs x3, x4, x6; adcs x9, x5, x3; adcs x5, x6, x0; adcs x11, x6, x9; adcs x1, x0, x12; subs x4, x12, x12; sbcs x11, x4, x6; sbcs x11, x3, x4; sbcs x7, x9, x11; sbcs x6, x1, x2; sbcs x11, x2, x1; sbcs x3, x9, x7; adcs x5, x7, x6")
T(13, "umulh x10, x5, x3; mul x1, x5, x3; mul x12, x9, x3; umulh x0, x3, x9; adcs x9, x9, x9; mul x7, x6, x6; umulh x6, x6, x6; adcs x6, x9, x9; sbcs x9, x11, x1")
T(14, "sbcs x9, x11, x6; sbcs x12, x1, x1; sbcs x1, x4, x9; sbcs x10, x3, x6; sbcs x10, x0, x0; adcs x12, x11, x4; adcs x0, x0, x3; subs x0, x12, x5; sbcs x12, x6, x5; sbcs x11, x6, x3; sbcs x0, x4, x12; sbcs x9, x1, x3; sbcs x7, x3, x4; sbcs x3, x3, x7")
T(15, "adds x11, x0, x10; adcs x2, x6, x0; adcs x3, x0, x10; adcs x2, x6, x0; adcs x12, x0, x2; adcs x6, x7, x12; adcs x5, x12, x1; adcs x1, x2, x5; adcs x3, x2, x11; subs x1, x0, x1; sbcs x4, x1, x5; sbcs x6, x1, x9; sbcs x3, x6, x5; sbcs x4, x6, x1; sbcs x0, x12, x7; sbcs x3, x5, x9; adcs x5, x12, x7; adds x1, x10, x5; adcs x5, x4, x5; adcs x10, x0, x4; adcs x12, x12, x12; adcs x5, x4, x4; adcs x0, x12, x10; sbcs x6, x7, x2; sbcs x7, x2, x0; sbcs x12, x4, x12; sbcs x2, x10, x3; sbcs x5, x5, x7; sbcs x5, x10, x1; sbcs x9, x3, x6; sbcs x2, x3, x6")
T(16, "adcs x9, x9, x5; subs x1, x3, x1; adcs x2, x6, x7; subs x4, x3, x7; sbcs x3, x2, x3; sbcs x3, x2, x4; sbcs x10, x3, x5; sbcs x1, x6, x4; sbcs x3, x9, x9; sbcs x3, x11, x1; mul x0, x1, x0; adds x2, x7, x10; adcs x4, x11, x0; adcs x1, x11, x10; umulh x4, x5, x5; mul x0, x5, x5; subs x7, x9, x7; sbcs x1, x6, x1; sbcs x6, x11, x9")
T(17, "umulh x11, x2, x6; mul x0, x4, x12; umulh x6, x12, x4; adc x6, x12, xzr; sbcs x2, x0, x0; sbcs x9, x2, x11; sbcs x6, x1, x10; sbcs x10, x5, x12; sbcs x9, x2, x2; sbcs x5, x4, x2; sbcs x9, x2, x1; sbcs x1, x6, x7; sbcs x3, x4, x2")
T(18, "umulh x10, x11, x6; mul x10, x11, x6; adc x10, x3, xzr; umulh x3, x2, x2; mul x9, x2, x2; sbcs x4, x10, x3; sbcs x6, x6, x11; sbcs x5, x7, x9; sbcs x7, x2, x0; sbcs x0, x10, x7; sbcs x7, x3, x7; adds x1, x7, x9; adcs x9, x11, x0; adcs x0, x11, x2; adcs x1, x12, x5; adcs x12, x9, x1; adcs x0, x9, x6; adcs x11, x2, x0")
T(19, "adds x5, x10, x4; adcs x2, x5, x10; adcs x4, x7, x2; adcs x4, x9, x7; adcs x3, x10, x4; mul x5, x5, x5; sbcs x0, x11, x5; sbcs x7, x9, x9; sbcs x10, x12, x1; subs x1, x7, x3; sbcs x2, x10, x12; sbcs x0, x4, x9; sbcs x4, x4, x11; adcs x6, x6, x9; adcs x5, x0, x2; adcs x7, x3, x10; adcs x11, x0, x0; adcs x0, x0, x10; adcs x5, x4, x1; mul x3, x6, x10; umulh x3, x6, x10")
T(20, "subs x3, x12, x12; sbcs x9, x12, x7; sbcs x3, x2, x0; sbcs x0, x0, x9; sbcs x0, x6, x2; sbcs x3, x2, x0; sbcs x1, x0, x10; sbcs x9, x11, x3; sbcs x2, x6, x3; sbcs x9, x10, x11; adc x6, x10, xzr; adc x12, x7, xzr; adds x11, x0, x1; adcs x5, x12, x12; adcs x4, x12, x0")
T(21, "madd x6, x11, x9, x4; subs x9, x0, x2; adcs x11, x12, x11; adcs x9, x7, x7; adcs x9, x12, x0; adcs x0, x6, x12; adcs x3, x10, x4; adcs x3, x6, x10; adcs x10, x1, x10; adcs x2, x2, x0")
T(22, "adcs x2, x5, x5; adc x11, xzr, xzr; subs x3, x1, x0; sbcs x0, x11, x1; sbcs x11, x11, x4; sbcs x1, x11, x3; sbcs x4, x4, x0; mul x4, x10, x12; mul x1, x5, x5")
T(23, "adds x1, x7, x12; adcs x2, x7, x10; adds x1, x11, x1; adcs x7, x12, x9; adcs x1, x11, x5; adcs x5, x1, x6; adcs x6, x12, x1; adcs x11, x3, x7; adcs x2, x9, x10; adcs x12, x10, x11; adcs x0, x5, x10; adcs x5, x9, x2; adcs x7, x11, x9; adcs x12, x5, x2; adcs x7, x7, x12")
T(24, "adcs x5, x7, x7; mul x12, x10, x10; umulh x3, x10, x10; adcs x5, x3, x4; sbcs x2, x2, x4; adcs x1, x4, x3; subs x4, x10, x12; sbcs x6, x0, x12; sbcs x3, x6, x12; sbcs x10, x10, x12; sbcs x11, x6, x3; sbcs x11, x12, x11; sbcs x11, x12, x10; sbcs x3, x11, x2; sbcs x11, x1, x7; umulh x6, x12, x12; mul x11, x12, x12")
T(25, "mul x10, x6, x9; umulh x9, x6, x6; mul x0, x6, x6; umulh x1, x10, x10; sbcs x5, x9, x5; subs x6, x6, x0; sbcs x0, x1, x6; adc x11, x5, xzr; adcs x11, x3, x7; adcs x11, x9, x12; adcs x3, x2, x5; sbcs x3, x4, x12; sbcs x6, x11, x4; sbcs x6, x11, x2; sbcs x7, x0, x12; sbcs x4, x5, x3; sbcs x11, x4, x5; sbcs x7, x7, x6; adc x11, x5, xzr")
T(26, "adds x1, x11, x4; adcs x4, x10, x1; adcs x3, x2, x7; adds x12, x3, x9; adcs x1, x12, x7; adcs x11, x1, x9; adcs x1, x4, x6; adcs x3, x2, x7; adcs x7, x9, x0; mul x2, x12, x7")
T(27, "umulh x10, x7, x11; umulh x11, x1, x2; mul x11, x2, x1; adc x5, x1, x9; subs x6, x11, x11; mul x9, x9, x3; umulh x6, x9, x3; adds x7, x6, x5; subs x11, x1, x0; sbcs x6, x12, x9; sbcs x6, x9, x10; sbcs x0, x6, x4")
T(28, "adds x7, x10, x11; umulh x11, x11, x11; mul x2, x11, x11; umulh x2, x1, x11; subs x0, x5, x0; sbcs x6, x10, x11; sbcs x10, x0, x7; sbcs x10, x9, x0; sbcs x1, x6, x10; sbcs x12, x6, x7")
T(29, "adcs xzr, x10, x11; sbcs x11, x7, x3; adcs x11, x1, x1; adcs x12, x10, x3; mul x12, x12, x12; umulh x1, x12, x12; mul x4, x0, x0; adcs w10, w1, w6; sbcs x2, x1, x5; sbcs x11, x2, x11; sbcs x6, x7, x6; sbcs x7, x4, x10; sbcs x5, x4, x4; sbcs x0, x10, x11; sbcs x12, x10, x5; sbcs x10, x12, x0; sbcs x2, x10, x4; mul x3, x6, x6; umulh x3, x6, x6")
T(30, "adcs x6, x2, x10; adds x9, x11, x7; mul x6, x3, x12; umulh x3, x4, x10; sbcs x5, x1, x3; umulh x1, x10, x10; mul x9, x10, x10; umulh x3, x5, x6; mul x10, x5, x6; mul x1, x5, x11; umulh x2, x5, x11; adds x10, x0, x0; madd x3, x4, x4, x6; adds x0, x0, x9; adcs x5, x12, x7; adcs x7, x1, x10; adcs x11, x6, x1; adcs x12, x1, x4; adcs x5, x10, x3; adcs x11, x1, x11; adcs x9, x6, x2")
T(31, "mul x3, x12, x12; umulh x4, x12, x12; subs x5, x0, x3; sbcs x11, x12, x4; madd x11, x1, x7, x5; adcs x7, x6, x6")
T(32, "sbcs x1, x6, x0; sbcs x11, x1, x7; sbcs x5, x5, x3; sbcs x7, x1, x11; adds x3, x12, x0; mul x2, x4, x4; umulh x0, x4, x4; umulh x7, x4, x7; mul x2, x7, x4; adcs x11, x3, x9; adds x2, x0, x12; adcs x4, x2, x11; adcs x0, x7, x9; adcs x5, x9, x2; adcs x7, x0, x9; adcs x4, x2, x5; adcs x6, x0, x6; adcs x3, x4, x10")
T(33, "adcs x12, x7, x4; adcs x2, x3, x2; adcs x10, x11, x12; subs x5, x5, x4; sbcs x11, x7, x1")
T(34, "subs x5, x10, x10; sbcs x0, x5, x9; subs x0, x4, x1; sbcs x12, x7, x7; sbcs x9, x0, x9; sbcs x9, x2, x0; sbcs x3, x1, x3; sbcs x10, x2, x2; sbcs x1, x4, x4; sbcs x9, x0, x0")
T(35, "subs x10, x11, x10; sbcs x1, x12, x2; madd x4, x1, x1, x1; umulh x3, x3, x2; adcs x0, x5, x5; adcs x6, x3, x5; adcs x12, x6, x10; adcs x5, x6, x9; adcs x0, x5, x9; adcs x2, x11, x5; adcs x3, x6, x11; adcs x11, x0, x5")
T(36, "adcs x5, x6, x3; umulh x0, x7, x11; mul x6, x7, x11; adcs x11, x10, x4; adcs x1, x9, x9; adds x5, x11, x11; adcs x10, x9, x9; sbcs x10, x3, x11; sbcs x6, x3, x9; sbcs x12, x5, x7; sbcs x9, x4, x10; sbcs x7, x7, x4; sbcs x0, x3, x5; sbcs x3, x3, x9; sbcs x9, x6, x10; sbcs x6, x0, x5")
T(37, "mul x5, x7, x4; umulh x3, x4, x7; adds x1, x10, x5; adds x5, x2, x11; adcs x3, x10, x10; adcs x4, x9, x1; adcs x12, x12, x7; adcs x4, x11, x12; adcs x11, x12, x2; adcs x6, x1, x0; adcs x6, x9, x10")
T(38, "umulh x10, x2, x6; mul x10, x2, x6; adcs w4, w12, w5; madd x11, x5, x0, x12; mul x4, x2, x9; umulh x6, x2, x9")
T(39, "umulh x0, x3, x5; mul x10, x5, x3; subs x5, x0, x10; sbcs x11, x5, x7; sbcs x0, x11, x1; sbcs x9, x3, x1; sbcs x6, x5, x9; sbcs x6, x11, x9; sbcs x10, x2, x3; sbcs x6, x7, x6; adds x5, x1, x4; adcs x9, x2, x1; adcs x11, x4, x12; adcs x5, x9, x6; sbcs x4, x9, x3")
T(40, "adc x10, x1, xzr; adds x1, x10, x0; adcs x11, x0, x3; adcs x2, x7, x9; adcs x10, x4, x11; adcs x9, x9, x2; adcs x10, x3, x6; adcs x2, x9, x9; adcs x10, x5, x2; adcs x12, x3, x5; adcs x4, x11, x11; adc x0, x0, xzr")
T(41, "adds x3, x3, x3; umulh x7, x4, x6; mul x7, x6, x4; sbcs x10, x3, xzr; adcs x3, x1, x2")
T(42, "mul x5, x1, x5; umulh x5, x1, x5; mul x5, x9, x9; umulh x4, x9, x9; adcs x0, x5, x2; adcs x2, x9, x7; umulh x10, x12, x6; mul x3, x6, x12; umulh x3, x7, x11; adcs x1, x11, x9; adcs x1, x9, x4; adcs x12, x6, x0; adcs x11, x12, x10")
T(43, "adcs x12, x1, x12; sbcs x1, x1, x9; subs x4, x1, x1; adcs x6, x7, x11; sbcs x5, x11, x11")
T(44, "adcs x6, x5, x5; adds x4, x2, x6; adcs x12, x0, x9; adcs x4, x11, x11; adcs x2, x10, x3; umulh x9, x4, x6")
T(45, "adcs x0, x5, x3; adcs x5, x12, x1; adcs x6, x12, x12; adcs x6, x12, x10; adcs x3, x4, x9; mul x6, x7, x5; umulh x12, x7, x5; mul x9, x2, x2; umulh x12, x2, x2")
T(46, "sbcs x4, x3, x0; subs x4, x2, x2; subs x3, x0, x9; sbc x2, x12, x2; sbcs x1, x12, x4; sbcs x0, x5, x7; sbcs x3, x0, x0; sbcs x4, x4, x3; sbcs x1, x12, x4; sbcs x7, x1, x2; sbcs x5, x7, x7; sbcs x10, x5, x4")
T(47, "sbcs x0, x7, x7; adds x11, x7, x7; subs x1, x11, x4; adc x11, xzr, xzr; adcs x4, x12, x10; adcs x5, x6, x2; adcs x11, x5, x5; mul x9, x5, x5; umulh x1, x5, x5; mul x7, x12, x2")
T(48, "sbcs x7, x11, x6; adds x12, x5, x0; sbcs x1, x11, x0; mul x11, x2, x12; umulh x0, x2, x12; madd x7, x1, x9, x5; adcs x4, x10, x10; adcs x6, x5, x7; adcs x11, x11, x2; adcs x4, x5, x9; adcs x11, x0, x3; adcs x3, x11, x12; adcs x7, x12, x1")
T(49, "mul x10, x6, x6; umulh x7, x6, x6; sbcs x3, x9, x9; adds x9, x11, x4; adds x10, x12, x1; adds x6, x11, x11; umulh x1, x11, x11; adds x3, x10, x10")
T(50, "adcs x5, x0, x0; adcs x12, x2, x6; sbcs x12, x5, x2; subs x10, x5, x1; sbcs x5, x9, x5; sbcs x10, x1, x0; sbcs x11, x3, x4; sbcs x5, x3, x12; sbcs x7, x0, x10; sbcs x7, x1, x0; sbcs x7, x1, x1; sbcs x4, x2, x2; sbcs x0, x0, x5; sbcs x2, x7, x9; sbcs x7, x0, x0; sbcs x1, x2, x10; sbcs x11, x11, x10; sbcs x6, x7, x2")
T(51, "adcs x10, x9, x1; subs x7, x6, x5; sbcs x5, x0, x5; sbcs x10, x7, x5; sbcs x3, x0, x3; sbcs x7, x10, x0; sbcs x11, x2, x12; sbcs x11, x2, x4; sbcs x6, x4, x1; sbcs x9, x4, x5; madd x10, x2, x12, x0")
T(52, "sbcs x2, x11, x1; sbcs x4, x5, x12; sbcs x5, x9, x11; sbcs x3, x5, x9; sbcs x12, x6, x5")
T(53, "sbc x7, x9, x5; adds x0, x11, x7; subs x3, x10, x1; sbcs x10, x2, x4; sbcs x10, x5, x7; sbcs x5, x12, x6; sbcs x12, x1, x7; sbcs x5, x2, x4; sbcs x4, x9, x0")
T(54, "adcs x12, x0, x3; adcs x9, x11, x11; adc x1, x1, xzr; adcs x9, x11, x0; mul x12, x0, x11; umulh x11, x11, x0; sbcs x0, x0, x5; sbcs x10, x11, x5; sbcs x0, x6, x10; sbcs x12, x12, x5; sbcs x2, x1, x0; sbcs x2, x3, x2; adds x10, x4, x12; adcs x7, x0, x11; adcs x4, x11, x9; adcs x12, x7, x9; adcs x4, x5, x9; adcs x9, x4, x2; adcs x4, x0, x9")
T(55, "adc x5, xzr, xzr; adc x1, x0, xzr; subs x10, x5, x12; umulh x5, x12, x3; adc x5, x6, xzr")
T(56, "sbc x0, x1, x11; adcs x6, x6, x6; adcs x4, x12, x12; adcs x4, x2, x4; adcs x4, x1, x5; adcs x0, x7, x3; adcs x2, x5, x11; adcs x10, x10, x7; adcs x3, x10, x0; adcs x3, x12, x5; adcs x0, x7, x2; adcs x6, x2, x4")
T(57, "sbcs x0, x2, x4; sbcs x0, x10, x3; sbcs x3, x11, x12; sbcs x0, x0, x2; sbcs x9, x10, x3; sbcs x10, x6, x12; sbcs x1, x12, x0; sbcs x0, x5, x1")
T(58, "adds x7, x1, x5; adcs x3, x3, x12; adcs x1, x4, x12; sbcs x4, x1, x0; subs x12, x6, x12; sbcs x12, x4, x6; sbcs x6, x5, x9; sbcs x6, x6, x2; sbcs x6, x6, x6; sbcs x2, x11, x0; adc x4, x12, xzr")
T(59, "sbcs x1, x10, xzr; umulh x10, x7, x9; mul x11, x7, x9; adds x1, x6, x9; adcs x4, x10, x11; adcs x11, x5, x1; adcs x11, x9, x11; adcs x3, x10, x4; adcs x4, x7, x12; adcs x5, x9, x10; adcs x7, x10, x3")
static void (*const tests[])(uint64_t *) = {t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, t14, t15, t16, t17, t18, t19, t20, t21, t22, t23, t24, t25, t26, t27, t28, t29, t30, t31, t32, t33, t34, t35, t36, t37, t38, t39, t40, t41, t42, t43, t44, t45, t46, t47, t48, t49, t50, t51, t52, t53, t54, t55, t56, t57, t58, t59};

#define EXPECTED 0xfc15601959bf570aull

int main(void) {
    uint64_t s = 88172645463325252ull, all = 0;
    static const uint64_t edge[] = {0, 1, ~0ull, 1ull << 63, (1ull << 63) - 1, 0xffffffff, 1ull << 32};
    for (int t = 0; t < (int) (sizeof tests / sizeof *tests); t++) {
        uint64_t h = 1469598103934665603ull;
        for (int k = 0; k < 40; k++) {
            uint64_t r[13];
            for (int i = 0; i < 13; i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; r[i] = s % 3 ? s : edge[(s >> 8) % 7]; }
            r[12] = (s >> 20 & 15) << 28;
            tests[t](r);
            for (int i = 0; i < 13; i++) h = (h ^ r[i]) * 1099511628211ull;
        }
        all ^= h * (t + 1);
    }
    printf("%s carry chains: %016lx\n", all == EXPECTED ? "PASS" : "FAIL", all);
    return all != EXPECTED;
}
