#ifndef UTIL_TIMER_H
#define UTIL_TIMER_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <assert.h>
#include "util/sync.h"

static inline struct timespec timespec_now(clockid_t clockid) {
    assert(clockid == CLOCK_MONOTONIC || clockid == CLOCK_REALTIME);
    struct timespec now;
    clock_gettime(clockid, &now); // can't fail, according to posix spec
    return now;
}

// Monotonic nanoseconds for timestamps that only need to be good to a few
// milliseconds (progress marks, cache ages). On Windows the precise clock is a
// system call in a VM without an invariant TSC (3.5us a call); the tick count
// is read from shared memory.
static inline uint64_t coarse_now_ns(void) {
#ifdef PLATFORM_WINDOWS
    return px_uptime_ms() * 1000000ull;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000000ull + (uint64_t) now.tv_nsec;
#endif
}

static inline struct timespec timespec_add(struct timespec x, struct timespec y) {
    x.tv_sec += y.tv_sec;
    x.tv_nsec += y.tv_nsec;
    if (x.tv_nsec >= 1000000000) {
        x.tv_nsec -= 1000000000;
        x.tv_sec++;
    }
    return x;
}

static inline struct timespec timespec_subtract(struct timespec x, struct timespec y) {
    struct timespec result;
    if (x.tv_nsec < y.tv_nsec) {
        x.tv_sec -= 1;
        x.tv_nsec += 1000000000;
    }
    result.tv_sec = x.tv_sec - y.tv_sec;
    result.tv_nsec = x.tv_nsec - y.tv_nsec;
    return result;
}

static inline bool timespec_is_zero(struct timespec ts) {
    return ts.tv_sec == 0 && ts.tv_nsec == 0;
}

static inline bool timespec_positive(struct timespec ts) {
    return ts.tv_sec > 0 || (ts.tv_sec == 0 && ts.tv_nsec > 0);
}

static inline struct timespec timespec_normalize(struct timespec ts) {
    ts.tv_sec += ts.tv_nsec / 1000000000;
    ts.tv_nsec %= 1000000000;
    return ts;
}

// Called with the timer's lock, which it may let go of for a while.
typedef void (*timer_callback_t)(void *data);
struct timer {
    clockid_t clockid;
    struct timespec start;
    struct timespec end;
    struct timespec interval;

    bool active;
    bool thread_running;
    pthread_t thread;
    timer_callback_t callback;
    timer_callback_t was_set;   // NULL, or called when it is set, with its lock
    void *data;
    lock_t lock;
    cond_t changed;     // what the thread waits for: set again, or to go
    unsigned sets;      // how many times it was set
    _Atomic int setters;    // how many wait for the lock to set or free it
    uint64_t missed;    // for the callback: how many times more it would have gone off meanwhile

    bool dead; // set by timer_free, the thread will free the timer if this is set when it finishes
    // [INV-261109-03] TIMER_LIVE_MAGIC from timer_new until it is freed; the
    // block is then poisoned (TIMER_DEAD_MAGIC, 0xDE fill), so a later
    // timer_free / timer_set through a stale pointer is caught and skipped
    // instead of locking and freeing memory someone else may own.
    uint32_t magic;
};
#define TIMER_LIVE_MAGIC 0x4c524d54u    // "TMRL"
#define TIMER_DEAD_MAGIC 0xdeadf7eeu

struct timer *timer_new(clockid_t clockid, timer_callback_t callback, void *data);
void timer_free(struct timer *timer);
// [FIX-261120-04] If the timer's callback data is `from`, make it `to`. Waits
// for a callback that is running, so on return no fire uses `from` any more.
void timer_retarget(struct timer *timer, void *from, void *to);
// value is how long to wait until the next fire
// interval is how long after that to wait until the next fire (if non-zero)
// bizarre interface is based off setitimer, because this is going to be used
// to implement setitimer
struct timer_spec {
    struct timespec value;
    struct timespec interval;
};
int timer_set(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec);
// Its interval, and the time until it goes off next: 0 if it does not.
void timer_get(struct timer *timer, struct timer_spec *spec);
// [INV-261109-03] The timer whose callback this thread is running (NULL
// outside a callback), so a callback can check its data still belongs to it.
struct timer *timer_firing(void);

#endif
