#ifndef UTIL_CAS16_H
#define UTIL_CAS16_H
#include <stdbool.h>
#include <stdint.h>

// Compare-exchange of 16 aligned bytes. `expected` gets what was there.
static inline bool cas16(void *at, unsigned __int128 *expected, unsigned __int128 desired) {
#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)
    // GCC calls libatomic for this, which may take a lock that translated code knows nothing of.
    uint64_t low = (uint64_t) *expected, high = (uint64_t) (*expected >> 64);
    bool ok;
    __asm__ __volatile__("lock cmpxchg16b %1" : "=@ccz" (ok), "+m" (*(unsigned __int128 *) at), "+a" (low), "+d" (high)
                         : "b" ((uint64_t) desired), "c" ((uint64_t) (desired >> 64)) : "memory");
    *expected = (unsigned __int128) high << 64 | low;
    return ok;
#else
    return __atomic_compare_exchange_n((unsigned __int128 *) at, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
}

#endif
