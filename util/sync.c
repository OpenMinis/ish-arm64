#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include "kernel/task.h"
#include "util/sync.h"
#include "debug.h"
#include "platform/platform.h"
#include "kernel/errno.h"

#if LOCK_SLOW_TRACE
int g_lock_slow_trace = 0;
__attribute__((constructor)) static void init_lock_slow_trace(void) {
    g_lock_slow_trace = getenv("ISH_LOCK_TRACE") ? 1 : 0;
}
#endif

void cond_init(cond_t *cond) {
#ifdef _WIN32
    InitializeConditionVariable(&cond->cond);
#else
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#if __linux__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&cond->cond, &attr);
#endif
}
void cond_destroy(cond_t *cond) {
#ifdef _WIN32
    (void) cond;   // holds nothing
#else
    pthread_cond_destroy(&cond->cond);
#endif
}

static bool is_signal_pending(lock_t *lock) {
    if (!current)
        return false;
    if (lock != &current->sighand->lock)
        lock(&current->sighand->lock);
    bool pending = !!(current->pending & ~current->blocked);
    if (lock != &current->sighand->lock)
        unlock(&current->sighand->lock);
    return pending;
}

int wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    if (is_signal_pending(lock))
        return _EINTR;
    int err = wait_for_ignore_signals(cond, lock, timeout);
    if (err < 0)
        return _ETIMEDOUT;
    if (is_signal_pending(lock))
        return _EINTR;
    return 0;
}

int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout) {
#ifdef _WIN32
    px_blocking();   // a hypervisor VM's processor stops waiting (whp.c)
#endif
    if (current) {
        lock(&current->waiting_cond_lock);
        current->waiting_cond = cond;
        current->waiting_lock = lock;
        unlock(&current->waiting_cond_lock);
    }
    int rc = 0;
    // The host refuses a time that is none, at once and without letting the
    // lock go: who waits in a loop then keeps everybody else out for good.
    struct timespec sane;
    if (timeout != NULL) {
        sane = *timeout;
        if (sane.tv_nsec < 0 || sane.tv_nsec >= 1000000000)
            sane.tv_nsec = sane.tv_nsec < 0 ? 0 : 999999999;
        if (sane.tv_sec < 0)
            sane.tv_sec = sane.tv_nsec = 0;
        if (sane.tv_sec > 1000000000)
            sane.tv_sec = 1000000000;
        timeout = &sane;
    }
#if LOCK_DEBUG
    struct lock_debug lock_tmp = lock->debug;
    lock->debug = (struct lock_debug) { .initialized = lock->debug.initialized };
#endif
#ifdef _WIN32
    // SleepConditionVariableSRW waits whole milliseconds: round up, so a
    // short wait is not a spin
    const unsigned long infinite = 0xffffffff, error_timeout = 1460;
    unsigned long ms = infinite;
    if (timeout != NULL) {
        uint64_t ns = (uint64_t) timeout->tv_sec * 1000000000ull + (uint64_t) timeout->tv_nsec;
        uint64_t m = (ns + 999999) / 1000000;
        ms = m >= infinite ? infinite - 1 : (unsigned long) m;
    }
    if (!SleepConditionVariableSRW(&cond->cond, &lock->m, ms, 0) && GetLastError() == error_timeout)
        rc = ETIMEDOUT;
#else
    if (!timeout) {
        pthread_cond_wait(&cond->cond, &lock->m);
    } else {
#if __linux__
        struct timespec abs_timeout;
        clock_gettime(CLOCK_MONOTONIC, &abs_timeout);
        abs_timeout.tv_sec += timeout->tv_sec;
        abs_timeout.tv_nsec += timeout->tv_nsec;
        if (abs_timeout.tv_nsec >= 1000000000) {
            abs_timeout.tv_sec++;
            abs_timeout.tv_nsec -= 1000000000;
        }
        rc = pthread_cond_timedwait(&cond->cond, &lock->m, &abs_timeout);
#elif __APPLE__
        rc = pthread_cond_timedwait_relative_np(&cond->cond, &lock->m, timeout);
#else
#error Unimplemented pthread_cond_wait relative timeout.
#endif
    }
#endif
#if LOCK_DEBUG
    lock->debug = lock_tmp;
#endif

    if (current) {
        lock(&current->waiting_cond_lock);
        current->waiting_cond = NULL;
        current->waiting_lock = NULL;
        unlock(&current->waiting_cond_lock);
    }
    if (rc == ETIMEDOUT)
        return _ETIMEDOUT;
    return 0;
}

void notify(cond_t *cond) {
#ifdef _WIN32
    WakeAllConditionVariable(&cond->cond);
#else
    pthread_cond_broadcast(&cond->cond);
#endif
}
void notify_once(cond_t *cond) {
#ifdef _WIN32
    WakeConditionVariable(&cond->cond);
#else
    pthread_cond_signal(&cond->cond);
#endif
}

__thread sigjmp_buf unwind_buf;
__thread bool should_unwind = false;

void sigusr1_handler() {
    if (should_unwind) {
        should_unwind = false;
        siglongjmp(unwind_buf, 1);
    }
}

// This is how you would mitigate the unlock/wait race if the wait
// is async signal safe. wait_for *should* be safe from this race
// because of synchronization involving the waiting_cond_lock.
#if 0
    sigset_t sigusr1;
    sigemptyset(&sigusr1);
    sigaddset(&sigusr1, platform_interrupt_signal());

    if (current) {
        if (sigsetjmp(unwind_buf, 1)) {
            return _EINTR;
        }
        should_unwind = true;
        sigprocmask(SIG_BLOCK, &sigusr1, NULL);
        if (lock != &current->sighand->lock)
            lock(&current->sighand->lock);
        bool pending = !!(current->pending & ~current->blocked);
        if (lock != &current->sighand->lock)
            unlock(&current->sighand->lock);
        sigprocmask(SIG_UNBLOCK, &sigusr1, NULL);
        if (pending) {
            should_unwind = false;
            return _EINTR;
        }
    }
#endif

