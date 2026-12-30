#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "util/timer.h"
#include "misc.h"
#include "kernel/diag.h"
#include "kernel/errno.h"

// [INV-261109-03] Set by timer_thread around the callback.
static __thread struct timer *firing;
struct timer *timer_firing(void) {
    return firing;
}

// Fill the block before it goes back to malloc: a stale user then reads
// TIMER_DEAD_MAGIC (or whatever reused the block), never a live-looking timer.
static void timer_poison_free(struct timer *timer) {
    cond_destroy(&timer->changed);
    memset(timer, 0xde, sizeof(*timer));
    timer->magic = TIMER_DEAD_MAGIC;
    free(timer);
}

struct timer *timer_new(clockid_t clockid, timer_callback_t callback, void *data) {
//    assert(clockid == CLOCK_MONOTONIC || clockid == CLOCK_REALTIME);
    struct timer *timer = malloc(sizeof(struct timer));
    timer->clockid = clockid;
    timer->callback = callback;
    timer->was_set = NULL;
    timer->data = data;
    timer->active = false;
    timer->thread_running = false;
    lock_init(&timer->lock);
    cond_init(&timer->changed);
    timer->sets = 0;
    timer->dead = false;
    timer->magic = TIMER_LIVE_MAGIC;
    return timer;
}

void timer_free(struct timer *timer) {
    // [INV-261109-03] A freed (poisoned) or reused block: do not lock or free
    // it a second time, record who tried.
    uint32_t magic = __atomic_load_n(&timer->magic, __ATOMIC_RELAXED);
    if (magic != TIMER_LIVE_MAGIC) {
        ish_diag_timer_struct_bad(timer, DIAG_TIMER_CALL_DELETE, magic);
        return;
    }
    lock(&timer->lock);
    timer->active = false;
    if (timer->thread_running) {
        timer->dead = true;
        notify(&timer->changed);
        unlock(&timer->lock);
    } else {
        unlock(&timer->lock);
        timer_poison_free(timer);
    }
}

void timer_retarget(struct timer *timer, void *from, void *to) {
    if (__atomic_load_n(&timer->magic, __ATOMIC_RELAXED) != TIMER_LIVE_MAGIC)
        return;
    lock(&timer->lock);
    if (timer->data == from)
        timer->data = to;
    unlock(&timer->lock);
}

static void *timer_thread(void *param) {
    struct timer *timer = param;
    lock(&timer->lock);
    while (true) {
        struct timespec remaining = timespec_subtract(timer->end, timespec_now(timer->clockid));
        while (timer->active && timespec_positive(remaining)) {
            // Not a sleep that a signal interrupts: one that came just before it was lost, and the timer went by its old time.
            if (remaining.tv_sec > 24 * 60 * 60)
                remaining.tv_sec = 24 * 60 * 60;
            wait_for_ignore_signals(&timer->changed, &timer->lock, &remaining);
            remaining = timespec_subtract(timer->end, timespec_now(timer->clockid));
        }
        if (timer->active) {
            unsigned sets = timer->sets;
            // Before the program hears of it: it may ask at once what is left.
            if (timespec_positive(timer->interval)) {
                timer->start = timer->end;
                timer->end = timespec_add(timer->start, timer->interval);
            } else {
                timer->active = false;
            }
            firing = timer;
            timer->callback(timer->data);
            firing = NULL;
            // The program may have had its signal and set the timer again while the callback was without the lock.
            if (timer->sets != sets)
                continue;
        }
        if (!timer->active)
            break;
    }
    timer->thread_running = false;
    ish_diag_add(DIAG_TIMER_THREADS_LIVE, (uint64_t) -1);   // [FIX-261031-04]
    if (timer->dead)
        timer_poison_free(timer);
    else
        unlock(&timer->lock);
    return NULL;
}

static struct timer_spec timer_left(struct timer *timer, struct timespec now) {
    struct timer_spec spec = {.interval = timer->interval};
    struct timespec left = timespec_subtract(timer->end, now);
    if (timer->active && timespec_positive(left))
        spec.value = left;
    else if (timer->active)
        spec.value.tv_nsec = 1000;  // it is about to: no 0, also in microseconds
    return spec;
}

void timer_get(struct timer *timer, struct timer_spec *spec) {
    lock(&timer->lock);
    *spec = timer_left(timer, timespec_now(timer->clockid));
    unlock(&timer->lock);
}

int timer_set(struct timer *timer, struct timer_spec spec, struct timer_spec *oldspec) {
    uint32_t magic = __atomic_load_n(&timer->magic, __ATOMIC_RELAXED);
    if (magic != TIMER_LIVE_MAGIC) {   // [INV-261109-03] see timer_free
        ish_diag_timer_struct_bad(timer, DIAG_TIMER_CALL_SETTIME, magic);
        return _EINVAL;
    }
    lock(&timer->lock);
    struct timespec now = timespec_now(timer->clockid);
    if (oldspec != NULL)
        *oldspec = timer_left(timer, now);

    timer->start = now;
    timer->end = timespec_add(timer->start, spec.value);
    timer->interval = spec.interval;
    timer->active = !timespec_is_zero(spec.value);
    timer->sets++;
    if (timer->was_set != NULL)
        timer->was_set(timer->data);
    if (timer->thread_running) {
        notify(&timer->changed);
    } else if (timer->active) {
        timer->thread_running = true;
        ish_diag_add(DIAG_TIMER_THREADS_LIVE, 1);   // [FIX-261031-04] ended in timer_thread
        pthread_create(&timer->thread, NULL, timer_thread, timer);
        pthread_detach(timer->thread);
    }
    unlock(&timer->lock);
    return 0;
}
