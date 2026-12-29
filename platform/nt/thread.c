// Threads, locks, signals between threads, and time.
#include "platform/nt/nt.h"
#include <process.h>
#include <stdio.h>

static DWORD self_slot = TLS_OUT_OF_INDEXES;
static DWORD exit_slot;             // its callback runs when a thread not made here ends
static SRWLOCK free_lock = SRWLOCK_INIT;
static struct px_thread *free_threads;
static LARGE_INTEGER frequency;

static void thread_put(struct px_thread *t) {
    if (InterlockedDecrement(&t->refs) != 0)
        return;
    if (t->handle != NULL)
        CloseHandle(t->handle);
    t->handle = NULL;
    AcquireSRWLockExclusive(&free_lock);
    t->next_free = free_threads;
    free_threads = t;
    ReleaseSRWLockExclusive(&free_lock);
}

static struct px_thread *thread_new(void) {
    AcquireSRWLockExclusive(&free_lock);
    struct px_thread *t = free_threads;
    if (t != NULL)
        free_threads = t->next_free;
    ReleaseSRWLockExclusive(&free_lock);
    if (t == NULL) {
        t = calloc(1, sizeof(*t));
        t->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        t->io = CreateEventW(NULL, TRUE, FALSE, NULL);
        t->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (t->timer == NULL)   // before Windows 10 1803
            t->timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    }
    ResetEvent(t->wake);
    t->pending = t->blocked = 0;
    t->in_sync_io = t->ended = t->detached = 0;
    t->cleanup = NULL;
    t->start = NULL;
    t->value = NULL;
    t->name[0] = '\0';
    t->cond_waiting = 0;
    t->refs = 1;
    return t;
}

static void WINAPI foreign_thread_ends(void *t) {
    if (t != NULL) {
        ((struct px_thread *) t)->ended = 1;
        thread_put(t);
    }
}

__attribute__((constructor(101))) static void thread_init(void) {
    self_slot = TlsAlloc();
    exit_slot = FlsAlloc(foreign_thread_ends);
    QueryPerformanceFrequency(&frequency);
    nt_memory_init();
}

struct px_thread *nt_self(void) {
    struct px_thread *t = TlsGetValue(self_slot);
    if (t != NULL)
        return t;
    // the main thread, or one of the app's
    DWORD error = GetLastError();
    t = thread_new();
    t->detached = 1;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    TlsSetValue(self_slot, t);
    FlsSetValue(exit_slot, t);
    SetLastError(error);
    return t;
}

int64_t nt_now(void) {
    LARGE_INTEGER count;
    QueryPerformanceCounter(&count);
    return count.QuadPart / frequency.QuadPart * 1000000000 + count.QuadPart % frequency.QuadPart * 1000000000 / frequency.QuadPart;
}

int nt_wait(struct px_thread *self, HANDLE other, int64_t ns) {
    HANDLE handles[3] = {self->wake};
    DWORD n = 1, other_at = 0;
    if (other != NULL)
        handles[other_at = n++] = other;
    DWORD ms = INFINITE;
    if (ns >= 0) {
        if (ns >= 1000000 * 100 || ns == 0) {
            ms = (DWORD) (ns / 1000000 > 0x7fffffff ? 0x7fffffff : (ns + 999999) / 1000000);
        } else {
            // A wait's own timeout is rounded to the system's tick, 15 ms.
            LARGE_INTEGER due = {.QuadPart = -(ns + 99) / 100};
            SetWaitableTimer(self->timer, &due, 0, NULL, NULL, FALSE);
            handles[n++] = self->timer;
        }
    }
    DWORD got = WaitForMultipleObjects(n, handles, FALSE, ms);
    if (got == WAIT_OBJECT_0)
        return 0;
    if (other != NULL && got == WAIT_OBJECT_0 + other_at)
        return 1;
    return -1;
}

// Signals

static struct px_sigaction actions[64];

bool nt_interrupted(struct px_thread *self) {
    LONG64 now = self->pending & ~self->blocked;
    if (now == 0)
        return false;
    InterlockedAnd64(&self->pending, ~now);
    for (int sig = 1; sig < 64; sig++) {
        void (*handler)(int) = actions[sig].sa_handler;
        if ((now >> sig & 1) && handler != NULL && handler != (void (*)(int)) 1)
            handler(sig);
    }
    errno = EINTR;
    return true;
}

int px_pthread_kill(px_pthread_t t, int sig) {
    if (t == NULL || t->ended)
        return ESRCH;
    if (sig == 0)
        return 0;
    InterlockedOr64(&t->pending, 1ll << sig);
    SetEvent(t->wake);
    if (t->in_sync_io)
        CancelSynchronousIo(t->handle);
    return 0;
}

int px_sigaction(int sig, const struct px_sigaction *action, struct px_sigaction *old) {
    if (sig <= 0 || sig >= 64)
        return fail(EINVAL);
    if (old != NULL)
        *old = actions[sig];
    if (action != NULL)
        actions[sig] = *action;
    return 0;
}
void (*px_signal(int sig, void (*handler)(int)))(int) {
    struct px_sigaction action = {.sa_handler = handler}, old = {0};
    return px_sigaction(sig, &action, &old) < 0 ? (void (*)(int)) -1 : old.sa_handler;
}
int px_raise(int sig) {
    void (*handler)(int) = actions[sig & 63].sa_handler;
    if (handler == (void (*)(int)) 1)
        return 0;
    if (handler == NULL)
        TerminateProcess(GetCurrentProcess(), 128 + sig);
    handler(sig);
    return 0;
}
int px_pthread_sigmask(int how, const px_sigset_t *set, px_sigset_t *old) {
    struct px_thread *self = nt_self();
    if (old != NULL)
        *old = (px_sigset_t) self->blocked;
    if (set != NULL) {
        if (how == 0)
            self->blocked |= (LONG64) *set;
        else if (how == 1)
            self->blocked &= ~(LONG64) *set;
        else
            self->blocked = (LONG64) *set;
    }
    return 0;
}

// Threads

void px_cleanup_push(struct px_cleanup *cleanup) {
    struct px_thread *self = nt_self();
    cleanup->next = self->cleanup;
    self->cleanup = cleanup;
}
void px_cleanup_pop(int run) {
    struct px_thread *self = nt_self();
    struct px_cleanup *cleanup = self->cleanup;
    self->cleanup = cleanup->next;
    if (run)
        cleanup->function(cleanup->argument);
}

static void thread_end(struct px_thread *self, void *value) {
    while (self->cleanup != NULL)
        px_cleanup_pop(1);
    self->value = value;
    self->ended = 1;
}

static unsigned __stdcall thread_main(void *arg) {
    struct px_thread *self = arg;
    TlsSetValue(self_slot, self);
    thread_end(self, self->start(self->arg));
    thread_put(self);
    return 0;
}

void px_pthread_exit(void *value) {
    struct px_thread *self = nt_self();
    thread_end(self, value);
    if (self->start == NULL || FlsGetValue(exit_slot) == self)
        ExitThread(0);  // not made here
    thread_put(self);
    _endthreadex(0);
    __builtin_unreachable();
}

int px_pthread_create(px_pthread_t *thread, const px_pthread_attr_t *attr, void *(*start)(void *), void *arg) {
    struct px_thread *t = thread_new();
    t->start = start;
    t->arg = arg;
    t->blocked = nt_self()->blocked;    // inherited
    t->refs = 2;                        // its own, and that of join or detach
    size_t stack = attr != NULL && attr->stack != 0 ? attr->stack : 1 << 20;
    // *thread has to be there before the thread looks at it
    HANDLE handle = (HANDLE) _beginthreadex(NULL, (unsigned) stack, thread_main, t, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (handle == NULL) {
        t->refs = 1;
        thread_put(t);
        return EAGAIN;
    }
    t->handle = handle;
    if (thread != NULL)
        *thread = t;
    bool detached = attr != NULL && attr->detached;
    ResumeThread(handle);
    if (detached)
        px_pthread_detach(t);
    return 0;
}
int px_pthread_detach(px_pthread_t t) {
    if (InterlockedExchange(&t->detached, 1))
        return EINVAL;
    thread_put(t);
    return 0;
}
int px_pthread_join(px_pthread_t t, void **value) {
    if (t->detached)
        return EINVAL;
    WaitForSingleObject(t->handle, INFINITE);
    if (value != NULL)
        *value = t->value;
    return px_pthread_detach(t);
}
px_pthread_t px_pthread_self(void) { return nt_self(); }

int px_pthread_setname_np(px_pthread_t t, const char *name) {
    strncpy(t->name, name, sizeof(t->name) - 1);
    t->name[sizeof(t->name) - 1] = '\0';
    WCHAR wide[32];
    int n = nt_wide(t->name, strlen(t->name), wide, 31);
    if (n >= 0) {
        wide[n] = 0;
        SetThreadDescription(t->handle, wide);
    }
    return 0;
}
int px_pthread_getname_np(px_pthread_t t, char *name, size_t size) {
    snprintf(name, size, "%s", t->name);
    return 0;
}

int px_pthread_attr_init(px_pthread_attr_t *attr) { *attr = (px_pthread_attr_t) {0}; return 0; }
int px_pthread_attr_destroy(px_pthread_attr_t *attr) { (void) attr; return 0; }
int px_pthread_attr_setdetachstate(px_pthread_attr_t *attr, int state) { attr->detached = state; return 0; }
int px_pthread_attr_setstacksize(px_pthread_attr_t *attr, size_t size) { attr->stack = size; return 0; }

// Locks

#define SRW(p) ((SRWLOCK *) &(p)->lock)
int px_pthread_mutex_init(px_pthread_mutex_t *m, const px_pthread_mutexattr_t *attr) { (void) attr; m->lock = NULL; return 0; }
int px_pthread_mutex_destroy(px_pthread_mutex_t *m) { (void) m; return 0; }
int px_pthread_mutex_lock(px_pthread_mutex_t *m) { AcquireSRWLockExclusive(SRW(m)); return 0; }
int px_pthread_mutex_trylock(px_pthread_mutex_t *m) { return TryAcquireSRWLockExclusive(SRW(m)) ? 0 : EBUSY; }
int px_pthread_mutex_unlock(px_pthread_mutex_t *m) { ReleaseSRWLockExclusive(SRW(m)); return 0; }

int px_pthread_rwlock_init(px_pthread_rwlock_t *l, const px_pthread_rwlockattr_t *attr) { (void) attr; *l = (px_pthread_rwlock_t) {0}; return 0; }
int px_pthread_rwlock_destroy(px_pthread_rwlock_t *l) { (void) l; return 0; }
int px_pthread_rwlock_rdlock(px_pthread_rwlock_t *l) { AcquireSRWLockShared(SRW(l)); return 0; }
int px_pthread_rwlock_tryrdlock(px_pthread_rwlock_t *l) { return TryAcquireSRWLockShared(SRW(l)) ? 0 : EBUSY; }
int px_pthread_rwlock_wrlock(px_pthread_rwlock_t *l) { AcquireSRWLockExclusive(SRW(l)); l->writer = 1; return 0; }
int px_pthread_rwlock_trywrlock(px_pthread_rwlock_t *l) {
    if (!TryAcquireSRWLockExclusive(SRW(l)))
        return EBUSY;
    l->writer = 1;
    return 0;
}
int px_pthread_rwlock_unlock(px_pthread_rwlock_t *l) {
    // Only set while the caller has it for writing: no reader is in then.
    if (l->writer) {
        l->writer = 0;
        ReleaseSRWLockExclusive(SRW(l));
    } else {
        ReleaseSRWLockShared(SRW(l));
    }
    return 0;
}

int px_pthread_condattr_init(px_pthread_condattr_t *attr) { attr->clock = CLOCK_REALTIME; return 0; }
int px_pthread_condattr_destroy(px_pthread_condattr_t *attr) { (void) attr; return 0; }
int px_pthread_condattr_setclock(px_pthread_condattr_t *attr, int clock) { attr->clock = clock; return 0; }
int px_pthread_cond_init(px_pthread_cond_t *c, const px_pthread_condattr_t *attr) {
    *c = (px_pthread_cond_t) {.clock = attr != NULL ? attr->clock : CLOCK_REALTIME};
    return 0;
}
int px_pthread_cond_destroy(px_pthread_cond_t *c) { (void) c; return 0; }

static int cond_wait(px_pthread_cond_t *c, px_pthread_mutex_t *m, int64_t until) {
    struct px_thread *self = nt_self();
    self->cond_next = NULL;
    self->cond_waiting = 1;
    AcquireSRWLockExclusive(SRW(c));
    if (c->last != NULL)
        ((struct px_thread *) c->last)->cond_next = self;
    else
        c->first = self;
    c->last = self;
    ReleaseSRWLockExclusive(SRW(c));
    px_pthread_mutex_unlock(m);

    int result = 0;
    while (self->cond_waiting) {
        int64_t left = -1;
        if (until >= 0) {
            left = until - nt_now();
            if (left <= 0) {
                result = ETIMEDOUT;
                break;
            }
        }
        nt_wait(self, NULL, left);
        if (self->pending & ~self->blocked)
            break;      // spurious, which a condition may be: whoever sent the signal wants a look
    }
    if (self->cond_waiting) {
        AcquireSRWLockExclusive(SRW(c));
        if (self->cond_waiting) {
            struct px_thread *prev = NULL, *t = c->first;
            while (t != self)
                prev = t, t = t->cond_next;
            if (prev != NULL)
                prev->cond_next = self->cond_next;
            else
                c->first = self->cond_next;
            if (c->last == self)
                c->last = prev;
            self->cond_waiting = 0;
        } else {
            result = 0;
        }
        ReleaseSRWLockExclusive(SRW(c));
    } else {
        result = 0;
    }
    nt_interrupted(self);
    px_pthread_mutex_lock(m);
    return result;
}
int px_pthread_cond_wait(px_pthread_cond_t *c, px_pthread_mutex_t *m) { return cond_wait(c, m, -1); }
int px_pthread_cond_timedwait(px_pthread_cond_t *c, px_pthread_mutex_t *m, const struct timespec *until) {
    struct timespec now;
    px_clock_gettime(c->clock, &now);
    int64_t left = (int64_t) (until->tv_sec - now.tv_sec) * 1000000000 + until->tv_nsec - now.tv_nsec;
    return cond_wait(c, m, nt_now() + (left > 0 ? left : 0));
}
static void cond_wake(px_pthread_cond_t *c, bool all) {
    if (*(void *volatile *) &c->first == NULL)
        return;
    AcquireSRWLockExclusive(SRW(c));
    do {
        struct px_thread *t = c->first;
        if (t == NULL)
            break;
        c->first = t->cond_next;
        if (c->first == NULL)
            c->last = NULL;
        t->cond_waiting = 0;
        SetEvent(t->wake);
    } while (all);
    ReleaseSRWLockExclusive(SRW(c));
}
int px_pthread_cond_signal(px_pthread_cond_t *c) { cond_wake(c, false); return 0; }
int px_pthread_cond_broadcast(px_pthread_cond_t *c) { cond_wake(c, true); return 0; }

static BOOL CALLBACK once_run(PINIT_ONCE once, void *init, void **context) {
    (void) once, (void) context;
    ((void (*)(void)) init)();
    return TRUE;
}
int px_pthread_once(px_pthread_once_t *once, void (*init)(void)) {
    InitOnceExecuteOnce((PINIT_ONCE) once, once_run, (void *) init, NULL);
    return 0;
}
int px_pthread_key_create(px_pthread_key_t *key, void (*destroy)(void *)) {
    *key = FlsAlloc((PFLS_CALLBACK_FUNCTION) (void *) destroy);     // one calling convention on 64-bit Windows
    return *key == FLS_OUT_OF_INDEXES ? EAGAIN : 0;
}
int px_pthread_key_delete(px_pthread_key_t key) { FlsFree(key); return 0; }
void *px_pthread_getspecific(px_pthread_key_t key) { return FlsGetValue(key); }
int px_pthread_setspecific(px_pthread_key_t key, const void *value) { FlsSetValue(key, (void *) value); return 0; }

// Lists of waiting threads

void nt_waitq_add(struct nt_waitq *q, struct nt_waiter *w, struct px_thread *self) {
    w->thread = self;
    AcquireSRWLockExclusive(&q->lock);
    w->next = q->first;
    w->prev = &q->first;
    if (q->first != NULL)
        q->first->prev = &w->next;
    q->first = w;
    ReleaseSRWLockExclusive(&q->lock);
}
void nt_waitq_remove(struct nt_waitq *q, struct nt_waiter *w) {
    AcquireSRWLockExclusive(&q->lock);
    *w->prev = w->next;
    if (w->next != NULL)
        w->next->prev = w->prev;
    ReleaseSRWLockExclusive(&q->lock);
}
void nt_waitq_wake(struct nt_waitq *q) {
    MemoryBarrier();        // the change before the look at the list
    if (*(struct nt_waiter *volatile *) &q->first == NULL)
        return;
    AcquireSRWLockShared(&q->lock);
    for (struct nt_waiter *w = q->first; w != NULL; w = w->next)
        SetEvent(w->thread->wake);
    ReleaseSRWLockShared(&q->lock);
}

// Time

// A thread's CPU time as a clock: its number, which no other clock here is as large as.
#define THREAD_CLOCK 0x40000000
int px_pthread_getcpuclockid(px_pthread_t thread, int *clock) {
    DWORD id = thread->handle != NULL ? GetThreadId(thread->handle) : 0;
    if (id == 0 || id & THREAD_CLOCK)
        return ESRCH;
    *clock = (int) (id | THREAD_CLOCK);
    return 0;
}

int px_clock_gettime(int clock, struct timespec *ts) {
    int64_t ns;
    FILETIME a, b, kernel, user;
    ULARGE_INTEGER t, k, u;
    switch (clock) {
    case CLOCK_REALTIME:
    case 5: // CLOCK_REALTIME_COARSE
        GetSystemTimePreciseAsFileTime(&a);
        t.LowPart = a.dwLowDateTime, t.HighPart = a.dwHighDateTime;
        t.QuadPart -= 116444736000000000ull;    // 1601 to 1970
        ts->tv_sec = (time_t) (t.QuadPart / 10000000);
        ts->tv_nsec = (long) (t.QuadPart % 10000000 * 100);
        return 0;
    case CLOCK_PROCESS_CPUTIME_ID:
    case CLOCK_THREAD_CPUTIME_ID:
        if (clock == CLOCK_PROCESS_CPUTIME_ID)
            GetProcessTimes(GetCurrentProcess(), &a, &b, &kernel, &user);
        else
            GetThreadTimes(GetCurrentThread(), &a, &b, &kernel, &user);
        k.LowPart = kernel.dwLowDateTime, k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime, u.HighPart = user.dwHighDateTime;
        ns = (int64_t) (k.QuadPart + u.QuadPart) * 100;
        break;
    case CLOCK_MONOTONIC:
    case 4: // CLOCK_MONOTONIC_RAW
    case 6: // CLOCK_MONOTONIC_COARSE
    case 7: // CLOCK_BOOTTIME
        ns = nt_now();
        break;
    default:
        if (!(clock & THREAD_CLOCK))
            return fail(EINVAL);
        HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) (clock & ~THREAD_CLOCK));
        if (thread == NULL)
            return fail(EINVAL);
        BOOL known = GetThreadTimes(thread, &a, &b, &kernel, &user);
        CloseHandle(thread);
        if (!known)
            return fail(EINVAL);
        k.LowPart = kernel.dwLowDateTime, k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime, u.HighPart = user.dwHighDateTime;
        ns = (int64_t) (k.QuadPart + u.QuadPart) * 100;
    }
    ts->tv_sec = (time_t) (ns / 1000000000);
    ts->tv_nsec = (long) (ns % 1000000000);
    return 0;
}
int px_clock_getres(int clock, struct timespec *ts) {
    (void) clock;
    if (ts != NULL)
        *ts = (struct timespec) {.tv_nsec = 100};
    return 0;
}
int px_gettimeofday(struct px_timeval *tv, void *tz) {
    (void) tz;
    struct timespec ts;
    px_clock_gettime(CLOCK_REALTIME, &ts);
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

int px_nanosleep(const struct timespec *time, struct timespec *left) {
    int64_t ns = (int64_t) time->tv_sec * 1000000000 + time->tv_nsec;
    if (time->tv_sec < 0 || time->tv_nsec < 0 || time->tv_nsec >= 1000000000)
        return fail(EINVAL);
    struct px_thread *self = nt_self();
    int64_t until = nt_now() + ns;
    if (ns < 200000) {
        // Shorter than a timer can be: these are back-offs, give way to others meanwhile.
        do {
            if (!SwitchToThread())
                YieldProcessor();
        } while (nt_now() < until);
        return 0;
    }
    nt_forget_signals(self);
    for (;;) {
        int64_t rest = until - nt_now();
        if (rest <= 0)
            return 0;
        nt_wait(self, NULL, rest);
        if (nt_interrupted(self)) {
            rest = until - nt_now();
            if (left != NULL) {
                rest = rest > 0 ? rest : 0;
                left->tv_sec = (time_t) (rest / 1000000000);
                left->tv_nsec = (long) (rest % 1000000000);
            }
            return -1;
        }
    }
}
int px_usleep(unsigned us) {
    struct timespec ts = {.tv_sec = us / 1000000, .tv_nsec = (long) (us % 1000000) * 1000};
    return px_nanosleep(&ts, NULL);
}
int px_sched_yield(void) { SwitchToThread(); return 0; }
