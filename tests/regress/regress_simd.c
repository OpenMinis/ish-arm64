// Every data processing instruction of ARMv8.0 on vector and floating point registers, against what a real processor
// answered: regress_simd.h has a sum of the results for each run of instructions that differ in bits 16 to 22 only (the
// amount of a shift, the index of an element). FPSR is left out: the engines do not keep it.
//
// With an argument it prints the table instead, with the sums of the machine it runs on. A new table is made on a real
// ARM64 processor (Linux or macOS), never in the guest.
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

struct run { uint32_t first, count, sum; };
static const struct run runs[] = {
#include "regress_simd.h"
};
#define RUNS (sizeof(runs) / sizeof(runs[0]))

struct in { uint8_t v[4][16]; uint64_t x, nzcv; };
struct out { uint8_t v[2][16]; uint64_t x[2], nzcv; };
// Fills the registers, calls the code and says what is in Rd: v0 or v13, x0 or x13.
void run_one(const void *code, const struct in *in, struct out *out);
#define STRING_(x) #x
#define STRING(x) STRING_(x)
#define NAME STRING(__USER_LABEL_PREFIX__) "run_one"
__asm__(".text\n.globl " NAME "\n.p2align 4\n" NAME ":\n"
    "stp x29, x30, [sp, #-96]!\nstp x19, x20, [sp, #16]\nstp d8, d9, [sp, #32]\nstp d10, d11, [sp, #48]\n"
    "stp d12, d13, [sp, #64]\nstp d14, d15, [sp, #80]\nmov x19, x2\nmov x9, x0\nmov x10, x1\n"
    "ldp q0, q1, [x10]\nldp q2, q3, [x10, #32]\n"
    // Rm is v2 or v18, or v13, v6 or v22; the tables of TBL go up to v4 and v15.
    "eor v4.16b, v1.16b, v2.16b\nmov v18.16b, v2.16b\n"
    "mov v12.16b, v1.16b\nmov v13.16b, v0.16b\neor v14.16b, v2.16b, v3.16b\neor v15.16b, v0.16b, v3.16b\n"
    "eor v6.16b, v0.16b, v2.16b\neor v22.16b, v1.16b, v3.16b\n"
    "ldp x1, x11, [x10, #64]\nmov x0, x1\nmov x12, x1\nmov x13, x1\nmsr nzcv, x11\nblr x9\n"
    "mrs x14, nzcv\nstp q0, q13, [x19]\nstp x0, x13, [x19, #32]\nstr x14, [x19, #48]\n"
    "ldp d8, d9, [sp, #32]\nldp d10, d11, [sp, #48]\nldp d12, d13, [sp, #64]\nldp d14, d15, [sp, #80]\n"
    "ldp x19, x20, [sp, #16]\nldp x29, x30, [sp], #96\nret\n");

static sigjmp_buf back;
static void illegal(int sig) { (void) sig; siglongjmp(back, 1); }

static uint64_t seed = 88172645463325252ull;
static uint64_t next(void) { seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17; return seed; }

#define SETS 14
static struct in sets[SETS];
static void fill(void) {
    // Zeros, infinities, NaNs, the smallest and the largest, and what is near the limits of the integers
    static const uint32_t singles[] = {0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc12345, 1, 0x807fffff,
        0x7f7fffff, 0x3f800000, 0xbf800000, 0x4f000000, 0xcf000000, 0x5f000000, 0x3effffff, 0x3f000000, 0x40200000, 0xc0200000, 0x4f7fffff};
    static const uint64_t doubles[] = {0, 1ull << 63, 0x7ffull << 52, 0xfffull << 52, 0x7ff8ull << 48, 0x7ff0000000000001ull, 1,
        0x800fffffffffffffull, 0x7fefffffffffffffull, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x43e0000000000000ull,
        0xc3e0000000000000ull, 0x41e0000000000000ull, 0x3fdfffffffffffffull, 0x3fe0000000000000ull, 0x4004000000000000ull,
        0x47efffffffffffffull, 0x3690000000000000ull, 0x380fffffffffffffull};
    static const uint8_t bytes[] = {0, 1, 0x7f, 0x80, 0xff, 0x81, 0x7e, 0xfe, 2, 0x40, 0xc0, 0x3f};
    for (int i = 0; i < SETS; i++) {
        for (int r = 0; r < 4; r++) {
            uint8_t *v = sets[i].v[r];
            for (int k = 0; k < 16; k += 8) { uint64_t n = next(); memcpy(v + k, &n, 8); }
            for (int k = 0; k < 16 && i >= 2 && i < 5; k++) v[k] = bytes[next() % sizeof(bytes)];
            for (int k = 0; k < 16 && i == 5; k += 2) { int16_t n = (int16_t) ((int) (next() % 70) - 35); memcpy(v + k, &n, 2); }
            for (int k = 0; k < 16 && i == 6; k++) v[k] = (uint8_t) (next() % 24 - 12);
            for (int k = 0; k < 16 && (i == 7 || i == 8); k += 4) { float n = (float) (int32_t) next() / (i == 7 ? 33554432.0f : 0.25f); memcpy(v + k, &n, 4); }
            for (int k = 0; k < 16 && (i == 9 || i == 10); k += 8) { double n = (double) (int64_t) next() / (i == 9 ? 144115188075855872.0 : 2147483648.0); memcpy(v + k, &n, 8); }
            for (int k = 0; k < 16 && (i == 11 || i == 12); k += 4) memcpy(v + k, &singles[next() % 20], 4);
            for (int k = 0; k < 16 && i == 13; k += 8) memcpy(v + k, &doubles[next() % 20], 8);
        }
        uint64_t x = next();
        sets[i].x = i & 1 ? x : (uint64_t) (int64_t) (int32_t) x;
        sets[i].nzcv = (next() & 15) << 28;
    }
}

// The same with Rd = 13, Rn = 12 and, where it is v2, Rm = Rd (v6 for an element of a halfword, whose Rm has four bits).
static uint32_t other(uint32_t word) {
    uint32_t to = (word & ~0x3ffu) | 12 << 5 | 13;
    int m = word >> 16 & 31, halfword = (word >> 22 & 3) == 1;
    int element = (word & 0x8f000400) == 0x0f000000, three = element || (word & 0xdf000000) == 0x1f000000;
    if ((word & 0xdf000000) == 0x1e000000)
        three |= (word & 0x00200000) && (word & 0xc00);
    else
        three |= ((word & 0x8f200000) == 0x0e200000 && (word & 0xc00) != 0x800) || (word & 0xbf208c00) == 0x0e000800 ||     // ZIP
            (word & 0xbfe08400) == 0x2e000000;      // EXT
    if (three && m == 2)
        return (to & ~0x1f0000u) | (element && halfword ? 6 : 13) << 16;
    if (three && m == 18 && element && halfword)
        return (to & ~0x1f0000u) | 22 << 16;
    return to;
}

static uint32_t sum_of(const uint32_t *code) {
    uint64_t sum = 14695981039346656037ull;
    for (volatile int i = 0; i < SETS; i++) {
        struct out out = {0};
        if (sigsetjmp(back, 1))
            return 1;
        run_one(code, &sets[i], &out);
        for (size_t k = 0; k < sizeof(out); k++)
            sum = (sum ^ ((uint8_t *) &out)[k]) * 1099511628211ull;
    }
    return (uint32_t) (sum ^ sum >> 32);
}

int main(int argc, char **argv) {
    (void) argv;
    struct sigaction action = {.sa_handler = illegal, .sa_flags = SA_NODEFER};
    sigaction(SIGILL, &action, NULL);
    fill();
    size_t words = 0;
    for (size_t r = 0; r < RUNS; r++)
        words += runs[r].count;
    size_t size = words * 16;       // two instructions, each with a return
    uint32_t *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0), *at = code;
    if (code == MAP_FAILED)
        return perror("mmap"), 1;
    for (size_t r = 0; r < RUNS; r++) {
        for (uint32_t i = 0; i < runs[r].count; i++) {
            uint32_t word = runs[r].first + (i << 16);
            int compares = (word & 0xff203c00) == 0x1e202000;       // FCMP: no Rd
            *at++ = word, *at++ = 0xd65f03c0;
            *at++ = compares ? word : other(word), *at++ = 0xd65f03c0;
        }
    }
    if (mprotect(code, size, PROT_READ | PROT_EXEC) != 0)
        return perror("mprotect"), 1;
    __builtin___clear_cache((char *) code, (char *) code + size);
    int good = 0, bad = 0;
    at = code;
    for (size_t r = 0; r < RUNS; r++) {
        uint32_t sum = 0, missing = 0;
        for (uint32_t i = 0; i < 2 * runs[r].count; i++, at += 2) {
            uint32_t one = sum_of(at);
            if (one == 1 && !missing)
                missing = *at;
            sum = (sum << 5 | sum >> 27) ^ one;
        }
        if (argc > 1)
            printf("{0x%08x, %u, 0x%08x},%s", runs[r].first, runs[r].count, sum, r % 4 == 3 || r + 1 == RUNS ? "\n" : " ");
        else if (sum == runs[r].sum)
            good++;
        else if (++bad <= 20)
            printf(missing ? "FAIL: 0x%08x (%u): 0x%08x is an illegal instruction\n" : "FAIL: 0x%08x (%u): wrong result\n", runs[r].first, runs[r].count, missing);
    }
    if (argc == 1)
        printf("%d passed, %d failed (runs, of %zu instructions)\n", good, bad, words);
    return bad != 0;
}
