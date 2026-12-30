#include <sched.h>
#include <stdatomic.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include "kernel/touch.h"
#include "kernel/calls.h"
#include "kernel/ns.h"
#include "util/hostfd.h"

#define FUTEX_WAIT_ 0
#define FUTEX_WAKE_ 1
#define FUTEX_REQUEUE_ 3
#define FUTEX_CMP_REQUEUE_ 4
#define FUTEX_WAKE_OP_ 5
#define FUTEX_LOCK_PI_ 6
#define FUTEX_UNLOCK_PI_ 7
#define FUTEX_TRYLOCK_PI_ 8
#define FUTEX_WAIT_BITSET_ 9
#define FUTEX_WAKE_BITSET_ 10
#define FUTEX_LOCK_PI2_ 13
#define FUTEX_WAITERS_ 0x80000000u
#define FUTEX_OWNER_DIED_ 0x40000000u
#define FUTEX_TID_MASK_ 0x3fffffffu
#define FUTEX_PRIVATE_FLAG_ 128
#define FUTEX_CLOCK_REALTIME_ 256
#define FUTEX_CMD_MASK_ ~(FUTEX_PRIVATE_FLAG_ | FUTEX_CLOCK_REALTIME_)

// FUTEX_WAKE_OP val3 encoding (see Linux kernel futex.h)
#define FUTEX_OP_SET   0
#define FUTEX_OP_ADD   1
#define FUTEX_OP_OR    2
#define FUTEX_OP_ANDN  3
#define FUTEX_OP_XOR   4
#define FUTEX_OP_OPARG_SHIFT 8

#define FUTEX_OP_CMP_EQ 0
#define FUTEX_OP_CMP_NE 1
#define FUTEX_OP_CMP_LT 2
#define FUTEX_OP_CMP_LE 3
#define FUTEX_OP_CMP_GT 4
#define FUTEX_OP_CMP_GE 5

struct futex {
    atomic_uint refcount;
    struct mem *mem;
    addr_t addr;
    unsigned bucket;   // of futex_hash and futex_waiters
    struct list queue;
    struct list chain; // locked by futex_hash_lock
};

struct futex_wait {
    cond_t cond;
    struct futex *futex; // will be changed by a requeue
    struct list queue;
    struct task *task;   // owning task (for per-thread futex_pipe wakeup)
    unsigned stripe;     // the lock of futex's word; a requeue changes it under both stripes
    // 0 queued; 1 taken off the queue by a waker, its wake on the way
    // (futex_wake_flush, after the stripe is let go); 2 woken. The waiter
    // returns, and its frame goes, only at 2.
    int woken;
};

#define FUTEX_HASH_BITS 12
#define FUTEX_HASH_SIZE (1 << FUTEX_HASH_BITS)
// The table is locked in stripes, FUTEX_HASH_SIZE / FUTEX_STRIPES buckets to
// a lock. One lock for all of it had the 12 rayon workers of a typst compile
// (2.8 M futex calls in 7 s, each worker sleeping on a word of its own)
// queue up behind each other: a quarter of the emulator's mutex waits.
#define FUTEX_STRIPES 64
// Spinlocks: what they cover is short (a lookup, a queue operation, the
// writes that wake waiters), and threads that contend for one word (musl's
// allocator lock under a dozen threads) all come to the same stripe. As
// mutexes, the losers slept in the kernel: a third of typst's samples were
// in that wait.
static _Atomic int futex_stripe_locks[FUTEX_STRIPES];
static struct list futex_hash[FUTEX_HASH_SIZE];
// Waits queued on the bucket's words. FUTEX_WAKE reads it before it takes
// the stripe and leaves when it is 0: most wakes find nobody (a mutex
// unlock that saw the waiters bit set by a waiter that has since gone, a
// thread pool's "work may be here" after every job), and with a dozen
// threads on one word the stripe was what they waited for. A wait counts
// itself before it reads the word, a wake reads the count after the word
// was written (a fence on each side): one of them sees the other.
static _Atomic unsigned futex_waiters[FUTEX_HASH_SIZE];

static inline void futex_slock(unsigned i) {
    _Atomic int *l = &futex_stripe_locks[i];
    for (unsigned n = 0;; n++) {
        if (atomic_load_explicit(l, memory_order_relaxed) == 0 &&
                atomic_exchange_explicit(l, 1, memory_order_acquire) == 0)
            return;
        if (n < 2000) {
#if defined(__aarch64__)
            __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause" ::: "memory");
#endif
        } else {
            sched_yield();
        }
    }
}
static inline void futex_sunlock(unsigned i) {
    atomic_store_explicit(&futex_stripe_locks[i], 0, memory_order_release);
}

static void __attribute__((constructor)) init_futex_hash() {
    for (int i = 0; i < FUTEX_HASH_SIZE; i++)
        list_init(&futex_hash[i]);
}

// Mixed before it is split in buckets and stripes: the low bits of a futex
// word are not random (the workers' words a thread pool pads to cache lines
// are 128 bytes apart, and all went to one stripe when it was addr % 64).
static inline uint64_t futex_mix(addr_t addr) {
    uint64_t h = ((uint64_t) addr >> 2) ^ ((uintptr_t) current->mem >> 4);
    return h * 0x9E3779B97F4A7C15ull;
}
static inline unsigned futex_bucket(addr_t addr) {
    return (unsigned) (futex_mix(addr) >> (64 - FUTEX_HASH_BITS));
}
static inline unsigned futex_stripe(addr_t addr) {
    return futex_bucket(addr) % FUTEX_STRIPES;
}
// Two words at once (requeue, wake_op): in index order, each stripe once.
static void futex_lock_stripes(unsigned a, unsigned b) {
    if (a == b) {
        futex_slock(a);
        return;
    }
    futex_slock(a < b ? a : b);
    futex_slock(a < b ? b : a);
}
static void futex_unlock_stripes(unsigned a, unsigned b) {
    futex_sunlock(a);
    if (a != b)
        futex_sunlock(b);
}

// Caller holds the stripe of addr.
static struct futex *futex_get_unlocked(addr_t addr) {
    struct list *bucket = &futex_hash[futex_bucket(addr)];
    struct futex *futex;
    list_for_each_entry(bucket, futex, chain) {
        if (futex->addr == addr && futex->mem == current->mem) {
            futex->refcount++;
            return futex;
        }
    }

    futex = malloc(sizeof(struct futex));
    if (futex == NULL)
        return NULL;
    futex->refcount = 1;
    futex->mem = current->mem;
    futex->addr = addr;
    futex->bucket = futex_bucket(addr);
    list_init(&futex->queue);
    list_add(bucket, &futex->chain);
    return futex;
}

// Returns the futex for the current process at the given addr, and locks it
// Unlocked variant is available for times when you need to get two futexes at once
static struct futex *futex_get(addr_t addr) {
    futex_slock(futex_stripe(addr));
    struct futex *futex = futex_get_unlocked(addr);
    if (futex == NULL)
        futex_sunlock(futex_stripe(addr));
    return futex;
}

static void futex_put_unlocked(struct futex *futex) {
    if (--futex->refcount == 0) {
        assert(list_empty(&futex->queue));
        list_remove(&futex->chain);
        free(futex);
    }
}

// Must be called on the result of futex_get when you're done with it
// Also has an unlocked version, for releasing the result of futex_get_unlocked
static void futex_put(struct futex *futex) {
    unsigned stripe = futex_stripe(futex->addr);   // before the put frees it
    futex_put_unlocked(futex);
    futex_sunlock(stripe);
}

static int futex_load(struct futex *futex, dword_t *out) {
    assert(futex->mem == current->mem);
    // (read before the lock goes: another thread may unmap it)
    read_wrlock(&current->mem->lock);
    dword_t *ptr = mem_ptr(current->mem, futex->addr, MEM_READ);
    bool is_there = ptr != NULL && touch_guest(ptr, 4, *out = *ptr);
    read_wrunlock(&current->mem->lock);
    return !is_there;
}

// Debug: per-thread record of the futex address currently being waited on
// (0 when not in futex_wait). Read by the ISH_FUTEX_DBG dumper via pid map.
#define FUTEX_DBG_MAX 64
static struct { int pid; addr_t uaddr; dword_t val; } g_futex_waiters[FUTEX_DBG_MAX];
// Gate the bookkeeping on ISH_FUTEX_DBG: without it, every futex_wait would run
// a 64-entry linear scan on entry AND exit for no reason. JSC/Go hammer futex,
// so keep this off the hot path unless the diagnostic is actually requested.
static int g_futex_dbg = 0;
__attribute__((constructor)) static void init_futex_dbg(void) {
    g_futex_dbg = getenv("ISH_FUTEX_DBG") ? 1 : 0;
}
static void futex_dbg_set(int pid, addr_t uaddr, dword_t val) {
    if (!g_futex_dbg)
        return;
    for (int i = 0; i < FUTEX_DBG_MAX; i++) {
        if (g_futex_waiters[i].pid == pid || g_futex_waiters[i].pid == 0) {
            g_futex_waiters[i].pid = pid;
            g_futex_waiters[i].uaddr = uaddr;
            g_futex_waiters[i].val = val;
            return;
        }
    }
}
addr_t futex_dbg_get(int pid) {
    for (int i = 0; i < FUTEX_DBG_MAX; i++)
        if (g_futex_waiters[i].pid == pid) return g_futex_waiters[i].uaddr;
    return 0;
}

static addr_t futex_watch_addr(void) {
    static addr_t a = 1;
    if (a == 1) { const char *e = getenv("ISH_FUTEX_WATCH"); a = e ? strtoull(e, NULL, 16) : 0; }
    return a;
}

// [T-ish-futex-uptime-clock] The wait loop only measures a relative timeout.
// On Darwin CLOCK_MONOTONIC goes through _mach_boottime_usec() and
// gettimeofday() on every read; with dozens of threads in timed waits
// (Chromium), those reads were 6% of the host CPU of a page render.
// CLOCK_UPTIME_RAW reads the counter and nothing else.
static int64_t futex_now_ns(void) {
#if defined(__APPLE__)
    return (int64_t) clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t) now.tv_sec * 1000000000LL + now.tv_nsec;
#endif
}

static int futex_wait(addr_t uaddr, dword_t val, struct timespec *timeout) {
    futex_dbg_set(current->pid, uaddr, val);
    if (timeout != NULL && timeout->tv_sec > 1000000000)
        timeout->tv_sec = 1000000000;       // in ns this is still a number
    struct futex *futex = futex_get(uaddr);
    if (futex == NULL)
        return _ENOMEM;
    if (uaddr == futex_watch_addr()) {
        dword_t rv = 0xdeadbeef; void *hp = NULL;
        { dword_t *vp = mem_ptr(current->mem, uaddr, MEM_READ); if (vp && touch_guest(vp, 4, rv = *vp)) hp = vp; }
        fprintf(stderr, "[fw] pid=%d WAIT uaddr=0x%llx expect_val=0x%x actual_mem=0x%x hostptr=%p %s\n",
                current->pid, (unsigned long long)uaddr, val, rv, hp,
                rv != val ? "(MISMATCH→EAGAIN)" : "(match→sleep)");
    }
    int err = 0;
    dword_t tmp;
    atomic_fetch_add_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
    if (futex_load(futex, &tmp))
        err = _EFAULT;
    else if (tmp != val)
        err = _EAGAIN;
    else {
        // Lazily create per-thread futex pipe (reused across all futex_wait calls)
#ifdef _WIN32
        if (current->futex_wake == NULL && (current->futex_wake = px_wake_new()) == NULL) {
            atomic_fetch_sub_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
            futex_put(futex);
            return _ENOMEM;
        }
        px_wake_clear(current->futex_wake);
#else
        if (current->futex_pipe[0] == -1) {
            if (host_pipe(current->futex_pipe) < 0) {
                atomic_fetch_sub_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
                futex_put(futex);
                return _ENOMEM;
            }
            fcntl(current->futex_pipe[0], F_SETFL, O_NONBLOCK);
            fcntl(current->futex_pipe[1], F_SETFL, O_NONBLOCK);
        }
        // Drain any stale bytes from previous wakeups
        { char buf[16]; while (read(current->futex_pipe[0], buf, sizeof(buf)) > 0) {} }
#endif

        struct futex_wait wait;
        wait.cond = COND_INITIALIZER;
        wait.futex = futex;
        wait.task = current;
        wait.stripe = futex_stripe(uaddr);
        wait.woken = 0;

        // Stay in queue so futex_wakelike can find us and write to our pipe
        list_add_tail(&futex->queue, &wait.queue);
        futex_sunlock(wait.stripe);

        // Calculate deadline for timed waits
        int64_t deadline_ns = 0; // 0 = infinite
        if (timeout)
            deadline_ns = futex_now_ns() + (int64_t)timeout->tv_sec * 1000000000LL + timeout->tv_nsec;

        current->blocking = true;
        int stall_count = 0;
#ifndef _WIN32
        struct pollfd pfd = { .fd = current->futex_pipe[0], .events = POLLIN };
#endif
        for (;;) {
            // Compute poll timeout
            int poll_ms;
            if (deadline_ns) {
                int64_t remain_ns = deadline_ns - futex_now_ns();
                if (remain_ns <= 0) { err = _ETIMEDOUT; break; }
                // [T-ish-futex-subms-timeout] This used to be
                // `remain_ms = remain / 1e6; if (remain_ms <= 0) ETIMEDOUT`:
                // integer truncation made every sub-millisecond timeout — and
                // the final <1 ms of every longer one — return ETIMEDOUT
                // WITHOUT waiting. Go's runtime sleeps on futexes for
                // "nanoseconds until the next timer", which is usually
                // sub-ms, so each wait came straight back, the scheduler
                // re-checked nanotime() and netpoll(0) and slept again: an
                // idle tsproxy burned ~35% of a core at ~98k syscalls/s
                // (futex / clock_gettime / epoll_pwait, [CPUTop] 2026-09-19).
                // Sub-ms remainders now sleep for exactly that long on the
                // host (a wake in the meantime is picked up by the 0 ms poll
                // below, so latency is bounded by the remainder itself);
                // ms-scale remainders poll for the whole milliseconds and
                // leave the fraction to the sub-ms branch on the next turn,
                // so a 1.5 ms wait is 1 ms of poll + 0.5 ms of sleep. A futex
                // may wake late by scheduling slack, never early.
                if (remain_ns < 1000000LL) {
                    struct timespec ts = { .tv_sec = 0, .tv_nsec = (long) remain_ns };
                    nanosleep(&ts, NULL);   // EINTR (signal) just falls through to the checks
                    poll_ms = 0;
                } else {
                    int64_t remain_ms = remain_ns / 1000000LL;   // >= 1 here
                    poll_ms = remain_ms > 100 ? 100 : (int)remain_ms;
                }
            } else {
                poll_ms = 100; // 100ms safety-net timeout for signal/stall checks
            }

#ifdef _WIN32
            int ret = px_wake_wait(current->futex_wake, poll_ms);
            if (ret > 0) {
                err = 0;
                break;
            }
#else
            int ret = poll(&pfd, 1, poll_ms);
            if (ret > 0) {
                // Woken by pipe write — drain it
                char buf[16];
                while (read(current->futex_pipe[0], buf, sizeof(buf)) > 0) {}
                err = 0;
                break;
            }
#endif
            // ret == 0 (timeout) or ret < 0 (EINTR from signal) — check conditions

            stall_count++;
            if (current->group->doing_group_exit) {
                err = _EINTR; break;
            }
            if (current->sighand) {
                lock(&current->sighand->lock);
                bool sig_pending = !!(current->pending & ~current->blocked);
                unlock(&current->sighand->lock);
                if (sig_pending) { err = _EINTR; break; }
            }
            // Check value periodically (every ~100ms instead of every 10ms)
            read_wrlock(&current->mem->lock);
            dword_t *ptr = mem_ptr(current->mem, uaddr, MEM_READ);
            bool changed = false;
            bool is_there = ptr != NULL && touch_guest(ptr, 4, changed = *ptr != val);
            read_wrunlock(&current->mem->lock);
            if (!is_there) { err = _EFAULT; break; }
            if (changed) { err = 0; break; }
            // Debug: dump all threads' state once when stalled past a short
            // gated threshold (ISH_FUTEX_DBG=<seconds>). Helps diagnose which
            // thread holds the lock the stalled thread is waiting on.
            {
                static int dbg_secs = -2;
                if (dbg_secs == -2) {
                    const char *e = getenv("ISH_FUTEX_DBG");
                    dbg_secs = e ? atoi(e) : -1;
                }
                static int dumped = 0;
                if (dbg_secs > 0 && stall_count == dbg_secs * 10 &&
                        __atomic_exchange_n(&dumped, 1, __ATOMIC_SEQ_CST) == 0) {
                    dword_t curval = 0xffffffff;
                    { dword_t *vp = mem_ptr(current->mem, uaddr, MEM_READ); if (vp) touch_guest(vp, 4, curval = *vp); }
                    printk("FUTEX-DBG: pid=%d stalled %ds on uaddr=0x%x (curval=0x%x, waited-for val=%d)\n",
                           current->pid, stall_count/10, uaddr, curval, val);
                    lock(&pids_lock);
                    struct task *t;
                    list_for_each_entry(&current->group->threads, t, group_links) {
                        addr_t waddr = futex_dbg_get(t->pid);
                        dword_t wv = 0xffffffff;
                        if (waddr) { dword_t *vp = mem_ptr(t->mem, waddr, MEM_READ); if (vp) touch_guest(vp, 4, wv = *vp); }
                        printk("  thread pid=%d blocking=%d x8=%lld futex_uaddr=0x%llx curval=0x%x pc=0x%llx lr=0x%llx x0=0x%llx x1=0x%llx\n",
                               t->pid, t->blocking, (long long)t->cpu.regs[8],
                               (unsigned long long)waddr, wv,
                               (unsigned long long)t->cpu.pc,
                               (unsigned long long)t->cpu.regs[30],
                               (unsigned long long)t->cpu.regs[0],
                               (unsigned long long)t->cpu.regs[1]);
                    }
                    unlock(&pids_lock);
                }
            }
            // [T-ish-futex-valve-removal] This used to be a "safety valve"
            // that exit_group(0)'d the whole process once any one thread had
            // sat in an untimed futex_wait for 180s (5d8e1e1a, added for
            // Node/npm exit hangs). It judged "stuck" from a single thread,
            // so it killed every idle Go program: the Go runtime parks idle
            // Ms in untimed futex waits while the program is perfectly alive
            // (a 15 s time.Sleep loop died at exactly 3:00, reported
            // 2026-09-22), and it reported the kill as a clean exit 0.
            //
            // The hangs it papered over had real causes that are fixed:
            // lost wakes (condvar -> per-thread pipe, plus the value re-check
            // above every 100 ms), exit_group not interrupting blocked
            // siblings (doing_group_exit check above), and FUTEX_CMP_REQUEUE /
            // FUTEX_WAKE_OP returning ENOSYS (a820b16a, 20 min after the
            // valve). With the re-check in place, a wait still stalled here
            // means no thread ever changed the word: either the guest is
            // idle or deadlocked the way it would be on Linux, or iSH lost a
            // wake somewhere else. Neither is the kernel's to kill, and
            // killing destroys the evidence of the second. So only say so,
            // once per wait, without needing ISH_EXEC_TRACE; a stuck command
            // is ended by the caller's own timeout (shell_execute kills the
            // process group and reports it as a timeout).
            if (timeout == NULL && stall_count == 1800) { // 1800 * 100ms = 180s
                int live = 0;
                lock(&pids_lock);
                lock(&current->group->lock);
                struct task *t;
                list_for_each_entry(&current->group->threads, t, group_links)
                    live++;
                unlock(&current->group->lock);
                unlock(&pids_lock);
                printk("FUTEX-STALL: pid=%d (%s) in untimed futex_wait(uaddr=0x%x val=%d) for 180s, %d threads; not killed (ISH_FUTEX_DBG=<secs> dumps every thread)\n",
                       current->pid, current->comm, uaddr, val, live);
            }
        }
        current->blocking = false;

        // Remove from queue (pipe stays open for reuse). A requeue may have
        // moved the wait to another word, under both words' stripes: lock
        // the stripe the wait names and make sure it still names it.
        unsigned stripe;
        for (;;) {
            stripe = __atomic_load_n(&wait.stripe, __ATOMIC_ACQUIRE);
            futex_slock(stripe);
            if (__atomic_load_n(&wait.stripe, __ATOMIC_ACQUIRE) == stripe)
                break;
            futex_sunlock(stripe);
        }
        if (!list_null(&wait.queue)) {   // not taken off by a wake: still counted
            list_remove(&wait.queue);
            atomic_fetch_sub_explicit(&futex_waiters[wait.futex->bucket], 1, memory_order_seq_cst);
        }
        futex_put_unlocked(wait.futex);
        futex_sunlock(stripe);
        // a waker that took us off the queue is still to write our pipe
        for (unsigned n = 0; __atomic_load_n(&wait.woken, __ATOMIC_ACQUIRE) == 1; n++) {
            if (n < 2000) {
#if defined(__aarch64__)
                __asm__ volatile("isb" ::: "memory");
#endif
            } else {
                sched_yield();
            }
        }
        goto futex_wait_done;
    }
    atomic_fetch_sub_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
    futex_put(futex);
futex_wait_done:
    futex_dbg_set(current->pid, 0, 0);
    STRACE("%d end futex(FUTEX_WAIT)", current->pid);
    return err;
}

// Wake via per-thread pipe write — the waiter is blocked on poll(futex_pipe[0])
static void futex_wake_one(struct futex_wait *wait) {
#ifdef _WIN32
    if (wait->task->futex_wake != NULL)
        px_wake_set(wait->task->futex_wake);
#else
    if (wait->task->futex_pipe[1] != -1) {
        char c = 1;
        write(wait->task->futex_pipe[1], &c, 1);
    }
#endif
}

// The waiters taken off a queue whose wake (a system call each) is still to
// be done, once the stripe is let go: with a dozen threads on one word, the
// writes were most of what the others waited for.
#define FUTEX_WAKE_BATCH 64
static __thread struct futex_wait *futex_pending[FUTEX_WAKE_BATCH];
static __thread unsigned futex_npending;

static void futex_wake_flush(void) {
    for (unsigned i = 0; i < futex_npending; i++) {
        struct futex_wait *wait = futex_pending[i];
        futex_wake_one(wait);
        __atomic_store_n(&wait->woken, 2, __ATOMIC_RELEASE);   // the waiter may go now
    }
    futex_npending = 0;
}

// Takes up to `max` waiters off the given futex's queue, to be woken by
// futex_wake_flush() once the caller has let the stripe go. Caller must hold
// its stripe.
static unsigned futex_wake_queue(struct futex *futex, dword_t max) {
    struct futex_wait *wait, *tmp;
    unsigned woken = 0;
    list_for_each_entry_safe(&futex->queue, wait, tmp, queue) {
        if (woken >= max)
            break;
        list_remove(&wait->queue);
        atomic_fetch_sub_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
        if (futex_npending < FUTEX_WAKE_BATCH) {
            __atomic_store_n(&wait->woken, 1, __ATOMIC_RELEASE);
            futex_pending[futex_npending++] = wait;
        } else {
            futex_wake_one(wait);
            __atomic_store_n(&wait->woken, 2, __ATOMIC_RELEASE);
        }
        woken++;
    }
    return woken;
}

// Moves up to `max` waiters to the futex at addr, whose stripe is `stripe`.
// Both stripes are the caller's.
static unsigned futex_requeue(struct futex *futex, addr_t addr, dword_t max, unsigned stripe) {
    struct futex_wait *wait, *tmp;
    unsigned requeued = 0;
    // To where they are: counted, not moved to the end, where the loop would
    // meet them again and again.
    if (addr == futex->addr) {
        list_for_each_entry(&futex->queue, wait, queue) {
            if (requeued >= max)
                break;
            requeued++;
        }
        return requeued;
    }
    struct futex *futex2 = futex_get_unlocked(addr);
    if (futex2 == NULL)
        return 0;
    list_for_each_entry_safe(&futex->queue, wait, tmp, queue) {
        if (requeued >= max)
            break;
        // The destination's count goes up first: a FUTEX_WAKE there reads it
        // without the stripe (futex_wakelike) and would pass a waiter already
        // on the queue by, to sleep on until its safety poll.
        atomic_fetch_add_explicit(&futex_waiters[futex2->bucket], 1, memory_order_seq_cst);
        list_remove(&wait->queue);
        list_add_tail(&futex2->queue, &wait->queue);
        atomic_fetch_sub_explicit(&futex_waiters[futex->bucket], 1, memory_order_seq_cst);
        assert(futex->refcount > 1); // the caller keeps a reference
        futex->refcount--;
        futex2->refcount++;
        wait->futex = futex2;
        __atomic_store_n(&wait->stripe, stripe, __ATOMIC_RELEASE);
        requeued++;
    }
    futex_put_unlocked(futex2);
    return requeued;
}

static int futex_wakelike(int op, addr_t uaddr, dword_t wake_max, dword_t requeue_max, addr_t requeue_addr) {
    if (op == FUTEX_WAKE_) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   // after the guest's write of the word
        if (atomic_load_explicit(&futex_waiters[futex_bucket(uaddr)], memory_order_seq_cst) == 0)
            return 0;
    }
    unsigned s1 = futex_stripe(uaddr), s2 = op == FUTEX_REQUEUE_ ? futex_stripe(requeue_addr) : s1;
    futex_lock_stripes(s1, s2);
    struct futex *futex = futex_get_unlocked(uaddr);
    if (futex == NULL) {
        futex_unlock_stripes(s1, s2);
        return _ENOMEM;
    }

    unsigned woken = futex_wake_queue(futex, wake_max);
    if (uaddr == futex_watch_addr()) {
        dword_t mv = 0xdead; void *hp = NULL;
        { dword_t *vp = mem_ptr(current->mem, uaddr, MEM_READ); if (vp && touch_guest(vp, 4, mv = *vp)) hp = vp; }
        fprintf(stderr, "[fw] pid=%d WAKE 0x%llx woken=%u mem_after_wake=0x%x hostptr=%p\n",
                current->pid, (unsigned long long)uaddr, woken, mv, hp);
    }

    if (op == FUTEX_REQUEUE_) {
        woken += futex_requeue(futex, requeue_addr, requeue_max, s2);
    }

    futex_put_unlocked(futex);
    futex_unlock_stripes(s1, s2);
    futex_wake_flush();
    return woken;
}

int futex_wake(addr_t uaddr, dword_t wake_max) {
    return futex_wakelike(FUTEX_WAKE_, uaddr, wake_max, 0, 0);
}

// FUTEX_CMP_REQUEUE: like FUTEX_REQUEUE, but first atomically check *uaddr == expected.
// Returns total woken+requeued, or _EAGAIN on mismatch, or _EFAULT on bad addr.
static int futex_cmp_requeue(addr_t uaddr, dword_t wake_max, dword_t requeue_max,
                             addr_t requeue_addr, dword_t expected) {
    unsigned s1 = futex_stripe(uaddr), s2 = futex_stripe(requeue_addr);
    futex_lock_stripes(s1, s2);
    struct futex *futex = futex_get_unlocked(uaddr);
    if (futex == NULL) {
        futex_unlock_stripes(s1, s2);
        return _ENOMEM;
    }

    int err = 0;
    dword_t cur;
    if (futex_load(futex, &cur))
        err = _EFAULT;
    else if (cur != expected)
        err = _EAGAIN;
    if (err != 0) {
        futex_put_unlocked(futex);
        futex_unlock_stripes(s1, s2);
        return err;
    }

    unsigned woken = futex_wake_queue(futex, wake_max);
    unsigned requeued = futex_requeue(futex, requeue_addr, requeue_max, s2);

    futex_put_unlocked(futex);
    futex_unlock_stripes(s1, s2);
    return woken + requeued;
}

// FUTEX_WAKE_OP: atomic RMW on *uaddr2, then wake up to val waiters on uaddr,
// and — if the old value of *uaddr2 satisfies the comparison — wake up to val2
// waiters on uaddr2. val3 encodes the op, oparg, cmp, and cmparg (see Linux).
static int futex_wake_op(addr_t uaddr, dword_t wake_max1, addr_t uaddr2,
                         dword_t wake_max2, dword_t val3) {
    int op_code = (val3 >> 28) & 0xf;
    int cmp_code = (val3 >> 24) & 0xf;
    // oparg/cmparg are 12-bit sign-extended.
    int32_t oparg  = (int32_t)((val3 << 8)) >> 20;  // bits [23:12] sign-extended
    int32_t cmparg = (int32_t)((val3 << 20)) >> 20; // bits [11:0] sign-extended

    bool shift = (op_code & FUTEX_OP_OPARG_SHIFT) != 0;
    op_code &= ~FUTEX_OP_OPARG_SHIFT;
    if (shift) {
        if (oparg < 0 || oparg > 31)
            return _EINVAL;
        oparg = 1 << oparg;
    }

    // Atomic RMW on *uaddr2.
    // We must hold mem->lock across mem_ptr+atomic op so the mapping can't vanish.
    read_wrlock(&current->mem->lock);
    uint32_t *ptr = mem_ptr(current->mem, uaddr2, MEM_WRITE);
    if (ptr == NULL) {
        read_wrunlock(&current->mem->lock);
        return _EFAULT;
    }
    if (op_code < FUTEX_OP_SET || op_code > FUTEX_OP_XOR) {
        read_wrunlock(&current->mem->lock);
        return _ENOSYS;
    }
    uint32_t oldval = 0;
    bool is_there = touch_guest(ptr, 4,
        oldval = op_code == FUTEX_OP_SET ? __atomic_exchange_n(ptr, (uint32_t) oparg, __ATOMIC_SEQ_CST) :
                 op_code == FUTEX_OP_ADD ? __atomic_fetch_add(ptr, (uint32_t) oparg, __ATOMIC_SEQ_CST) :
                 op_code == FUTEX_OP_OR ? __atomic_fetch_or(ptr, (uint32_t) oparg, __ATOMIC_SEQ_CST) :
                 op_code == FUTEX_OP_ANDN ? __atomic_fetch_and(ptr, (uint32_t) ~oparg, __ATOMIC_SEQ_CST) :
                                            __atomic_fetch_xor(ptr, (uint32_t) oparg, __ATOMIC_SEQ_CST));
    read_wrunlock(&current->mem->lock);
    if (!is_there)
        return _EFAULT;

    int32_t sold = (int32_t)oldval;
    bool cmp_true;
    switch (cmp_code) {
        case FUTEX_OP_CMP_EQ: cmp_true = (sold == cmparg); break;
        case FUTEX_OP_CMP_NE: cmp_true = (sold != cmparg); break;
        case FUTEX_OP_CMP_LT: cmp_true = (sold <  cmparg); break;
        case FUTEX_OP_CMP_LE: cmp_true = (sold <= cmparg); break;
        case FUTEX_OP_CMP_GT: cmp_true = (sold >  cmparg); break;
        case FUTEX_OP_CMP_GE: cmp_true = (sold >= cmparg); break;
        default: return _ENOSYS;
    }

    // Wake waiters on both queues, under both words' stripes.
    unsigned s1 = futex_stripe(uaddr), s2 = cmp_true ? futex_stripe(uaddr2) : s1;
    futex_lock_stripes(s1, s2);
    struct futex *f1 = futex_get_unlocked(uaddr);
    if (f1 == NULL) { futex_unlock_stripes(s1, s2); return _ENOMEM; }
    unsigned total = futex_wake_queue(f1, wake_max1);
    if (cmp_true) {
        struct futex *f2 = futex_get_unlocked(uaddr2);
        if (f2 != NULL) {
            total += futex_wake_queue(f2, wake_max2);
            futex_put_unlocked(f2);
        }
    }
    futex_put_unlocked(f1);
    futex_unlock_stripes(s1, s2);
    return total;
}

// Priority-inheritance futexes (FUTEX_LOCK_PI and friends), which musl uses
// for PTHREAD_PRIO_INHERIT mutexes. The word holds the owner's tid, with
// FUTEX_WAITERS set while someone sleeps on it so the owner's unlock comes
// to the kernel. These returned EINVAL, and musl's lock then slept forever
// on a dummy word: Chromium's threads hung on their first contended PI lock.
// No priority boosting (iSH has no priorities to boost): a waiter sets
// FUTEX_WAITERS and sleeps in futex_wait on exactly the value it saw, so an
// unlock in between makes the wait return at once, and a woken waiter
// retries the acquire rather than being handed the lock.

// Is anyone queued on uaddr? Called with the stripe of uaddr held.
static bool futex_pi_has_waiters(addr_t uaddr) {
    struct futex *f = futex_get_unlocked(uaddr);
    if (f == NULL)
        return false;
    bool waiters = !list_empty(&f->queue);
    futex_put_unlocked(f);
    return waiters;
}

// The word of a lock, each false if its page is gone.
static bool word_load(uint32_t *ptr, uint32_t *value) {
    return touch_guest(ptr, 4, *value = __atomic_load_n(ptr, __ATOMIC_SEQ_CST));
}
static bool word_store(uint32_t *ptr, uint32_t value) {
    return touch_guest(ptr, 4, __atomic_store_n(ptr, value, __ATOMIC_SEQ_CST));
}
static bool word_change(uint32_t *ptr, uint32_t old, uint32_t new, bool *done) {
    return touch_guest(ptr, 4, *done = __atomic_compare_exchange_n(ptr, &old, new, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
}

// One attempt to take the lock. 0 if taken, _EAGAIN with *seen set to the
// word (FUTEX_WAITERS now set in it) if someone else owns it.
static int futex_pi_try(addr_t uaddr, bool set_waiters, dword_t *seen) {
    dword_t tid = pid_nr(current->pid) & FUTEX_TID_MASK_;
    unsigned stripe = futex_stripe(uaddr);
    futex_slock(stripe);
    read_wrlock(&current->mem->lock);
    uint32_t *ptr = mem_ptr(current->mem, uaddr, MEM_WRITE);
    int err;
    if (ptr == NULL) {
        err = _EFAULT;
        goto out;
    }
    for (;;) {
        uint32_t old, new;
        bool done;
        err = _EFAULT;
        if (!word_load(ptr, &old))
            break;
        uint32_t owner = old & FUTEX_TID_MASK_;
        if (owner == tid) {
            err = _EDEADLK;
            break;
        }
        if (owner == 0) {
            new = tid | (old & FUTEX_OWNER_DIED_) |
                (futex_pi_has_waiters(uaddr) ? FUTEX_WAITERS_ : 0);
            if (!word_change(ptr, old, new, &done))
                break;
            if (done) {
                err = 0;
                break;
            }
            continue;
        }
        if (!set_waiters) {
            err = _EAGAIN;
            break;
        }
        new = old | FUTEX_WAITERS_;
        if (new != old && !word_change(ptr, old, new, &done))
            break;
        if (new == old || done) {
            *seen = new;
            err = _EAGAIN;
            break;
        }
    }
out:
    read_wrunlock(&current->mem->lock);
    futex_sunlock(stripe);
    return err;
}

// deadline: absolute, on CLOCK_REALTIME if realtime else CLOCK_MONOTONIC;
// NULL to wait for ever
static int futex_lock_pi(addr_t uaddr, struct timespec *deadline, bool realtime) {
    for (;;) {
        dword_t seen;
        int err = futex_pi_try(uaddr, true, &seen);
        if (err != _EAGAIN)
            return err;
        struct timespec rel, *timeout = NULL;
        if (deadline != NULL) {
            struct timespec now;
            clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
            rel.tv_sec = deadline->tv_sec - now.tv_sec;
            rel.tv_nsec = deadline->tv_nsec - now.tv_nsec;
            if (rel.tv_nsec < 0) {
                rel.tv_sec--;
                rel.tv_nsec += 1000000000;
            }
            if (rel.tv_sec < 0)
                return _ETIMEDOUT;
            timeout = &rel;
        }
        err = futex_wait(uaddr, seen, timeout);
        if (err == _ETIMEDOUT || err == _EINTR || err == _EFAULT)
            return err;
        // woken, or the word changed under us: try again
    }
}

static int futex_unlock_pi(addr_t uaddr) {
    dword_t tid = pid_nr(current->pid) & FUTEX_TID_MASK_;
    unsigned stripe = futex_stripe(uaddr);
    futex_slock(stripe);
    read_wrlock(&current->mem->lock);
    uint32_t *ptr = mem_ptr(current->mem, uaddr, MEM_WRITE);
    uint32_t old;
    if (ptr == NULL || !word_load(ptr, &old)) {
        read_wrunlock(&current->mem->lock);
        futex_sunlock(stripe);
        return _EFAULT;
    }
    if ((old & FUTEX_TID_MASK_) != tid) {
        read_wrunlock(&current->mem->lock);
        futex_sunlock(stripe);
        return _EPERM;
    }
    struct futex *f = futex_get_unlocked(uaddr);
    if (f == NULL) {
        read_wrunlock(&current->mem->lock);
        futex_sunlock(stripe);
        return _ENOMEM;
    }
    // Waiters still queued after the one woken keep FUTEX_WAITERS set, so
    // the next owner's unlock comes here too. Only the owner may change the
    // word while it is owned, so a plain store is enough.
    futex_wake_queue(f, 1);
    bool is_there = word_store(ptr, list_empty(&f->queue) ? 0 : FUTEX_WAITERS_);
    futex_put_unlocked(f);
    read_wrunlock(&current->mem->lock);
    futex_sunlock(stripe);
    return is_there ? 0 : _EFAULT;
}

static dword_t sys_futex_(addr_t uaddr, dword_t op, dword_t val, addr_t timeout_or_val2, addr_t uaddr2, dword_t val3);

dword_t sys_futex(addr_t uaddr, dword_t op, dword_t val, addr_t timeout_or_val2, addr_t uaddr2, dword_t val3) {
    dword_t res = sys_futex_(uaddr, op, val, timeout_or_val2, uaddr2, val3);
    futex_wake_flush();   // whatever the operation took off a queue
    return res;
}

static dword_t sys_futex_(addr_t uaddr, dword_t op, dword_t val, addr_t timeout_or_val2, addr_t uaddr2, dword_t val3) {
    if (!(op & FUTEX_PRIVATE_FLAG_)) {
        STRACE("!FUTEX_PRIVATE ");
    }
    int cmd = op & FUTEX_CMD_MASK_;
    // A futex is a word at its place. Across the end of a page it would be
    // read from what is behind it on the host, and an atomic operation faults.
    if (uaddr % sizeof(dword_t) != 0)
        return _EINVAL;
    if ((cmd == FUTEX_REQUEUE_ || cmd == FUTEX_CMP_REQUEUE_ || cmd == FUTEX_WAKE_OP_) && uaddr2 % sizeof(dword_t) != 0)
        return _EINVAL;
    struct timespec timeout = {0};
    if ((cmd == FUTEX_WAIT_ || cmd == FUTEX_WAIT_BITSET_) && timeout_or_val2) {
        struct timespec_ timeout_;
        if (user_get(timeout_or_val2, timeout_))
            return _EFAULT;
        if (!timespec_take(&timeout_))
            return _EINVAL;
        if (cmd == FUTEX_WAIT_BITSET_) {
            // FUTEX_WAIT_BITSET takes an absolute deadline; convert it to
            // relative for our futex_wait implementation. As on Linux the
            // deadline is on CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME is
            // set. Reading it against the wall clock always made a monotonic
            // deadline (seconds since boot) look decades in the past, so the
            // wait returned ETIMEDOUT at once and the caller, seeing its
            // deadline had not passed, waited again: a busy loop. The guest's
            // CLOCK_MONOTONIC is the host's (clockid_to_real in time.c).
            struct timespec now;
            clock_gettime((op & FUTEX_CLOCK_REALTIME_) ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
            timeout.tv_sec = timeout_.sec - now.tv_sec;
            timeout.tv_nsec = timeout_.nsec - now.tv_nsec;
            if (timeout.tv_nsec < 0) {
                timeout.tv_sec--;
                timeout.tv_nsec += 1000000000;
            }
            if (timeout.tv_sec < 0) {
                timeout.tv_sec = 0;
                timeout.tv_nsec = 0;
            }
        } else {
            timeout.tv_sec = timeout_.sec;
            timeout.tv_nsec = timeout_.nsec;
        }
    }
    switch (cmd) {
        case FUTEX_LOCK_PI_:
        case FUTEX_LOCK_PI2_: {
            // An absolute deadline: FUTEX_LOCK_PI's on CLOCK_REALTIME,
            // FUTEX_LOCK_PI2's on CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME.
            STRACE("futex(FUTEX_LOCK_PI, %#x)", uaddr);
            struct timespec deadline;
            if (timeout_or_val2) {
                struct timespec_ t;
                if (user_get(timeout_or_val2, t))
                    return _EFAULT;
                if (!timespec_take(&t))
                    return _EINVAL;
                deadline.tv_sec = t.sec;
                deadline.tv_nsec = t.nsec;
            }
            bool realtime = cmd == FUTEX_LOCK_PI_ || (op & FUTEX_CLOCK_REALTIME_);
            return futex_lock_pi(uaddr, timeout_or_val2 ? &deadline : NULL, realtime);
        }
        case FUTEX_TRYLOCK_PI_: {
            STRACE("futex(FUTEX_TRYLOCK_PI, %#x)", uaddr);
            dword_t seen;
            return futex_pi_try(uaddr, false, &seen);
        }
        case FUTEX_UNLOCK_PI_:
            STRACE("futex(FUTEX_UNLOCK_PI, %#x)", uaddr);
            return futex_unlock_pi(uaddr);
        case FUTEX_WAIT_:
            STRACE("futex(FUTEX_WAIT, %#x, %d, 0x%x {%ds %dns}) = ...\n", uaddr, val, timeout_or_val2, timeout.tv_sec, timeout.tv_nsec);
            return futex_wait(uaddr, val, timeout_or_val2 ? &timeout : NULL);
        case FUTEX_WAIT_BITSET_:
            // FUTEX_WAIT_BITSET with MATCH_ANY (0xffffffff) is equivalent to FUTEX_WAIT.
            // We ignore the bitset mask (val3) and treat all bits as matching.
            STRACE("futex(FUTEX_WAIT_BITSET, %#x, %d, mask=%#x) = ...\n", uaddr, val, val3);
            return futex_wait(uaddr, val, timeout_or_val2 ? &timeout : NULL);
        case FUTEX_WAKE_:
            STRACE("futex(FUTEX_WAKE, %#x, %d)", uaddr, val);
            return futex_wakelike(FUTEX_WAKE_, uaddr, val, 0, 0);
        case FUTEX_WAKE_BITSET_:
            // FUTEX_WAKE_BITSET with MATCH_ANY is equivalent to FUTEX_WAKE.
            STRACE("futex(FUTEX_WAKE_BITSET, %#x, %d, mask=%#x)", uaddr, val, val3);
            return futex_wakelike(FUTEX_WAKE_, uaddr, val, 0, 0);
        case FUTEX_REQUEUE_:
            STRACE("futex(FUTEX_REQUEUE, %#x, %d, %#x)", uaddr, val, uaddr2);
            return futex_wakelike(FUTEX_REQUEUE_, uaddr, val, timeout_or_val2, uaddr2);
        case FUTEX_CMP_REQUEUE_:
            STRACE("futex(FUTEX_CMP_REQUEUE, %#x, %d, %#x, expected=%d)", uaddr, val, uaddr2, val3);
            return futex_cmp_requeue(uaddr, val, timeout_or_val2, uaddr2, val3);
        case FUTEX_WAKE_OP_:
            STRACE("futex(FUTEX_WAKE_OP, %#x, %d, %#x, %d, %#x)", uaddr, val, uaddr2, timeout_or_val2, val3);
            return futex_wake_op(uaddr, val, uaddr2, timeout_or_val2, val3);
    }
    STRACE("futex(%#x, %d, %d, timeout=%#x, %#x, %d) ", uaddr, op, val, timeout_or_val2, uaddr2, val3);
    // Loud diagnostic — these should be rare now that CMP_REQUEUE and WAKE_OP are implemented.
    // Returning _EINVAL instead of _ENOSYS lets most userspace libraries fall back to
    // FUTEX_WAKE/WAIT rather than treating it as "kernel too old" and aborting.
    printk_first(16, "SYS_FUTEX: unsupported op=%d (cmd=%d) uaddr=%#x val=%d uaddr2=%#x val3=%#x pid=%d comm=%s\n",
           op, cmd, uaddr, val, uaddr2, val3, current->pid, current->comm);
    return _EINVAL;
}

struct robust_list_head_ {
    addr_t list;
    dword_t offset;
    addr_t list_op_pending;
};

int_t sys_set_robust_list(addr_t robust_list, dword_t len) {
    STRACE("set_robust_list(%#x, %d)", robust_list, len);
    if (len != sizeof(struct robust_list_head_))
        return _EINVAL;
    current->robust_list = robust_list;
    return 0;
}

int_t sys_get_robust_list(pid_t_ pid, addr_t robust_list_ptr, addr_t len_ptr) {
    STRACE("get_robust_list(%d, %#x, %#x)", pid, robust_list_ptr, len_ptr);

    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid_from(pid));
    unlock(&pids_lock);
    if (task != current)
        return _EPERM;

    if (user_put(robust_list_ptr, current->robust_list))
        return _EFAULT;
    if (user_put(len_ptr, (int[]) {sizeof(struct robust_list_head_)}))
        return _EFAULT;
    return 0;
}
