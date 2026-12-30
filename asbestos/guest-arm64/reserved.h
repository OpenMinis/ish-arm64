// Instruction words that ARMv8 leaves without a meaning, in the groups whose
// decoders look at a few bits only and take the rest as it is. A program that
// jumps into its data meets them. They are SIGILL for the guest: a gadget has
// nothing sensible to do, and the JIT gives most words to the host nearly as
// they are, where one of these ends the app.
// Checked for all 2^22 words of a few registers each: what is refused here the
// host refuses, too, and what the JIT emits for the others the host knows.
#ifndef GUEST_ARM64_RESERVED_H
#define GUEST_ARM64_RESERVED_H

#include <stdbool.h>
#include <stdint.h>

// Vectors. Lanes of 64 bits need a register of 128: `one` says that it would
// be a single lane, which is no vector.
static inline bool arm64_reserved_vector(uint32_t x) {
    const unsigned Q = x >> 30 & 1, U = x >> 29 & 1, size = x >> 22 & 3;
    const bool one = size == 3 && !Q;
    if (x >> 24 & 1) {
        if ((x & 0x00800400) != 0x400)
            return false;                           // by element
        const unsigned immh = x >> 19 & 15, op = x >> 11 & 31;
        if (immh == 0)                              // movi mvni orr bic fmov
            return !(op & 1) && op == 30 && U && !Q;
        switch (op) {
            case 0x00: case 0x02: case 0x04: case 0x06: case 0x0A: case 0x0E:
                return immh >= 8 && !Q;             // shifts that keep the size
            case 0x08: case 0x0C:                   // sri, sqshlu
                return !U || (immh >= 8 && !Q);
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x14:
                return immh >= 8;                   // to half and to double the size
            case 0x1C: case 0x1F:                   // scvtf fcvtzs ... (fixed point)
                return immh == 1 || (immh >= 8 && !Q);
        }
        return true;
    }
    if (!(x >> 21 & 1)) {
        if ((x & 0x8400) == 0x400 && size == 0) {   // dup smov umov ins
            const unsigned imm5 = x >> 16 & 31, imm4 = x >> 11 & 15;
            if ((imm5 & 15) == 0)
                return true;
            if (U)
                return !Q;
            switch (imm4) {
                case 0: case 1: return (imm5 & 7) == 0 && !Q;
                case 3: return !Q;
                case 5: return (imm5 & (Q ? 7 : 3)) == 0;
                case 7: return Q ? (imm5 & 7) != 0 : (imm5 & 7) == 0;
            }
            return true;
        }
        if ((x & 0x8400) != 0)
            return false;
        if (U)                                      // ext
            return size != 0 || (!Q && (x >> 11 & 15) >= 8);
        if ((x & 0x800) == 0)                       // tbl tbx
            return size != 0;
        return (x >> 12 & 3) == 0 || one;           // uzp trn zip
    }
    if (x & 0x400) {                                // three of the same kind
        switch (x >> 11 & 31) {
            case 0x00: case 0x02: case 0x04: case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x12: case 0x14: case 0x15:
                return size == 3;
            case 0x01: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x10: case 0x11:
                return one;
            case 0x13: return U ? size != 0 : size == 3;    // pmul, mul
            case 0x16: return size == 0 || size == 3;       // sqdmulh sqrdmulh
            case 0x17: return U || one;                     // addp
        }
        return false;
    }
    if ((x & 0x001E0C00) == 0x800) {                // two registers
        switch (x >> 12 & 31) {
            case 0x00: return size >= (U ? 2 : 3);          // rev32, rev64
            case 0x01: return U || size != 0;               // rev16
            case 0x02: case 0x04: case 0x06: case 0x12: case 0x14: return size == 3;
            case 0x03: case 0x07: case 0x08: case 0x09: case 0x0B: return one;
            case 0x05: return size > U;                     // cnt, not and rbit
            case 0x0A: return U || one;                     // cmlt
            case 0x13: return !U || size == 3;              // shll
        }
        return false;
    }
    if ((x & 0x001E0C00) == 0x00100800) {           // across the lanes
        switch (x >> 12 & 31) {
            case 0x03: case 0x0A: case 0x1A: return size == 3 || (size == 2 && !Q);
            case 0x1B: return U || size == 3 || (size == 2 && !Q);
        }
        return false;
    }
    return false;
}

static inline bool arm64_reserved(uint32_t x) {
    const unsigned sf = x >> 31, opc = x >> 29 & 3, imm6 = x >> 10 & 63, N = x >> 22 & 1;
    switch (x >> 24 & 0x1F) {
        case 0x08:                                  // casp of pairs that begin with an odd one
            return (x & 0xBFA07C00u) == 0x08207C00u && (x & 0x10001) != 0;
        case 0x0E: case 0x0F:
            return !sf && arm64_reserved_vector(x);
        case 0x1E:                                  // fcvt to the kind it is
            return opc == 0 && !sf && ((x & 0xFFFFFC00u) == 0x1E224000u || (x & 0xFFFFFC00u) == 0x1E62C000u);
        // ---- integers
        case 0x11:                                  // add, sub (immediate)
            return x >> 23 & 1;
        case 0x12: {
            if (x >> 23 & 1)                        // movn movz movk
                return opc == 1 || (!sf && N);
            unsigned ones = N << 6 | (~imm6 & 63);  // and orr eor ands (immediate)
            if ((!sf && N) || ones < 2)
                return true;
            unsigned levels = (1u << (31 - __builtin_clz(ones))) - 1;
            return (imm6 & levels) == levels;
        }
        case 0x13:
            if (sf != N || (!sf && imm6 >= 32))
                return true;
            if (x >> 23 & 1)                        // extr
                return opc != 0 || (x >> 21 & 1);
            return opc == 3 || (!sf && (x >> 16 & 63) >= 32);   // sbfm bfm ubfm
        case 0x0A:                                  // and bic orr orn eor eon ands bics
            return !sf && imm6 >= 32;
        case 0x0B:
            if (x >> 21 & 1)                        // add, sub (extended)
                return (x >> 22 & 3) != 0 || (x >> 10 & 7) > 4;
            return (x >> 22 & 3) == 3 || (!sf && imm6 >= 32);
        case 0x1A: {
            const unsigned S = x >> 29 & 1, op = x >> 30 & 1;
            switch (x >> 21 & 7) {
                case 0:                             // adc sbc
                    return imm6 != 0 && (x & 0xFFE07C10u) != 0xBA000400u && (x & 0xFFFFBC1Fu) != 0x3A00080Du;
                case 2:                             // ccmn ccmp
                    return !S || (x & 0x410) != 0;
                case 4:                             // csel csinc csinv csneg
                    return S || (x & 0x800) != 0;
                case 6:
                    if (S)
                        return true;
                    if (!op) {                      // udiv sdiv, shifts, crc32, pacga
                        if (imm6 >= 16 && imm6 < 24)
                            return sf != ((imm6 & 3) == 3);
                        return !(imm6 == 2 || imm6 == 3 || (imm6 >= 8 && imm6 < 12) || (imm6 == 12 && sf));
                    }
                    if ((x >> 16 & 31) == 0)        // rbit rev clz cls
                        return imm6 > 5 || (imm6 == 3 && !sf);
                    return (x >> 16 & 31) != 1 || !sf || imm6 > 17;      // pointer authentication
            }
            return true;
        }
        case 0x1B: {                                // madd and the long ones, smulh umulh
            const unsigned op31 = x >> 21 & 7, o0 = x >> 15 & 1;
            if (opc != 0)
                return true;
            return !(op31 == 0 || (sf && (op31 == 1 || op31 == 5 || ((op31 == 2 || op31 == 6) && !o0))));
        }
    }
    return false;
}

#endif
