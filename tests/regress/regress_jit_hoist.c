// Regression test for #669: the arm64 JIT's hoisted window checks.
//
// A loop block checks the base registers its body never writes once, before
// the head (63254f9e). Two faults made that a livelock - the guest thread
// spun at 100% CPU with no syscalls, forever:
//
//   A  Every load/store's Rn counted as such a base, also a register-offset
//      `str x1, [x0, x19]`, whose Rn may hold anything: busybox ash's `shift`
//      keeps dst - src = -8 there, so the check at the head always failed.
//   B  A failed check sent the block through its own slot - into the same
//      code, to fail the same check again - instead of running it as gadgets.
//
// copy_down() is A (ash's shift loop, in the same instructions); high_base()
// is B on its own: an immediate-offset base above the 2^35 window, which is
// legitimately invariant and outside. Each loop is entered many times so it
// gets hot. A livelock never returns, so the caller must bound the run
// (run.sh: `timeout`); a finished run prints PASS.
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

// a[1..] down to a[0..], up to and including the 0 that ends it - shiftcmd's
// `while ((*ap1++ = *ap2++) != NULL)` as busybox compiles it.
__attribute__((noinline)) static void copy_down(long *a) {
    long *src = a + 1;
    long diff = (char *) a - (char *) src;   // -8: a register-offset Rn, not a pointer
    long v;
    __asm__ volatile("1: ldr %0, [%1]\n"
                     "   str %0, [%2, %1]\n"
                     "   add %1, %1, #8\n"
                     "   cbnz %0, 1b\n"
                     : "=&r"(v), "+r"(src)
                     : "r"(diff)
                     : "memory");
}

__attribute__((noinline)) static long high_base(volatile long *p, long n) {
    long s = 0;
    for (long i = 0; i < n; i++) { s += p[1]; p[1] = i; }
    return s;
}

int main(void) {
    int fail = 0;

    long a[9];
    for (int round = 0; round < 20000; round++) {
        for (int i = 0; i < 8; i++) a[i] = i + 1;
        a[8] = 0;
        copy_down(a);
        if (a[0] != 2 || a[6] != 8 || a[7] != 0) {
            printf("FAIL copy_down: round %d: a[0]=%ld a[6]=%ld a[7]=%ld\n", round, a[0], a[6], a[7]);
            fail = 1;
            break;
        }
    }
    if (!fail) printf("ok copy_down (register-offset Rn = -8)\n");

    volatile long *p = mmap((void *) 0x1000000000L, 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap 0x1000000000");
        fail = 1;
    } else {
        long s = 0;
        for (int k = 0; k < 20000; k++) s += high_base(p, 100);
        // the first call adds 0 + 0 + 1 + ... + 98; every later one starts
        // from the previous call's p[1] = 99
        long want = 98 * 99 / 2 + 19999L * (99 + 98 * 99 / 2);
        if (s != want) {
            printf("FAIL high_base: %ld, expected %ld\n", s, want);
            fail = 1;
        } else {
            printf("ok high_base (base %p above the window)\n", (void *) p);
        }
    }

    puts(fail ? "FAIL" : "PASS");
    return fail;
}
