#ifndef UTIL_SYNC_H
#define UTIL_SYNC_H

#include <stdatomic.h>
#include <pthread.h>
#include <stdbool.h>
#include <assert.h>
#include <setjmp.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include "misc.h"
#include "debug.h"
#include "kernel/sctimes.h"

// locks, implemented using pthread

#define LOCK_DEBUG 0

// What the locks below are made of. On Windows, winpthreads makes kernel
// objects (events, semaphores) for its mutexes, condition variables and
// rwlocks that only pthread_*_destroy gives back, and iSH frees the
// structures holding its locks without destroying them (tasks, fds, address
// spaces...): every guest process left about 40 behind, so a shell loop
// running /bin/true grew ish.exe by 30 handles and 0.4 MB a run until Minis'
// 2 GiB job limit killed it. Slim reader/writer locks and condition
// variables need no init or destroy and hold nothing.
#ifdef PLATFORM_WINDOWS
#ifdef _WINDOWS_
typedef SRWLOCK sync_srw_t;
typedef CONDITION_VARIABLE sync_cv_t;
#else
// windows.h stays out of iSH's sources (its macros collide with their
// names): the part of it the locks use, as it declares it
typedef struct _RTL_SRWLOCK { void *Ptr; } sync_srw_t;
typedef struct _RTL_CONDITION_VARIABLE { void *Ptr; } sync_cv_t;
__declspec(dllimport) void __stdcall InitializeSRWLock(sync_srw_t *);
__declspec(dllimport) void __stdcall AcquireSRWLockExclusive(sync_srw_t *);
__declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(sync_srw_t *);
__declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockExclusive(sync_srw_t *);
__declspec(dllimport) void __stdcall AcquireSRWLockShared(sync_srw_t *);
__declspec(dllimport) void __stdcall ReleaseSRWLockShared(sync_srw_t *);
__declspec(dllimport) unsigned char __stdcall TryAcquireSRWLockShared(sync_srw_t *);
__declspec(dllimport) void __stdcall InitializeConditionVariable(sync_cv_t *);
__declspec(dllimport) void __stdcall WakeConditionVariable(sync_cv_t *);
__declspec(dllimport) void __stdcall WakeAllConditionVariable(sync_cv_t *);
__declspec(dllimport) int __stdcall SleepConditionVariableSRW(sync_cv_t *, sync_srw_t *, unsigned long, unsigned long);
__declspec(dllimport) unsigned long __stdcall GetLastError(void);
#endif
typedef sync_srw_t sync_mutex_t;
typedef sync_cv_t sync_cond_t;
typedef sync_srw_t sync_rwlock_t;
#define SYNC_MUTEX_INITIALIZER {0}
#define SYNC_COND_INITIALIZER {0}
#define sync_mutex_init(m) InitializeSRWLock(m)
#define sync_mutex_lock(m) AcquireSRWLockExclusive(m)
#define sync_mutex_trylock(m) (TryAcquireSRWLockExclusive(m) ? 0 : EBUSY)
#define sync_mutex_unlock(m) ReleaseSRWLockExclusive(m)
#define sync_rwlock_init(l) (InitializeSRWLock(l), 0)
#define sync_rwlock_destroy(l) ((void) (l), 0)
#define sync_rwlock_rdlock(l) (AcquireSRWLockShared(l), 0)
#define sync_rwlock_tryrdlock(l) (TryAcquireSRWLockShared(l) ? 0 : EBUSY)
#define sync_rwlock_trywrlock(l) (TryAcquireSRWLockExclusive(l) ? 0 : EBUSY)
#define sync_rwlock_rdunlock(l) (ReleaseSRWLockShared(l), 0)
#define sync_rwlock_wrunlock(l) (ReleaseSRWLockExclusive(l), 0)
#else
typedef pthread_mutex_t sync_mutex_t;
typedef pthread_cond_t sync_cond_t;
typedef pthread_rwlock_t sync_rwlock_t;
#define SYNC_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define SYNC_COND_INITIALIZER PTHREAD_COND_INITIALIZER
#define sync_mutex_init(m) pthread_mutex_init(m, NULL)
#define sync_mutex_lock(m) pthread_mutex_lock(m)
#define sync_mutex_trylock(m) pthread_mutex_trylock(m)
#define sync_mutex_unlock(m) pthread_mutex_unlock(m)
#define sync_rwlock_init(l) pthread_rwlock_init(l, NULL)
#define sync_rwlock_destroy(l) pthread_rwlock_destroy(l)
#define sync_rwlock_rdlock(l) pthread_rwlock_rdlock(l)
#define sync_rwlock_tryrdlock(l) pthread_rwlock_tryrdlock(l)
#define sync_rwlock_trywrlock(l) pthread_rwlock_trywrlock(l)
#define sync_rwlock_rdunlock(l) pthread_rwlock_unlock(l)
#define sync_rwlock_wrunlock(l) pthread_rwlock_unlock(l)
#endif

// Slow-lock tracing: when enabled AND the ISH_LOCK_TRACE environment variable
// is set, lock() spins with trylock and reports any wait longer than 3s. Useful
// for diagnosing lock-order inversions and hangs.
//
// Compiled out by default. As a plain runtime `if` it could not be optimised
// away (the flag is a mutable global), so every lock() carried the branch and
// the inlined tracing body — a needless icache cost across the very many lock
// sites in the emulator. It also dragged current_pid() and the trace flag into
// anything that merely takes a lock, which broke linking for standalone tools
// such as tools/fakefsify that have no kernel task state to report.
//
// Enable for a debugging build with -DLOCK_SLOW_TRACE=1.
#ifndef LOCK_SLOW_TRACE
#define LOCK_SLOW_TRACE 0
#endif

typedef struct {
    sync_mutex_t m;
    pthread_t owner;
#if LOCK_DEBUG
    struct lock_debug {
        const char *file; // doubles as locked
        int line;
        int pid;
        bool initialized;
    } debug;
#endif
} lock_t;

static inline void lock_init(lock_t *lock) {
    sync_mutex_init(&lock->m);
#if LOCK_DEBUG
    lock->debug = (struct lock_debug) {
        .initialized = true,
    };
#endif
}

#if LOCK_DEBUG
#define LOCK_INITIALIZER {SYNC_MUTEX_INITIALIZER, 0, { .initialized = true }}
#else
#define LOCK_INITIALIZER {SYNC_MUTEX_INITIALIZER, 0}
#endif
#if LOCK_SLOW_TRACE
extern int g_lock_slow_trace; // set from ISH_LOCK_TRACE at startup
#endif
static inline void __lock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
#if LOCK_SLOW_TRACE
    if (g_lock_slow_trace) {
        struct timespec _s; clock_gettime(CLOCK_MONOTONIC, &_s);
        int spun = 0;
        while (sync_mutex_trylock(&lock->m) != 0) {
            struct timespec _b = {0, 200000}; nanosleep(&_b, NULL);
            struct timespec _n; clock_gettime(CLOCK_MONOTONIC, &_n);
            long ms = (_n.tv_sec-_s.tv_sec)*1000 + (_n.tv_nsec-_s.tv_nsec)/1000000;
            if (ms > 3000 && !spun) {
                spun = 1;
                extern int current_pid(void);
                fprintf(stderr, "[lockslow] pid=%d waiting >3s at %s:%d for lock=%p\n",
                        current_pid(), file, line, (void*)lock);
            }
        }
        lock->owner = pthread_self();
        goto done;
    }
#endif
    sync_mutex_lock(&lock->m);
    lock->owner = pthread_self();
#if LOCK_SLOW_TRACE
done:;
#endif
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(!lock->debug.file && "Attempting to recursively lock");
    lock->debug.file = file;
    lock->debug.line = line;
    extern int current_pid(void);
    lock->debug.pid = current_pid();
#endif
}
#define lock(lock) __lock(lock, __FILE__, __LINE__)
static inline void unlock(lock_t *lock) {
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(lock->debug.file && "Attempting to unlock an unlocked lock");
    lock->debug = (struct lock_debug) { .initialized = true };
#endif
    lock->owner = zero_init(pthread_t);
    sync_mutex_unlock(&lock->m);
}

static inline int trylock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
    int status = sync_mutex_trylock(&lock->m);
#if LOCK_DEBUG
    if (!status) {
        lock->debug.file = file;
        lock->debug.line = line;
        extern int current_pid(void);
        lock->debug.pid = current_pid();
    }
#endif
    return status;
}
#define trylock(lock) trylock(lock, __FILE__, __LINE__)

// conditions, implemented using pthread conditions but hacked so you can also
// be woken by a signal

typedef struct {
    sync_cond_t cond;
} cond_t;
#define COND_INITIALIZER ((cond_t) {SYNC_COND_INITIALIZER})

// Must call before using the condition
void cond_init(cond_t *cond);
// Must call when finished with the condition (currently doesn't do much but might do something important eventually I guess)
void cond_destroy(cond_t *cond);
// Releases the lock, waits for the condition, and reacquires the lock.
// Returns _EINTR if waiting stopped because the thread received a signal,
// _ETIMEDOUT if waiting stopped because the timout expired, 0 otherwise.
// Will never return _ETIMEDOUT if timeout is NULL.
int must_check wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Same as wait_for, except it will never return _EINTR
int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Wake up all waiters.
void notify(cond_t *cond);
// Wake up one waiter.
void notify_once(cond_t *cond);

// this is a read-write lock that prefers writers, i.e. if there are any
// writers waiting a read lock will block.
// on darwin pthread_rwlock_t is already like this, on linux you can configure
// it to prefer writers. not worrying about anything else right now.
typedef struct {
    sync_rwlock_t l;
    // 0: unlocked
    // -1: write-locked
    // >0: read-locked with this many readers
    atomic_int val;
    // writers spinning in __write_wrlock; see read_wrlock_behind_writer
    atomic_int writers;
    const char *file;
    int line;
    int pid;
    // Writers that are waiting for the readers to go; and what to do once
    // when one starts waiting (an address space's lock pokes the threads
    // that hold it while they run guest code: kernel/memory.c)
    atomic_int writers_waiting;
    void (*writer_waits)(void *);
    void *writer_waits_arg;
    // The hand-over to a writer: the last reader out signals here, and the
    // readers held back behind a writer wait here for it to have the lock.
    // Sleeping blind in between was most of the cost of a mapping change
    // to a program with threads running guest code (nanosleep of a
    // microsecond takes a hundred on macOS, of twenty takes forty-five).
    sync_mutex_t wait_m;
    sync_cond_t wait_c;
} wrlock_t;
// (wait_m held) wait for a signal, at most ns nanoseconds; true on timeout
static inline bool wrlock_wait_timed(wrlock_t *lock, long ns) {
#ifdef PLATFORM_WINDOWS
    const unsigned long error_timeout = 1460;
    return !SleepConditionVariableSRW(&lock->wait_c, &lock->wait_m, (unsigned long) ((ns + 999999) / 1000000), 0) &&
        GetLastError() == error_timeout;
#elif defined(__APPLE__)
    struct timespec ts = {0, ns};
    return pthread_cond_timedwait_relative_np(&lock->wait_c, &lock->wait_m, &ts) == ETIMEDOUT;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ns;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    return pthread_cond_timedwait(&lock->wait_c, &lock->wait_m, &ts) == ETIMEDOUT;
#endif
}
static inline void wrlock_wait_wake(wrlock_t *lock) {
    sync_mutex_lock(&lock->wait_m);
#ifdef PLATFORM_WINDOWS
    WakeAllConditionVariable(&lock->wait_c);
#else
    pthread_cond_broadcast(&lock->wait_c);
#endif
    sync_mutex_unlock(&lock->wait_m);
}
static inline void wrlock_init(wrlock_t *lock) {
    pthread_rwlockattr_t *pattr = NULL;
#if defined(__GLIBC__)
    pthread_rwlockattr_t attr;
    pattr = &attr;
    pthread_rwlockattr_init(pattr);
    pthread_rwlockattr_setkind_np(pattr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    if (pthread_rwlock_init(&lock->l, pattr)) __builtin_trap();
#else
    (void) pattr;
    if (sync_rwlock_init(&lock->l)) __builtin_trap();
#endif
    lock->val = lock->line = lock->pid = 0;
    lock->writers = 0;
    lock->file = NULL;
    lock->writers_waiting = 0;
    lock->writer_waits = NULL;
    lock->writer_waits_arg = NULL;
    sync_mutex_init(&lock->wait_m);
#ifdef PLATFORM_WINDOWS
    InitializeConditionVariable(&lock->wait_c);
#else
    pthread_cond_init(&lock->wait_c, NULL);
#endif
}

extern int current_pid(void);
static inline void wrlock_destroy(wrlock_t *lock) {
    if (sync_rwlock_destroy(&lock->l) != 0) __builtin_trap();
#ifndef PLATFORM_WINDOWS
    pthread_cond_destroy(&lock->wait_c);
    pthread_mutex_destroy(&lock->wait_m);
#endif
}
static inline void read_wrlock(wrlock_t *lock) {
    if (sync_rwlock_rdlock(&lock->l) != 0) __builtin_trap();
    assert(lock->val >= 0);
    lock->val++;
}
static inline void read_wrunlock(wrlock_t *lock) {
    assert(lock->val > 0);
    int left = atomic_fetch_sub(&lock->val, 1) - 1;
    if (sync_rwlock_rdunlock(&lock->l) != 0) __builtin_trap();
    // the last reader out wakes the writer waiting for that (__write_wrlock)
    if (left == 0 && atomic_load_explicit(&lock->writers_waiting, memory_order_acquire) > 0)
        wrlock_wait_wake(lock);
}
// Take the read lock again between JIT quanta, first giving a writer that
// is trying for the lock the chance to get it: wait while one is, but at most
// about a millisecond, so a writer that cannot win (one waiting for this very
// thread to reach a GC safepoint, say) never holds this thread up for long -
// a writer-preferring lock that blocked here deadlocked bun and claude.
static inline void wrlock_spin_hint(void) {
#if defined(__aarch64__)
    __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}
static inline bool wrlock_writer_about(wrlock_t *lock) {
    return atomic_load_explicit(&lock->writers, memory_order_relaxed) > 0 ||
        atomic_load_explicit(&lock->val, memory_order_relaxed) < 0;
}
static inline void read_wrlock_behind_writer(wrlock_t *lock) {
    if (wrlock_writer_about(lock)) {
        // A writer has the lock a few microseconds after the last reader is
        // out, and lets go of it a few later. Short sleeps, about a
        // millisecond in all: a busy wait here took the cores the writer's
        // work needed, and a shared condition variable had the dozen
        // readers waking each other (both measured slower).
        struct timespec ts = {0, 20000};
        for (int i = 0; i < 50 && atomic_load_explicit(&lock->writers, memory_order_relaxed); i++)
            nanosleep(&ts, NULL);
    }
    read_wrlock(lock);
}
static inline void __write_wrlock(wrlock_t *lock, const char *file, int line) {
    // Acquire the write lock without letting a *waiting* writer freeze out
    // readers (which macOS's writer-preferring pthread_rwlock does). We spin
    // on trywrlock instead of a blocking wrlock: while we're merely retrying
    // (not queued as a waiter), concurrent readers can still take the lock.
    //
    // This is load-bearing for the JIT: task_run_current holds mem->lock as a
    // READER for the duration of each JIT quantum and re-acquires it every
    // ~1024 blocks. Under a blocking writer-preferring wrlock, one thread
    // requesting the write lock (mmap/munmap/CoW, e.g. JSC's GC sweep) freezes
    // EVERY other JIT thread at its next read_wrlock — and if the writer is
    // itself waiting on those threads to reach a GC safepoint, the whole VM
    // deadlocks (observed intermittently in claude-cli startup). Spinning
    // keeps readers live so they can progress and release, letting the writer
    // eventually win a trylock.
    //
    // We must NEVER fall back to a blocking pthread_rwlock_wrlock here. That is
    // writer-preferring on macOS/iOS: the moment this thread queues as a waiter,
    // every subsequent reader blocks until we run — and if we (the writer, e.g.
    // JSC's GC doing an mmap/munmap sweep) are ourselves waiting for those
    // reader threads to reach a GC safepoint, the whole VM deadlocks. That is
    // exactly the intermittent claude/bun startup hang this trylock-spin exists
    // to prevent. It reproduces far more easily on-device (iOS): slower cores
    // mean JIT readers hold mem->lock across a longer quantum, so any bounded
    // spin budget is more likely to be exhausted and hit the blocking fallback.
    //
    // The original concern with an unbounded trylock-spin was burning a full
    // core (livelock) while readers are continuously present. We avoid that
    // WITHOUT ever blocking: back off to a steady sleep so the spinning writer
    // yields the CPU each iteration (it is not a busy-spin), and readers keep
    // making progress and releasing until the writer wins a trylock. This keeps
    // forward progress for readers guaranteed and the writer non-blocking.
    //
    // Not queueing has a cost of its own: readers that never stop running
    // never leave the lock free at the same moment, so the writer could
    // wait seconds (two .NET threads spinning on a runtime lock whose owner
    // sat in munmap kept officecli stalled for up to a minute). So the
    // writer announces itself in `writers`, and a JIT thread about to take
    // the lock again holds back for a moment (read_wrlock_behind_writer).
    //
    // The wait itself is a hand-over, not a sleep: the last reader out
    // signals wait_c (read_wrunlock), and the writer, once it has the lock,
    // signals the readers held back behind it (read_wrlock_behind_writer).
    // The timeouts are for a reader that went on running guest code since
    // the poke: it is poked again.
    atomic_fetch_add(&lock->writers, 1);
    if (sync_rwlock_trywrlock(&lock->l) != 0) {
        // contended: the wait is a span of ISH_SYSCALL_TIMES (kernel/sctimes.c)
        struct sct_mark _m;
        bool _on = sctimes_enabled();
        if (_on) sctimes_begin(&_m);
        atomic_fetch_add(&lock->writers_waiting, 1);
        if (lock->writer_waits != NULL)
            lock->writer_waits(lock->writer_waits_arg);
        // (This was a nanosleep from 1 us doubling to 100 us: on macOS a
        // 1 us nanosleep takes 100 us with the cores busy, so every write
        // lock cost the readers that much; mmap storms ran 40x slower than
        // native.)
        sync_mutex_lock(&lock->wait_m);
        while (sync_rwlock_trywrlock(&lock->l) != 0) {
            if (wrlock_wait_timed(lock, 100000) && lock->writer_waits != NULL)
                lock->writer_waits(lock->writer_waits_arg);
        }
        sync_mutex_unlock(&lock->wait_m);
        atomic_fetch_sub(&lock->writers_waiting, 1);
        if (_on) sctimes_end(&_m, SCT_MEM_WRLOCK);
    }
    atomic_fetch_sub(&lock->writers, 1);
    assert(lock->val == 0);
    lock->val = -1;
    lock->file = file;
    lock->line = line;
    lock->pid = current_pid();
}
#define write_wrlock(lock) __write_wrlock(lock, __FILE__, __LINE__)
static inline bool read_wrtrylock(wrlock_t *lock) {
    if (sync_rwlock_tryrdlock(&lock->l) != 0)
        return false;
    assert(lock->val >= 0);
    lock->val++;
    return true;
}
static inline bool write_wrtrylock(wrlock_t *lock) {
    int err = sync_rwlock_trywrlock(&lock->l);
    if (err == EBUSY) return false;
    if (err != 0) __builtin_trap();
    assert(lock->val == 0);
    lock->val = -1;
    return true;
}
static inline void write_wrunlock(wrlock_t *lock) {
    assert(lock->val == -1);
    lock->val = lock->line = lock->pid = 0;
    lock->file = NULL;
    if (sync_rwlock_wrunlock(&lock->l) != 0) __builtin_trap();
}

extern __thread sigjmp_buf unwind_buf;
extern __thread bool should_unwind;
static inline int sigunwind_start(void) {
    if (sigsetjmp(unwind_buf, 1)) {
        should_unwind = false;
        return 1;
    } else {
        should_unwind = true;
        return 0;
    }
}
static inline void sigunwind_end(void) {
    should_unwind = false;
}

#endif
