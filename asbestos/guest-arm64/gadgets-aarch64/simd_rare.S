#include "gadgets.h"

.text

/*
 * SIMD instructions that few programs use (saturating arithmetic on single
 * elements, mostly, which image and audio codecs do for the end of a row):
 * the host's instruction with Vd = v2, Vn = v0, Vm = v1, found by gen.c
 * through its encoding. A test over all encodings against an arm64 CPU
 * (every one of ARMv8.0 with SIMD) made this list.
 *
 * Code stream: [gadget addr][rd | rn<<8 | rm<<16][address of the entry below]
 */
.gadget simd_rare
    ldp x8, x9, [_pc], #16
    add x13, _cpu, #CPU_fp
    ubfx x10, x8, #8, #5
    ubfx x11, x8, #16, #5
    and x14, x8, #0x1f
    ldr q0, [x13, x10, lsl #4]
    ldr q1, [x13, x11, lsl #4]
    ldr q2, [x13, x14, lsl #4]
    br x9
simd_rare_done:
    str q2, [x13, x14, lsl #4]
    gret

.macro rare insn:vararg
    \insn
    b simd_rare_done
.endm

.global NAME(simd_rare_insns)
.global NAME(simd_rare_insns_end)
.align 3
NAME(simd_rare_insns):

// three registers
.irp op, sqadd, uqadd, sqsub, uqsub
    rare \op b2, b0, b1
    rare \op h2, h0, h1
.endr
.irp op, sqshl, uqshl, sqrshl, uqrshl
    rare \op b2, b0, b1
    rare \op h2, h0, h1
    rare \op s2, s0, s1
    rare \op d2, d0, d1
.endr
rare srshl d2, d0, d1
rare urshl d2, d0, d1
rare cmtst d2, d0, d1
.irp op, sqdmulh, sqrdmulh
    rare \op h2, h0, h1
    rare \op s2, s0, s1
.endr
.irp op, fmulx, frecps, frsqrts
    rare \op s2, s0, s1
    rare \op d2, d0, d1
.endr
.irp op, fmaxnmp, fminnmp
    rare \op v2.2s, v0.2s, v1.2s
    rare \op v2.4s, v0.4s, v1.4s
    rare \op v2.2d, v0.2d, v1.2d
.endr
.irp op, sqdmlal, sqdmlsl, sqdmull
    rare \op s2, h0, h1
    rare \op d2, s0, s1
    rare \op v2.4s, v0.4h, v1.4h
    rare \op v2.2d, v0.2s, v1.2s
    rare \op\()2 v2.4s, v0.8h, v1.8h
    rare \op\()2 v2.2d, v0.4s, v1.4s
.endr

// by element
.irp op, sqdmlal, sqdmlsl, sqdmull
    .irp i, 0, 1, 2, 3, 4, 5, 6, 7
    rare \op s2, h0, v1.h[\i]
    .endr
    .irp i, 0, 1, 2, 3
    rare \op d2, s0, v1.s[\i]
    .endr
.endr
.irp op, sqdmulh, sqrdmulh
    .irp i, 0, 1, 2, 3, 4, 5, 6, 7
    rare \op h2, h0, v1.h[\i]
    .endr
    .irp i, 0, 1, 2, 3
    rare \op s2, s0, v1.s[\i]
    .endr
.endr
.irp i, 0, 1, 2, 3
    rare fmulx s2, s0, v1.s[\i]
    rare fmulx v2.2s, v0.2s, v1.s[\i]
    rare fmulx v2.4s, v0.4s, v1.s[\i]
.endr
.irp i, 0, 1
    rare fmulx d2, d0, v1.d[\i]
    rare fmulx v2.2d, v0.2d, v1.d[\i]
.endr

// two registers
.irp op, sqabs, sqneg, suqadd, usqadd
    rare \op b2, b0
    rare \op h2, h0
    rare \op s2, s0
    rare \op d2, d0
.endr
.irp op, suqadd, usqadd
    .irp a, 8b, 16b, 4h, 8h, 2s, 4s, 2d
    rare \op v2.\a, v0.\a
    .endr
.endr
.irp op, frecpe, frsqrte, frecpx
    rare \op s2, s0
    rare \op d2, d0
.endr
rare fcvtxn s2, d0
.irp op, urecpe, ursqrte
    rare \op v2.2s, v0.2s
    rare \op v2.4s, v0.4s
.endr

// shifts by an immediate
.macro rare_shift_left op, t, bits
.set shift, 0
.rept \bits
    rare \op \t\()2, \t\()0, #shift
.set shift, shift + 1
.endr
.endm
.macro rare_shift_right op, t, from, bits
.set shift, 1
.rept \bits
    rare \op \t\()2, \from\()0, #shift
.set shift, shift + 1
.endr
.endm
.irp op, sqshl, uqshl, sqshlu
    rare_shift_left \op, b, 8
    rare_shift_left \op, h, 16
    rare_shift_left \op, s, 32
    rare_shift_left \op, d, 64
.endr
rare_shift_left sli, d, 64
rare_shift_right sri, d, d, 64
rare_shift_right srsra, d, d, 64
rare_shift_right ursra, d, d, 64
.irp op, sqshrn, uqshrn, sqrshrn, uqrshrn, sqshrun, sqrshrun
    rare_shift_right \op, b, h, 8
    rare_shift_right \op, h, s, 16
    rare_shift_right \op, s, d, 32
.endr
// The gadgets for these scale by a power of two that has to fit an integer
.irp op, fcvtzs, fcvtzu, scvtf, ucvtf
    rare \op d2, d0, #64
    rare \op s2, s0, #32
    rare \op s2, s0, #31
.endr
NAME(simd_rare_insns_end):

/*
 * SDOT, UDOT: quantized neural networks. The host may lack them (A11, A12),
 * see guest_arm64_hwcap().
 * Code stream: [gadget addr][rd | rn<<8 | rm<<16]
 */
// .inst: clang 14 (Debian 12) does not know dotprod in .arch_extension.
// Operands are always v2, v0, v1.
.macro make_dot name, word
.gadget \name
    ldr x8, [_pc]
    add _pc, _pc, #8
    ubfx x10, x8, #8, #5
    ubfx x11, x8, #16, #5
    and x9, x8, #0x1f
    add x13, _cpu, #CPU_fp
    ldr q0, [x13, x10, lsl #4]
    ldr q1, [x13, x11, lsl #4]
    ldr q2, [x13, x9, lsl #4]
    .inst \word
    str q2, [x13, x9, lsl #4]
    gret
.endm
.macro make_dots op, u
make_dot \op\()_2s, 0x0e819402 | \u << 29
make_dot \op\()_4s, 0x4e819402 | \u << 29
.irp i, 0, 1, 2, 3   // index: H (bit 11), L (bit 21)
make_dot \op\()_2s_\i, 0x0f81e002 | \u << 29 | (\i & 1) << 21 | (\i >> 1) << 11
make_dot \op\()_4s_\i, 0x4f81e002 | \u << 29 | (\i & 1) << 21 | (\i >> 1) << 11
.endr
.endm
make_dots sdot, 0
make_dots udot, 1
