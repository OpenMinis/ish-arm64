// Touching guest memory by the address the host has it at. A page of a file can be
// gone at any time, as anybody can cut a file that is mapped: the host raises SIGBUS
// for that, and without this it would end every guest.
#ifndef KERNEL_TOUCH_H
#define KERNEL_TOUCH_H
#include <stdbool.h>
#include <stddef.h>

#if !defined(_WIN32) && !defined(PLATFORM_NT)   // a mapped file cannot be cut there
#include <setjmp.h>
#include <stdatomic.h>

struct touch {
    const char *guest;   // the side that may be gone
    size_t size;
    jmp_buf back;
};
extern __thread struct touch *volatile touching;

// Does what follows, which touches nothing else that may fault there, and takes and
// gives no lock. False if the page is gone; what it has set is not to be used then.
#define touch_guest(ptr, bytes, ...) ({ \
    struct touch _touch = {.guest = (const char *) (ptr), .size = (bytes)}; \
    bool _is_there = _setjmp(_touch.back) == 0; \
    if (_is_there) { \
        touching = &_touch; \
        atomic_signal_fence(memory_order_seq_cst); \
        __VA_ARGS__; \
        atomic_signal_fence(memory_order_seq_cst); \
        touching = NULL; \
    } \
    _is_there; \
})
#else
#define touch_guest(ptr, bytes, ...) ({ (void) (ptr); __VA_ARGS__; true; })
#endif

#endif
