// Regression test for the arm64 JIT's fastmem window on a process whose data
// lies above it (a static Go binary - gh - puts its heap at 2^38; the window
// is 2^35). Two faults in 51469d54 broke such a process at once (a host
// fault in the native code, the block restarted from its start as a guest
// SIGSEGV, or Go's "malloc deadlock" / "unexpected return pc"):
//
//   A  A guest register's window check was done once per segment. The check
//      of the first access failed into the TLB slow path, which did the
//      access and came back; the next access on the same register was
//      skipped as "checked" and went to x30 + register, far outside the
//      alias and its guards. Only a hoisted check, which fails into the
//      gadgets, may be remembered that way.
//   B  The TLB hit test of the live-flags mode (the default) shifted the
//      address's distance from the entry's page by 44 instead of 12, so
//      any page within 16 TB above the entry's page passed as a hit and
//      the access went to the other page's host memory.
//
// two_accesses() is A: two accesses through one base register in one
// straight-line block. same_slot() is B: two pages above the window, 2^38
// apart, hash to the same TLB entry (the index takes bits 12..37). The
// upper one is read first: its entry holds the lower page (the one the
// block's last access filled it with), the distance passed as a hit, and
// the read went 2^38 above the lower page's host memory. Both are run hot
// enough to be compiled; the checks are on the values, and a host fault
// shows as a guest SIGSEGV (rc 139).
#include <stdio.h>
#include <sys/mman.h>

__attribute__((noinline)) static long two_accesses(volatile long *p, long i) {
    long v = p[0];
    p[1] = v + i;
    return p[1];
}

__attribute__((noinline)) static long same_slot(volatile long *upper, volatile long *lower) {
    long u = upper[0];   // first: finds the lower page's entry
    long l = lower[0];
    return u * 3 + l;
}

static volatile long *map_at(unsigned long at) {
    volatile long *p = mmap((void *) at, 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        printf("FAIL mmap %#lx\n", at);
        return NULL;
    }
    return p;
}

int main(void) {
    int fail = 0;
    volatile long *p = map_at(0x4000000000UL);   // 2^38, above the window
    if (!p)
        return 1;

    p[0] = 5;
    long s = 0;
    for (long i = 0; i < 200000; i++)
        s += two_accesses(p, i);
    long want = 5 * 200000L + 199999L * 200000L / 2;
    if (s != want) {
        printf("FAIL two_accesses: %ld, expected %ld\n", s, want);
        fail = 1;
    } else {
        printf("ok two_accesses (base %p above the window)\n", (void *) p);
    }

    volatile long *q = map_at(0x8000000000UL);   // 2^39: p's TLB slot
    if (!q)
        return 1;
    p[0] = 7; q[0] = 11;
    s = 0;
    for (long i = 0; i < 200000; i++)
        s += same_slot(q, p);
    want = (11 * 3 + 7) * 200000L;
    if (s != want) {
        printf("FAIL same_slot: %ld, expected %ld\n", s, want);
        fail = 1;
    } else {
        printf("ok same_slot (%p and %p in one TLB slot)\n", (void *) p, (void *) q);
    }

    puts(fail ? "FAIL" : "PASS");
    return fail;
}
