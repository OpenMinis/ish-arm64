// Add, sub and cmp with an extended register, with and without sp as the first
// operand: the forms that have gadgets of their own (gen.c, "sp is regs[31]").
#include <stdio.h>
#include <stdint.h>
int main(void) {
    uint64_t v[] = {0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000, 0x8000000000000000, ~0ull, 0x123456789abcdef0};
    uint64_t h = 0; int bad = 0;
    for (int i = 0; i < 9; i++) for (int j = 0; j < 9; j++) {
        uint64_t a = v[i], b = v[j], r, f;
#define T(insn, want) __asm__(insn : "=r"(r) : "r"(a), "r"(b)); if (r != (uint64_t)(want)) { bad++; printf("%s a=%lx b=%lx got %lx want %lx\n", insn, a, b, r, (uint64_t)(want)); }
        T("add %0, %1, %w2, uxtw", a + (uint32_t) b)
        T("add %0, %1, %w2, uxtw #3", a + ((uint64_t)(uint32_t) b << 3))
        T("add %0, %1, %w2, sxtw", a + (int64_t)(int32_t) b)
        T("add %0, %1, %w2, sxtw #4", a + ((int64_t)(int32_t) b << 4))
        T("sub %0, %1, %w2, sxtw #2", a - ((int64_t)(int32_t) b << 2))
        uint64_t sp; __asm__("mov %0, sp" : "=r"(sp));
        __asm__("add %0, sp, %1" : "=r"(r) : "r"(b)); if (r != sp + b) bad++, puts("add sp");
        __asm__("sub %0, sp, %1" : "=r"(r) : "r"(b)); if (r != sp - b) bad++, puts("sub sp");
        uint64_t near[] = {b, sp, sp - 1, sp + 1, sp - 0x1000};
        for (int k = 0; k < 5; k++) {
            uint64_t x = near[k], ls = 9, hi = 9, eq = 9;
            __asm__("mov %0, #0\n cmp sp, %1\n b.ls 1f\n b 2f\n1: mov %0, #1\n2:" : "=&r"(ls) : "r"(x) : "cc");
            __asm__("mov %0, #0\n cmp sp, %1\n b.hi 1f\n b 2f\n1: mov %0, #1\n2:" : "=&r"(hi) : "r"(x) : "cc");
            __asm__("cmp sp, %1\n nop\n cset %0, eq" : "=r"(eq) : "r"(x) : "cc");
            if (ls != (sp <= x) || hi != (sp > x) || eq != (sp == x)) bad++, printf("cmp sp %lx %lx: %ld %ld %ld\n", sp, x, ls, hi, eq);
            __asm__("subs %0, sp, %1" : "=r"(r) : "r"(x) : "cc"); if (r != sp - x) bad++, puts("subs sp");
        }
    }
    printf(bad ? "FAIL extended register: %d\n" : "PASS extended register\n", bad);
    return bad != 0;
}
