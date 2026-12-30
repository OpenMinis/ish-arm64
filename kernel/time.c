#ifdef __linux__
#define _GNU_SOURCE
#include <sys/resource.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <pthread.h>
#include "debug.h"
#include <time.h>
#include <assert.h>
#include <string.h>
#include <signal.h>
#include <sched.h>
#include <sys/time.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/resource.h"
#include "kernel/time.h"
#include "kernel/diag.h"
#include "fs/poll.h"
#include "kernel/task.h"
#include "kernel/ns.h"

#define TIMER_ABSTIME_ (1 << 0)

static int clockid_to_real(uint_t clock, clockid_t *real) {
    switch (clock) {
        case CLOCK_REALTIME_:
        case CLOCK_REALTIME_COARSE_:
            *real = CLOCK_REALTIME; break;
        case CLOCK_MONOTONIC_:
        case CLOCK_MONOTONIC_RAW_:
        case CLOCK_MONOTONIC_COARSE_:
        case CLOCK_BOOTTIME_:
            *real = CLOCK_MONOTONIC; break;
        default: return _EINVAL;
    }
    return 0;
}

static struct timer_spec timer_spec_to_real(struct itimerspec_ itspec) {
    struct timer_spec spec = {
        .value.tv_sec = itspec.value.sec,
        .value.tv_nsec = itspec.value.nsec,
        .interval.tv_sec = itspec.interval.sec,
        .interval.tv_nsec = itspec.interval.nsec,
    };
    return spec;
};

static struct itimerspec_ timer_spec_from_real(struct timer_spec spec) {
    struct itimerspec_ itspec = {
        .value.sec = spec.value.tv_sec,
        .value.nsec = spec.value.tv_nsec,
        .interval.sec = spec.interval.tv_sec,
        .interval.nsec = spec.interval.tv_nsec,
    };
    return itspec;
};

dword_t sys_time(addr_t time_out) {
    dword_t now = time(NULL);
    if (time_out != 0)
        if (user_put(time_out, now))
            return _EFAULT;
    return now;
}

dword_t sys_stime(addr_t UNUSED(time)) {
    return _EPERM;
}

// CPU time of a guest thread. Guest threads are host threads, so this is
// the host thread's CPU clock.
static int thread_cputime(struct task *task, struct timespec *ts) {
#ifndef _WIN32
    if (task == current)
        return clock_gettime(CLOCK_THREAD_CPUTIME_ID, ts) < 0 ? errno_map() : 0;
#endif
#if defined(__APPLE__)
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    // pthread_mach_thread_np does not hand over a port right; nothing to free
    if (thread_info(pthread_mach_thread_np(task->thread), THREAD_BASIC_INFO,
                    (thread_info_t) &info, &count) != KERN_SUCCESS)
        return _EINVAL;
    uint64_t us = (uint64_t) (info.user_time.seconds + info.system_time.seconds) * 1000000 +
        info.user_time.microseconds + info.system_time.microseconds;
    ts->tv_sec = us / 1000000;
    ts->tv_nsec = (us % 1000000) * 1000;
    return 0;
#elif defined(__linux__)
    clockid_t id;
    if (pthread_getcpuclockid(task->thread, &id) != 0 || clock_gettime(id, ts) < 0)
        return _EINVAL;
    return 0;
#else
    if (task != current)
        return _EINVAL;
    struct rusage_ rusage = rusage_get_current();
    uint64_t us = (uint64_t) (rusage.utime.sec + rusage.stime.sec) * 1000000 +
        rusage.utime.usec + rusage.stime.usec;
    ts->tv_sec = us / 1000000;
    ts->tv_nsec = (us % 1000000) * 1000;
    return 0;
#endif
}

// CPU time of all threads of a process. Call with pids_lock.
static int process_cputime(struct tgroup *group, struct timespec *ts) {
    struct rusage_ rusage = rusage_get_group(group);
    uint64_t us = (uint64_t) (rusage.utime.sec + rusage.stime.sec) * 1000000 +
        rusage.utime.usec + rusage.stime.usec;
    ts->tv_sec = us / 1000000;
    ts->tv_nsec = (us % 1000000) * 1000;
    return 0;
}

// The CPU-time clocks: CLOCK_THREAD_CPUTIME_ID and the ones
// clock_getcpuclockid/pthread_getcpuclockid make, which encode a pid or tid
// as ~id << 3 | per-thread bit (4) | kind (0 prof, 1 virt, 2 sched). Linux
// returns EINVAL for the rest. 1 if the clock is not a CPU clock.
static int cpu_clock_gettime(int_t clock, struct timespec *ts) {
    if (clock == CLOCK_THREAD_CPUTIME_ID_)
        return thread_cputime(current, ts);
    if (clock >= 0)
        return 1;
    if ((clock & 7) == 7)
        return _EINVAL; // the fd-based dynamic clocks, which ish has none of
    pid_t_ id = ~(clock >> 3);
    lock(&pids_lock);
    id = id == 0 ? current->pid : (pid_t_) pid_from(id);
    struct task *task = pid_get_task(id);
    int err = _EINVAL;
    if (task != NULL && !task->zombie) {
        if (clock & 4) {
            err = thread_cputime(task, ts);
        } else {
            err = process_cputime(task->group, ts);
        }
    }
    unlock(&pids_lock);
    return err;
}

dword_t sys_clock_gettime(dword_t clock, addr_t tp) {
    STRACE("clock_gettime(%d, 0x%x)", clock, tp);

    struct timespec ts;
    int cpu = cpu_clock_gettime((int_t) clock, &ts);
    if (cpu < 0)
        return cpu;
    if (cpu == 0) {
        // done
    } else if (clock == CLOCK_PROCESS_CPUTIME_ID_) {
        lock(&pids_lock);
        process_cputime(current->group, &ts);
        unlock(&pids_lock);
    } else {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_gettime(clock_id, &ts);
        if (err < 0)
            return errno_map();
    }
    struct timespec_ t;
    t.sec = ts.tv_sec;
    t.nsec = ts.tv_nsec;
    if (user_put(tp, t))
        return _EFAULT;
    STRACE(" {%llds %lldns}", (long long)t.sec, (long long)t.nsec);
    return 0;
}

dword_t sys_clock_getres(dword_t clock, addr_t res_addr) {
    STRACE("clock_getres(%d, %#x)", clock, res_addr);
    struct timespec res;
    struct timespec scratch;
    int cpu = clock == CLOCK_PROCESS_CPUTIME_ID_ ? 0 : cpu_clock_gettime((int_t) clock, &scratch);
    if (cpu < 0)
        return cpu;
    if (cpu == 0) {
        res.tv_sec = 0; // as Linux: the CPU clocks have 1 ns resolution
        res.tv_nsec = 1;
    } else {
        clockid_t clock_id;
        if (clockid_to_real(clock, &clock_id)) return _EINVAL;
        int err = clock_getres(clock_id, &res);
        if (err < 0)
            return errno_map();
    }
    if (res_addr == 0)
        return 0;
    struct timespec_ t;
    t.sec = res.tv_sec;
    t.nsec = res.tv_nsec;
    if (user_put(res_addr, t))
        return _EFAULT;
    return 0;
}

dword_t sys_clock_settime(dword_t UNUSED(clock), addr_t UNUSED(tp)) {
    return _EPERM;
}

// The process may be on its way out: it is looked up, with pids_lock, by which it goes. Whoever frees this timer has pids_lock
// and waits for the timer's lock, so that is not kept meanwhile.
static void itimer_notify(void *process) {
    struct timer *timer = timer_firing();
    struct siginfo_ info = {
        .code = SI_TIMER_,
    };
    unlock(&timer->lock);
    lock(&pids_lock);
    // `dead`: the group is gone, and its number may be another's. Any thread that is still there will do.
    struct pid *pid = timer->dead ? NULL : pid_get((pid_t_) (intptr_t) process);
    if (pid != NULL && pid->task != NULL && pid->task->group != NULL) {
        struct task *task;
        list_for_each_entry(&pid->task->group->threads, task, group_links) {
            if (!task->exiting && task->sighand != NULL) {
                send_signal(task, SIGALRM_, info);
                break;
            }
        }
    }
    unlock(&pids_lock);
    lock(&timer->lock);
}

static int itimer_set(struct tgroup *group, int which, struct timer_spec spec, struct timer_spec *old_spec) {
    if (which != ITIMER_REAL_) {
        FIXME("unimplemented setitimer %d", which);
        return _EINVAL;
    }

    if (!group->itimer) {
        struct timer *timer = timer_new(CLOCK_REALTIME, itimer_notify, (void *) (intptr_t) current->tgid);
        if (IS_ERR(timer))
            return PTR_ERR(timer);
        group->itimer = timer;
    }

    return timer_set(group->itimer, spec, old_spec);
}

int_t sys_setitimer(int_t which, addr_t new_val_addr, addr_t old_val_addr) {
    struct itimerval_ val;
    if (user_get(new_val_addr, val))
        return _EFAULT;
    STRACE("setitimer(%d, {%llds %lldus, %llds %lldus}, 0x%x)",
        which,
        (long long)val.value.sec, (long long)val.value.usec,
        (long long)val.interval.sec, (long long)val.interval.usec,
        old_val_addr);

    struct timespec_ interval = {.sec = val.interval.sec, .nsec = val.interval.usec}, value = {.sec = val.value.sec, .nsec = val.value.usec};
    if (interval.nsec >= 1000000 || value.nsec >= 1000000 || !timespec_take(&interval) || !timespec_take(&value))
        return _EINVAL;
    val.interval.sec = interval.sec;
    val.value.sec = value.sec;
    struct timer_spec spec = {
        .interval.tv_sec = val.interval.sec,
        .interval.tv_nsec = val.interval.usec * 1000,
        .value.tv_sec = val.value.sec,
        .value.tv_nsec = val.value.usec * 1000,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    lock(&group->lock);
    int err = itimer_set(group, which, spec, &old_spec);
    unlock(&group->lock);
    if (err < 0)
        return err;

    if (old_val_addr != 0) {
        struct itimerval_ old_val;
        old_val.interval.sec = old_spec.interval.tv_sec;
        old_val.interval.usec = old_spec.interval.tv_nsec / 1000;
        old_val.value.sec = old_spec.value.tv_sec;
        old_val.value.usec = old_spec.value.tv_nsec / 1000;
        if (user_put(old_val_addr, old_val))
            return _EFAULT;
    }

    return 0;
}

int_t sys_getitimer(int_t which, addr_t val_addr) {
    STRACE("getitimer(%d, 0x%x)", which, val_addr);
    if (which != ITIMER_REAL_ && which != ITIMER_VIRTUAL_ && which != ITIMER_PROF_)
        return _EINVAL;
    struct timer_spec spec = {};    // (the other two cannot be set)
    struct tgroup *group = current->group;
    lock(&group->lock);
    if (which == ITIMER_REAL_ && group->itimer != NULL)
        timer_get(group->itimer, &spec);
    unlock(&group->lock);
    struct itimerval_ val;
    val.interval.sec = spec.interval.tv_sec;
    val.interval.usec = spec.interval.tv_nsec / 1000;
    val.value.sec = spec.value.tv_sec;
    val.value.usec = spec.value.tv_nsec / 1000;
    if (user_put(val_addr, val))
        return _EFAULT;
    return 0;
}

uint_t sys_alarm(uint_t seconds) {
    STRACE("alarm(%d)", seconds);
    struct timer_spec spec = {
        .value.tv_sec = seconds,
    };
    struct timer_spec old_spec;

    struct tgroup *group = current->group;
    lock(&group->lock);
    int err = itimer_set(group, ITIMER_REAL_, spec, &old_spec);
    unlock(&group->lock);
    if (err < 0)
        return err;

    // Round up, and make sure to not return 0 if old_spec is > 0
    seconds = old_spec.value.tv_sec;
    if (old_spec.value.tv_nsec >= 500000000)
        seconds++;
    if (seconds == 0 && !timespec_is_zero(old_spec.value))
        seconds = 1;
    return seconds;
}


// [T-ish-nanosleep-uninterruptible] A guest sleep must be interruptible by a
// guest signal.
//
// Both nanosleep paths used to call the HOST's nanosleep() directly. That is a
// host-level block: iSH's signal machinery cannot reach a thread parked inside
// it, so a SIGTERM sent to a sleeping task just sat in the pending queue until
// the host sleep ran to completion on its own. `sleep 8` therefore always slept
// the full 8 seconds no matter what was sent to it.
//
// What that broke, and why it looked like the posix-timer bug: GNU coreutils
// `timeout` arms its deadline with timer_create (fixed separately in
// e1d57948), then on expiry signals its child. With the timer fixed, `timeout
// 3 sleep 8` DOES fire at 3s and does return 124 -- but the child ignored the
// signal until its own 8s elapsed, so the observable behaviour ("the process is
// still alive at t=7") did not change at all. Two bugs in series; fixing only
// the first one shows no improvement, which is exactly what the field reports
// described.
//
// Wait on a private condition with a timeout instead. wait_for() returns
// _EINTR the moment a signal is pending, which is the behaviour nanosleep(2)
// is specified to have. `rem` matters: sleep(1) and friends resume with the
// remainder, so an interrupted sleep that reports a wrong remainder either
// returns early or loops forever.
#ifdef _WIN32
static bool guest_signal_pending(void) {
    lock(&current->sighand->lock);
    bool pending = !!(current->pending & ~current->blocked);
    unlock(&current->sighand->lock);
    return pending;
}

// Windows: the host sleep (px_nanosleep, a high-resolution waitable timer)
// is interruptible itself: deliver_signal()'s pthread_kill() wakes it with
// EINTR, and a wake that comes before it starts is kept for it. A timed
// condition variable wait in winpthreads measures against the coarse system
// time, so every sleep from about 100 us up to 15 ms took 15.5 ms.
static dword_t nanosleep_interruptible(struct timespec *req, addr_t rem_addr) {
    struct timespec left = *req;
    bool interrupted = false;
    while (true) {
        if (guest_signal_pending()) {
            interrupted = true;
            break;
        }
        struct timespec rem = left;
        if (nanosleep(&left, &rem) == 0 || errno != EINTR)
            break;
        left = rem;   // a wake with no guest signal behind it: sleep the rest
    }
    struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
    if (interrupted) {
        rem_ts.sec = left.tv_sec;
        rem_ts.nsec = left.tv_nsec;
    }
    if (rem_addr != 0 && user_put(rem_addr, rem_ts))
        return _EFAULT;
    return interrupted ? _EINTR : 0;
}
#else
static dword_t nanosleep_interruptible(struct timespec *req, addr_t rem_addr) {
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0)
        return errno_map();
    long long req_ns = (long long) req->tv_sec * 1000000000LL + req->tv_nsec;

    // Private cond/lock. Nothing ever notifies it deliberately, so the wait is
    // meant to end by timeout or by signal.
    cond_t sleep_cond = COND_INITIALIZER;
    lock_t sleep_lock;
    lock_init(&sleep_lock);
    cond_init(&sleep_cond);

    long long left_ns = req_ns;
    int err = _ETIMEDOUT;
    lock(&sleep_lock);
    // Loop until the deadline is actually reached. wait_for() returns 0 for a
    // wakeup that is neither a timeout nor a deliverable signal, and that is
    // reachable here, not just theoretical: deliver_signal() notifies
    // waiting_cond for EVERY signal, while is_signal_pending() masks out
    // BLOCKED ones — so a blocked signal (a shell blocking SIGCHLD around a
    // critical section, say) wakes this cond and reports 0. Returning success
    // on that would silently truncate the sleep, which is exactly the bug the
    // caller is relying on us not to have. Every other wait_for() caller in
    // the kernel loops for the same reason (eventfd.c:32, time.c timerfd,
    // exit.c) — this one must too.
    //
    // The timeout passed to wait_for is RELATIVE
    // (pthread_cond_timedwait_relative_np on Darwin), so it has to be
    // recomputed from the remaining time on each pass, never re-passed as the
    // original `req`.
    while (left_ns > 0) {
        struct timespec wait_ts = {
            .tv_sec = (time_t) (left_ns / 1000000000LL),
            .tv_nsec = (long) (left_ns % 1000000000LL),
        };
        err = wait_for(&sleep_cond, &sleep_lock, &wait_ts);

        // Re-measure BEFORE acting on the result: the _EINTR path reports
        // `left_ns` as the remainder, so it has to reflect time actually
        // elapsed. Breaking out first would hand back the full original
        // duration and make an interrupted sleep restart from scratch.
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            long long elapsed_ns = (long long) (now.tv_sec - start.tv_sec) * 1000000000LL
                                 + (long long) (now.tv_nsec - start.tv_nsec);
            left_ns = req_ns - elapsed_ns;
        } else if (err != _EINTR) {
            break;   // cannot measure progress and not interrupted; treat as complete
        }

        if (err == _EINTR)
            break;
        if (err == _ETIMEDOUT)
            break;   // the deadline is what expired; done regardless of drift
    }
    unlock(&sleep_lock);
    cond_destroy(&sleep_cond);

    // Only an interrupted sleep reports a remainder; a completed one reports
    // zero. Clamp: the signal can arrive after the deadline has already passed.
    struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
    if (err == _EINTR && left_ns > 0) {
        rem_ts.sec = left_ns / 1000000000LL;
        rem_ts.nsec = left_ns % 1000000000LL;
    }
    if (rem_addr != 0 && user_put(rem_addr, rem_ts))
        return _EFAULT;
    return err == _EINTR ? _EINTR : 0;
}
#endif

dword_t sys_nanosleep(addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    if (!timespec_take(&req_ts))
        return _EINVAL;
    STRACE("nanosleep({%lld, %lld}, 0x%x", (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    // Short-circuit only truly tiny sleeps (<=50us: Go's usleep(3..20) inside
    // scheduler spin loops) into a yield. This used to be <=1ms, which turned
    // every Go timer / sysmon back-off sleep into a spin — the twin of the
    // futex sub-ms bug fixed in kernel/futex.c ([T-ish-futex-subms-timeout]).
    // 50us..1ms now sleep for real through the interruptible helper below.
    if (req_ts.sec == 0 && req_ts.nsec <= 50000) {
        sched_yield();
        if (rem_addr != 0) {
            struct timespec_ rem_ts = {.sec = 0, .nsec = 0};
            if (user_put(rem_addr, rem_ts))
                return _EFAULT;
        }
        return 0;
    }

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;
    // [T-ish-nanosleep-uninterruptible] interruptible; see the helper above.
    return nanosleep_interruptible(&req, rem_addr);
}

dword_t sys_clock_nanosleep(dword_t clock, dword_t flags, addr_t req_addr, addr_t rem_addr) {
    struct timespec_ req_ts;
    if (user_get(req_addr, req_ts))
        return _EFAULT;
    if (!timespec_take(&req_ts))
        return _EINVAL;
    STRACE("clock_nanosleep(%d, %d, {%lld, %lld}, 0x%x)", clock, flags,
           (long long)req_ts.sec, (long long)req_ts.nsec, rem_addr);

    clockid_t real_clock;
    if (clockid_to_real(clock, &real_clock))
        return _EINVAL;

    struct timespec req;
    req.tv_sec = req_ts.sec;
    req.tv_nsec = req_ts.nsec;

    if (flags & TIMER_ABSTIME_) {
        // Convert absolute time to relative by subtracting current time
        struct timespec now;
        if (clock_gettime(real_clock, &now) < 0)
            return errno_map();
        req.tv_sec -= now.tv_sec;
        req.tv_nsec -= now.tv_nsec;
        if (req.tv_nsec < 0) {
            req.tv_sec--;
            req.tv_nsec += 1000000000;
        }
        if (req.tv_sec < 0)
            return 0; // Already past the target time
    }

    // [T-ish-nanosleep-uninterruptible] interruptible; see the helper above.
    // POSIX: with TIMER_ABSTIME the remainder is NOT written back (the caller
    // already knows the absolute deadline), so pass 0 to suppress it.
    return nanosleep_interruptible(&req, (flags & TIMER_ABSTIME_) ? 0 : rem_addr);
}

dword_t sys_times(addr_t tbuf) {
    STRACE("times(0x%x)", tbuf);
    if (tbuf) {
        struct tms_ tmp;
        lock(&pids_lock);
        struct rusage_ rusage = rusage_get_group(current->group);
        lock(&current->group->lock);
        struct rusage_ children = current->group->children_rusage;
        unlock(&current->group->lock);
        unlock(&pids_lock);
        tmp.tms_utime = clock_from_timeval(rusage.utime);
        tmp.tms_stime = clock_from_timeval(rusage.stime);
        tmp.tms_cutime = clock_from_timeval(children.utime);
        tmp.tms_cstime = clock_from_timeval(children.stime);
        if (user_put(tbuf, tmp))
            return _EFAULT;
    }
    // Clock ticks since a point in the past: openssl speed -elapsed, for one,
    // divides by the difference of two. Not negative, which would be an errno.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return ((uint64_t) now.tv_sec * 100 + now.tv_nsec / 10000000) & 0x7fffffff;
}

// adjtimex/clock_adjtime: the clock's state, read only. There is no time
// daemon in here and the host's clock is not ours to adjust, so a request
// to change anything is refused (EPERM, as for a process without
// CAP_SYS_TIME), and a read gets a free-running clock's answer: the
// constants a kernel starts with, STA_UNSYNC, and TIME_ERROR back, which is
// what a kernel nobody synchronizes says (node_exporter's timex collector,
// ntpstat and chrony's checks read it so).
#ifdef GUEST_64BIT
#define TIMEX_LONG int64_t
#define TIMEX_PAD(name) int32_t name;
#else
#define TIMEX_LONG int32_t
#define TIMEX_PAD(name)
#endif
struct timex_ {
    uint32_t modes;
    TIMEX_PAD(pad0)
    TIMEX_LONG offset, freq, maxerror, esterror;
    int32_t status;
    TIMEX_PAD(pad1)
    TIMEX_LONG constant, precision, tolerance;
    struct timeval_ time;
    TIMEX_LONG tick, ppsfreq, jitter;
    int32_t shift;
    TIMEX_PAD(pad2)
    TIMEX_LONG stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t tai;
    int32_t pad3[11];
};
#ifdef GUEST_64BIT
static_assert(sizeof(struct timex_) == 208, "struct timex is 208 bytes on 64-bit Linux");
#else
static_assert(sizeof(struct timex_) == 128, "struct timex is 128 bytes on 32-bit Linux");
#endif
#define ADJ_OFFSET_SS_READ_ 0xa001
#define STA_UNSYNC_ 0x40
#define TIME_ERROR_ 5

dword_t sys_adjtimex(addr_t buf_addr) {
    STRACE("adjtimex(%#x)", buf_addr);
    struct timex_ tx;
    if (user_get(buf_addr, tx))
        return _EFAULT;
    if (tx.modes != 0 && tx.modes != ADJ_OFFSET_SS_READ_)
        return _EPERM;
    memset(&tx, 0, sizeof(tx));
    tx.maxerror = tx.esterror = 16000000;
    tx.status = STA_UNSYNC_;
    tx.constant = 2;
    tx.precision = 1;
    tx.tolerance = 32768000;
    tx.tick = 10000;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    tx.time.sec = now.tv_sec;
    tx.time.usec = now.tv_nsec / 1000;
    if (user_put(buf_addr, tx))
        return _EFAULT;
    return TIME_ERROR_;
}

dword_t sys_clock_adjtime(dword_t clock, addr_t buf_addr) {
    STRACE("clock_adjtime(%d, %#x)", clock, buf_addr);
    if (clock != CLOCK_REALTIME_)
        return _EINVAL;
    return sys_adjtimex(buf_addr);
}

dword_t sys_gettimeofday(addr_t tv, addr_t tz) {
    STRACE("gettimeofday(0x%x, 0x%x)", tv, tz);
    struct timeval timeval;
    struct timezone timezone;
    if (gettimeofday(&timeval, &timezone) < 0) {
        return errno_map();
    }
    struct timeval_ tv_;
    struct timezone_ tz_;
    tv_.sec = timeval.tv_sec;
    tv_.usec = timeval.tv_usec;
    tz_.minuteswest = timezone.tz_minuteswest;
    tz_.dsttime = timezone.tz_dsttime;
    if ((tv && user_put(tv, tv_)) || (tz && user_put(tz, tz_))) {
        return _EFAULT;
    }
    return 0;
}

dword_t sys_settimeofday(addr_t UNUSED(tv), addr_t UNUSED(tz)) {
    return _EPERM;
}

static void posix_timer_callback(struct posix_timer *timer) {
    // [FIX-261031-04] Record the fire (and a fire on a slot whose timer is
    // gone) before anything else reads the slot. Observation only.
    ish_diag_timer_fire(timer);
    // [INV-261109-03] The slot lives inside its group, and the group is freed
    // at reap while this timer's thread keeps running (timers are not freed
    // when their group dies). After that the slot is freed memory, often a
    // new group's copy of its parent's slots: firing anyway sent the
    // parent's signal to the parent (tests/regress stale). Use the slot only
    // while it is still this timer's live slot; the compares read, never
    // follow, what is there.
    if (__atomic_load_n(&timer->magic, __ATOMIC_RELAXED) != DIAG_TIMER_MAGIC ||
            timer->timer != timer_firing()) {
        ish_diag_timer_stale_skip(timer, timer_firing());
        return;
    }
    if (timer->tgroup == NULL)
        return;
    uint64_t missed = timer->timer->missed;
    timer->overrun = missed < INT32_MAX ? (int_t) missed : INT32_MAX;
    struct siginfo_ info = {
        .code = SI_TIMER_,
        .timer.timer = timer->timer_id,
        .timer.overrun = timer->overrun,
        .timer.value = timer->sig_value,
    };
    lock(&pids_lock);
    struct task *thread = pid_get_task(timer->thread_pid);
    // TODO: solve pid reuse. currently we have two ways of referring to a task: pid_t_ and struct task *. pids get reused. task struct pointers get freed on exit or reap. need a third option for cases like this, like a refcount layer.
    if (thread != NULL)
        send_signal(thread, timer->signal, info);
    unlock(&pids_lock);
}

#define SIGEV_SIGNAL_ 0
#define SIGEV_NONE_ 1
#define SIGEV_THREAD_ID_ 4

int_t sys_timer_create(dword_t clock, addr_t sigevent_addr, addr_t timer_addr) {
    STRACE("timer_create(%d, %#x, %#x)", clock, sigevent_addr, timer_addr);
    clockid_t real_clockid;
    if (clockid_to_real(clock, &real_clockid))
        return _EINVAL;
    struct sigevent_ sigev;
    if (sigevent_addr == 0) {
        // NULL sigevent: POSIX/Linux default is SIGEV_SIGNAL delivering SIGALRM
        // to the process, with sival_int = timer id. musl's timer_create passes
        // NULL for the common `timer_create(clock, NULL, &id)` form (e.g.
        // coreutils `timeout`). iSH used to user_get(NULL) → EFAULT here, so
        // every such call failed spuriously.
        sigev = (struct sigevent_){0};
        sigev.method = SIGEV_SIGNAL_;
        sigev.signo = SIGALRM_;
    } else if (user_get(sigevent_addr, sigev)) {
        return _EFAULT;
    }
    if (sigev.method != SIGEV_SIGNAL_ && sigev.method != SIGEV_NONE_ && sigev.method != SIGEV_THREAD_ID_)
        return _EINVAL;
    // [FIX-261031-04] A timer that sends a signal must name one iSH has
    // (Linux: EINVAL unless 1..SIGRTMAX; iSH's table stops at NUM_SIGS - 1).
    // The stored number is what posix_timer_callback hands to send_signal.
    // SIGEV_NONE sends nothing, so its number is not looked at.
    if (sigev.method != SIGEV_NONE_ && (sigev.signo < 1 || sigev.signo >= NUM_SIGS)) {
        ish_diag_add(DIAG_TIMER_SIGNO_REJECTED, 1);
        return _EINVAL;
    }

    if (sigev.method == SIGEV_THREAD_ID_) {
        lock(&pids_lock);
        sigev.tid = pid_from(sigev.tid);
        if (pid_get_task(sigev.tid) == NULL) {
            // [FIX-261031-04] Used to return with pids_lock held, after which
            // every fork, kill and wait waited for it forever.
            unlock(&pids_lock);
            return _EINVAL;
        }
        unlock(&pids_lock);
    }

    struct tgroup *group = current->group;
    lock(&group->lock);
    unsigned timer_id;
    for (timer_id = 0; timer_id < TIMERS_MAX; timer_id++) {
        if (group->posix_timers[timer_id].timer == NULL)
            break;
    }
    if (timer_id >= TIMERS_MAX) {
        unlock(&group->lock);
        return _ENOMEM;
    }
    if (user_put(timer_addr, timer_id)) {
        unlock(&group->lock);
        return _EFAULT;
    }

    struct posix_timer *timer = &group->posix_timers[timer_id];
    timer->timer_id = timer_id;
    timer->timer = timer_new(real_clockid, (timer_callback_t) posix_timer_callback, timer);
    timer->signal = sigev.signo;
    timer->sig_value = sigev.value;
    timer->overrun = 0;
    timer->seq = ish_diag_timer_seq_next();
    __atomic_store_n(&timer->magic, DIAG_TIMER_MAGIC, __ATOMIC_RELAXED);
    timer->tgroup = NULL;
    if (sigev.method == SIGEV_SIGNAL_) {
        timer->tgroup = group;
        // SIGEV_SIGNAL means "signal the process". posix_timer_callback
        // resolves its target with pid_get_task(thread_pid), and pid 0 is
        // never a live task, so leaving this at 0 made the lookup return
        // NULL and the callback drop the signal -- the timer armed, the
        // clock expired, and nothing was ever delivered. Target the group
        // leader, which is what "the process" means here.
        timer->thread_pid = group->leader->pid;
    } else if (sigev.method == SIGEV_THREAD_ID_) {
        timer->tgroup = group;
        timer->thread_pid = group->leader->pid;
    }
    ish_diag_timer_life(DIAG_TL_CREATE, timer, timer->timer, group, (int) timer_id, sigev.method);
    unlock(&group->lock);
    ish_diag_add(DIAG_TIMER_CREATE, 1);
    return 0;
}

// [FIX-261031-04] The id a timer syscall was given is outside the table, or
// (empty) names a slot with no timer: recorded, and the caller says EINVAL.
static void timer_id_refused(dword_t timer_id, enum ish_diag_timer_call call, bool empty) {
    ish_diag_event(DIAG_EV_TIMER_OOB, (int32_t) timer_id, call + (empty ? DIAG_TIMER_SLOT_EMPTY : 0));
}

// [INV-261109-03] fork copies posix_timers[] with the parent's struct timer
// pointers in it, so a child's call on such a slot acts on the parent's
// timer (timer_delete frees it under the parent). Recorded only; the call
// goes on as before. Call with the group locked and pt->timer set.
static void timer_note_inherited(struct posix_timer *pt, enum ish_diag_timer_call call) {
    if (pt->timer->data == pt)
        return;
    ish_diag_add(DIAG_TIMER_INHERITED_OPS, 1);
    ish_diag_timer_life(DIAG_TL_INHERITED_OP, pt, pt->timer, current->group, pt->timer_id, call);
}

int_t sys_timer_settime(dword_t timer_id, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timer_settime(%d, %d, %#x, %#x)", timer_id, flags, new_value_addr, old_value_addr);
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    if (!timespec_take(&value.value) || !timespec_take(&value.interval))
        return _EINVAL;
    // [FIX-261031-04] Was `> TIMERS_MAX`: id TIMERS_MAX read one past the
    // table. And a slot with no timer was dereferenced as if it had one.
    if (timer_id >= TIMERS_MAX) {
        ish_diag_add(DIAG_TIMER_SETTIME_OOB, 1);
        timer_id_refused(timer_id, DIAG_TIMER_CALL_SETTIME, false);
        return _EINVAL;
    }

    lock(&current->group->lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (timer->timer == NULL) {
        unlock(&current->group->lock);
        timer_id_refused(timer_id, DIAG_TIMER_CALL_SETTIME, true);
        return _EINVAL;
    }
    timer_note_inherited(timer, DIAG_TIMER_CALL_SETTIME);
    struct timer_spec spec = timer_spec_to_real(value);
    struct timer_spec old_spec;
    if (flags & TIMER_ABSTIME_) {
        struct timespec now = timespec_now(timer->timer->clockid);
        spec.value = timespec_subtract(spec.value, now);
    }
    int err = timer_set(timer->timer, spec, &old_spec);
    unlock(&current->group->lock);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }
    return 0;
}

int_t sys_timer_gettime(dword_t timer_id, addr_t curr_value_addr) {
    STRACE("timer_gettime(%d, %#x)", timer_id, curr_value_addr);
    if (timer_id >= TIMERS_MAX) {
        timer_id_refused(timer_id, DIAG_TIMER_CALL_GETTIME, false);
        return _EINVAL;
    }

    lock(&current->group->lock);
    struct posix_timer *pt = &current->group->posix_timers[timer_id];
    if (pt->timer == NULL) {
        unlock(&current->group->lock);
        return _EINVAL;
    }
    timer_note_inherited(pt, DIAG_TIMER_CALL_GETTIME);

    struct timer_spec spec;
    timer_get(pt->timer, &spec);
    unlock(&current->group->lock);

    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

int_t sys_timer_getoverrun(dword_t timer_id) {
    STRACE("timer_getoverrun(%d)", timer_id);
    if (timer_id >= TIMERS_MAX) {
        timer_id_refused(timer_id, DIAG_TIMER_CALL_GETOVERRUN, false);
        return _EINVAL;
    }

    lock(&current->group->lock);
    struct posix_timer *pt = &current->group->posix_timers[timer_id];
    if (pt->timer == NULL) {
        unlock(&current->group->lock);
        return _EINVAL;
    }
    timer_note_inherited(pt, DIAG_TIMER_CALL_GETOVERRUN);
    int_t overrun = pt->overrun;
    unlock(&current->group->lock);
    return overrun;
}

int_t sys_timer_delete(dword_t timer_id) {
    STRACE("timer_delete(%d)\n", timer_id);
    // [FIX-261031-04] The id indexed posix_timers[] with no bound at all: a
    // guest could read, then free and NULL out, a word of any host memory
    // past the group.
    if (timer_id >= TIMERS_MAX) {
        ish_diag_add(DIAG_TIMER_DELETE_OOB, 1);
        timer_id_refused(timer_id, DIAG_TIMER_CALL_DELETE, false);
        return _EINVAL;
    }
    lock(&current->group->lock);
    struct posix_timer *timer = &current->group->posix_timers[timer_id];
    if (timer->timer == NULL) {
        unlock(&current->group->lock);
        timer_id_refused(timer_id, DIAG_TIMER_CALL_DELETE, true);
        return _EINVAL;
    }
    timer_note_inherited(timer, DIAG_TIMER_CALL_DELETE);
    ish_diag_timer_life(DIAG_TL_DELETE, timer, timer->timer, current->group, (int) timer_id, 0);
    __atomic_store_n(&timer->magic, 0, __ATOMIC_RELAXED);
    timer_free(timer->timer);
    timer->timer = NULL;
    unlock(&current->group->lock);
    ish_diag_add(DIAG_TIMER_DELETE, 1);
    return 0;
}

static struct fd_ops timerfd_ops;

static void timerfd_callback(struct fd *fd) {
    lock(&fd->lock);
    fd->timerfd.expirations += 1 + fd->timerfd.timer->missed;
    notify(&fd->cond);
    unlock(&fd->lock);
    poll_wakeup(fd, POLL_READ);
}
// What it counted by its old time is not for who reads it from now on. With the
// timer's lock, so that nothing is lost of what it counts by the new one.
static void timerfd_was_set(struct fd *fd) {
    lock(&fd->lock);
    fd->timerfd.expirations = 0;
    unlock(&fd->lock);
}

fd_t sys_timerfd_create(int_t clockid, int_t flags) {
    STRACE("timerfd_create(%d, %#x)", clockid, flags);
    clockid_t real_clockid;
    if (clockid_to_real(clockid, &real_clockid)) return _EINVAL;

    struct fd *fd = adhoc_fd_create(&timerfd_ops);
    if (fd == NULL)
        return _ENOMEM;

    fd->timerfd.timer = timer_new(real_clockid, (timer_callback_t) timerfd_callback, fd);
    fd->timerfd.timer->was_set = (timer_callback_t) timerfd_was_set;
    return f_install(fd, flags);
}

int_t sys_timerfd_settime(fd_t f, int_t flags, addr_t new_value_addr, addr_t old_value_addr) {
    STRACE("timerfd_settime(%d, %d, %#x, %#x)", f, flags, new_value_addr, old_value_addr);
    if (flags & ~(TIMER_ABSTIME_))
        return _EINVAL;
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;
    struct itimerspec_ value;
    if (user_get(new_value_addr, value))
        return _EFAULT;
    if (!timespec_take(&value.value) || !timespec_take(&value.interval))
        return _EINVAL;
    struct timer_spec spec = timer_spec_to_real(value);
    struct timer_spec old_spec;
    if (flags & TIMER_ABSTIME_) {
        struct timespec now = timespec_now(fd->timerfd.timer->clockid);
        spec.value = timespec_subtract(spec.value, now);
    }

    // Not under fd->lock: the timer thread runs timerfd_callback, which
    // takes fd->lock, while holding timer->lock, and timer_set takes
    // timer->lock. Holding fd->lock here is the reverse order (ABBA).
    // timer->lock already serialises timer_set.
    int err = timer_set(fd->timerfd.timer, spec, &old_spec);
    if (err < 0)
        return err;

    if (old_value_addr) {
        struct itimerspec_ old_value = timer_spec_from_real(old_spec);
        if (user_put(old_value_addr, old_value))
            return _EFAULT;
    }

    return 0;
}

int_t sys_timerfd_gettime(fd_t f, addr_t curr_value_addr) {
    STRACE("timerfd_gettime(%d, %#x)", f, curr_value_addr);
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &timerfd_ops)
        return _EINVAL;

    struct timer_spec spec;
    lock(&fd->lock);
    spec.interval = fd->timerfd.timer->interval;
    if (fd->timerfd.timer->active) {
        struct timespec now = timespec_now(fd->timerfd.timer->clockid);
        struct timespec remaining = timespec_subtract(fd->timerfd.timer->end, now);
        if (timespec_positive(remaining))
            spec.value = remaining;
        else
            spec.value = (struct timespec) {0, 0};
    } else {
        spec.value = (struct timespec) {0, 0};
    }
    unlock(&fd->lock);

    struct itimerspec_ value = timer_spec_from_real(spec);
    if (user_put(curr_value_addr, value))
        return _EFAULT;
    return 0;
}

static ssize_t timerfd_read(struct fd *fd, void *buf, size_t bufsize) {
    if (bufsize < sizeof(uint64_t))
        return _EINVAL;
    lock(&fd->lock);
    while (fd->timerfd.expirations == 0) {
        if (fd->flags & O_NONBLOCK_) {
            unlock(&fd->lock);
            return _EAGAIN;
        }
        int err = wait_for(&fd->cond, &fd->lock, NULL);
        if (err < 0) {
            unlock(&fd->lock);
            return err;
        }
    }

    *(uint64_t *) buf = fd->timerfd.expirations;
    fd->timerfd.expirations = 0;
    unlock(&fd->lock);
    return sizeof(uint64_t);
}
static int timerfd_poll(struct fd *fd) {
    int res = 0;
    lock(&fd->lock);
    if (fd->timerfd.expirations != 0)
        res |= POLL_READ;
    unlock(&fd->lock);
    return res;
}
static int timerfd_close(struct fd *fd) {
    timer_free(fd->timerfd.timer);
    return 0;
}

static struct fd_ops timerfd_ops = {
    .kind = "timerfd",
    .read = timerfd_read,
    .poll = timerfd_poll,
    .close = timerfd_close,
};
