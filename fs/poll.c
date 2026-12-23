#include "util/timer.h"
#include "kernel/task.h"
#include <pthread.h>
#include <string.h>
#include <poll.h>
#include <sched.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <sys/stat.h>
#include <stdio.h>
#include "misc.h"
#include "util/list.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/real.h"

#include "fs/sockrestart.h"

// From kernel/calls.h - avoid circular include
extern _Noreturn void do_exit_group(int status);

#if defined(__linux__)
#include <sys/epoll.h>
#define HAVE_EPOLL 1
#elif defined(__APPLE__)
#include <sys/event.h>
#define HAVE_KQUEUE 1
#elif defined(_WIN32)
#define HAVE_PX_POLL 1
#endif

static int real_poll_init(struct real_poll *real);
static void real_poll_close(struct real_poll *real);
struct real_poll_event {
#if HAVE_EPOLL
    struct epoll_event real;
#elif HAVE_KQUEUE
    struct kevent real;
#elif HAVE_PX_POLL
    void *data;
    int events;
#endif
};
static void *rpe_data(struct real_poll_event *rpe);
static int rpe_events(struct real_poll_event *rpe);
static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout);
static int real_poll_update(struct real_poll *real, int fd, int types, void *data);

/// Safe close that skips fds 0-2 (stdin/stdout/stderr).
/// iOS guards these descriptors — closing them triggers EXC_GUARD and kills the app.
/// The iSH kernel operates on host fds that should never be 0/1/2, but race
/// conditions during fd reuse can occasionally produce them.
static inline void safe_close(int fd) {
    if (fd > 2)
        close(fd);
}

// lock order: fd, then poll

// The pipe a wait is woken through. On Windows a pipe is a pair of loopback
// TCP sockets, hundreds of microseconds to set up, and every poll(),
// select() and epoll_wait() took a new one: keep a few released ones.
// Nothing writes to a pipe once its poll gave it up (poll_wakeup checks
// notify_pipe under poll->lock), so draining it on release is enough.
#ifdef _WIN32
#define NOTIFY_POOL 16
static int notify_pool[NOTIFY_POOL][2];
static int notify_pooled;
static pthread_mutex_t notify_pool_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int notify_pipe_get(int p[2]) {
#ifdef _WIN32
    pthread_mutex_lock(&notify_pool_lock);
    if (notify_pooled > 0) {
        notify_pooled--;
        p[0] = notify_pool[notify_pooled][0];
        p[1] = notify_pool[notify_pooled][1];
        pthread_mutex_unlock(&notify_pool_lock);
        return 0;
    }
    pthread_mutex_unlock(&notify_pool_lock);
#endif
    if (pipe(p) < 0)
        return -1;
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    return 0;
}

static void notify_pipe_put(int p[2]) {
#ifdef _WIN32
    char buf[64];
    while (read(p[0], buf, sizeof(buf)) > 0)
        ;
    pthread_mutex_lock(&notify_pool_lock);
    if (notify_pooled < NOTIFY_POOL) {
        notify_pool[notify_pooled][0] = p[0];
        notify_pool[notify_pooled][1] = p[1];
        notify_pooled++;
        pthread_mutex_unlock(&notify_pool_lock);
        return;
    }
    pthread_mutex_unlock(&notify_pool_lock);
#endif
    safe_close(p[0]);
    safe_close(p[1]);
}

struct poll *poll_create() {
    struct poll *poll = malloc(sizeof(struct poll));
    if (poll == NULL)
        return ERR_PTR(_ENOMEM);
    int err = real_poll_init(&poll->real);
    if (err < 0)
        return ERR_PTR(errno_map());
    poll->owner = NULL;
    poll->waiters = 0;
    poll->notify_pipe[0] = -1;
    poll->notify_pipe[1] = -1;
    list_init(&poll->poll_fds);
    list_init(&poll->pollfd_freelist);
    lock_init(&poll->lock);
    return poll;
}

// The host descriptor the host poll can watch for fd, -1 if there is none.
// For an epoll fd it is its own host poll: readable when one of the host fds
// in there is ready. (The Windows one is no descriptor: a wait on a set in a
// set sees the host fds of the inner one when it looks again, once a second.)
static inline int poll_host_fd(struct fd *fd) {
    if (fd->ops->poll == realfs_poll)
        return fd->real_fd;
#if !HAVE_PX_POLL
    if (fd->ops == &epoll_ops)
        return fd->epollfd.poll->real.fd;
#endif
    return -1;
}

static inline bool poll_fd_is_real(struct poll_fd *pollfd) {
    return pollfd->fd->ops->poll == realfs_poll || poll_host_fd(pollfd->fd) != -1;
}

// does not do its own locking
// Match on the (struct fd, guest fd number) pair — see fd_no in fs/poll.h.
static struct poll_fd *poll_find_fd(struct poll *poll, struct fd *fd, int fd_no) {
    struct poll_fd *poll_fd, *tmp;
    list_for_each_entry_safe(&poll->poll_fds, poll_fd, tmp, fds) {
        if (poll_fd->fd == fd && poll_fd->fd_no == fd_no)
            return poll_fd;
    }
    return NULL;
}

// [T-ish-poll-spin-guard] Switches (see /proc/ish/poll_spin) and counters.
static _Atomic bool poll_guard_regfile = true;
static _Atomic bool poll_guard_hupedge = true;
static _Atomic bool poll_guard_deadline = true;
static _Atomic bool poll_guard_backoff = true;
static _Atomic uint64_t poll_stat_spurious;      // host wakeups that found nothing ready
static _Atomic uint64_t poll_stat_spins;         // waits that reached POLL_SPIN_GRACE
static _Atomic uint64_t poll_stat_backoffs;      // sleeps taken by the backoff
static _Atomic uint64_t poll_stat_deadline;      // waits ended by their deadline after spurious wakeups
static _Atomic uint64_t poll_stat_regfile_skips; // host registrations skipped for files/dirs

// Whether the host should watch this fd at all. A regular file or directory
// is always ready for reading and writing and never hangs up, so the guest
// check sees everything it can report without the host's help. kqueue,
// however, fires EVFILT_READ on a vnode whenever its offset is short of its
// size - NOTE_LOWAT (our "hangup only" marker) is ignored for vnodes - so a
// poll that wants only HUP/ERR on such an fd (events=0, as the Rust runtime
// probes fds 0-2 before main) would be woken for nothing, forever: `rg x <
// file`, or a log another process keeps appending to. Pipes, sockets and
// character devices keep their registration.
static bool poll_fd_wants_host(struct fd *fd) {
#if HAVE_PX_POLL
    // The Windows poll() reports a file or directory ready at once and never
    // wakes for one, so there is nothing to guard against, and the fstat
    // costs more than the poll itself.
    (void) fd;
    return true;
#endif
    if (!poll_guard_regfile)
        return true;
    struct stat st;
    if (fstat(fd->real_fd, &st) < 0)
        return true;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
        poll_stat_regfile_skips++;
        return false;
    }
    return true;
}

// Recompute the host (real) registration for `fd` in this poll as the UNION
// of the event types of every registration referring to it. Several guest
// registrations (different fd numbers, same description after dup) share one
// host registration, since the host backend is keyed by real_fd. Passing 0
// types deletes the host registration. poll->lock must be held.
static int poll_real_refresh(struct poll *poll, struct fd *fd) {
    int types = 0;
    struct poll_fd *pf, *first = NULL;
    list_for_each_entry(&poll->poll_fds, pf, fds) {
        if (pf->fd == fd) {
            if (first == NULL)
                first = pf;
            if (!pf->oneshot_fired)
                types |= pf->types;
        }
    }
    if (fd->ops == &epoll_ops)
        types = types & POLL_READ ? types & (POLL_READ | POLL_EDGETRIGGERED) : 0;   // all an epoll fd ever is
    else if (types != 0 && !poll_fd_wants_host(fd))
        types = 0;
    return real_poll_update(&poll->real, poll_host_fd(fd), types, first);
}

// See comment on pollfd_freelist for context
static void poll_fd_free(struct poll_fd *poll_fd) {
    struct poll *poll = poll_fd->poll;
    memset(poll_fd, 0xba, sizeof(*poll_fd));
    poll_fd->poll = NULL; // used to mark it as free
    list_add(&poll->pollfd_freelist, &poll_fd->fds);
}

bool poll_has_fd(struct poll *poll, struct fd *fd, int fd_no) {
    // [T-ish-poll-has-fd-lock] The member list belongs to poll->lock, as in
    // poll_del_fd/poll_mod_fd. Walked unlocked (epoll_ctl's EEXIST check), a
    // concurrent close() of another member - poll_cleanup_fd unlinks and frees
    // it under poll->lock - left this walk on freed memory (SIGSEGV at
    // sys_epoll_ctl+200, fault 0xbabababababababa / 0x0, Go netpollers).
    lock(&poll->lock);
    bool found = poll_find_fd(poll, fd, fd_no) != NULL;
    unlock(&poll->lock);
    return found;
}

int poll_add_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info) {
    int err;
    lock(&fd->poll_lock);
    lock(&poll->lock);

    struct poll_fd *poll_fd;
    if (!list_empty(&poll->pollfd_freelist)) {
        poll_fd = list_first_entry(&poll->pollfd_freelist, struct poll_fd, fds);
        list_remove(&poll_fd->fds);
    } else {
        poll_fd = malloc(sizeof(struct poll_fd));
        if (poll_fd == NULL) {
            err = _ENOMEM;
            goto out;
        }
    }
    poll_fd->fd = fd;
    poll_fd->fd_no = fd_no;
    poll_fd->poll = poll;
    poll_fd->types = types;
    poll_fd->info = info;
    poll_fd->triggered_types = 0;
    poll_fd->reported = 0;
    poll_fd->oneshot_fired = false;

    // Link first, then refresh the (shared) host registration to the union of
    // all registrations of this description in this poll.
    list_add(&fd->poll_fds, &poll_fd->polls);
    list_add(&poll->poll_fds, &poll_fd->fds);

    if (poll_fd_is_real(poll_fd)) {
        err = poll_real_refresh(poll, fd);
        if (err < 0) {
            list_remove(&poll_fd->polls);
            list_remove(&poll_fd->fds);
            poll_fd_free(poll_fd);
            err = errno_map();
            goto out;
        }
    }

    err = 0;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

int poll_del_fd(struct poll *poll, struct fd *fd, int fd_no) {
    int err;
    lock(&fd->poll_lock);
    lock(&poll->lock);
    struct poll_fd *poll_fd = poll_find_fd(poll, fd, fd_no);
    if (poll_fd == NULL) {
        err = _ENOENT;
        goto out;
    }

    bool is_real = poll_fd_is_real(poll_fd);
    list_remove(&poll_fd->polls);
    list_remove(&poll_fd->fds);
    poll_fd_free(poll_fd);

    // Refresh (or delete, if this was the last registration) the shared host
    // registration to the union of the remaining registrations.
    if (is_real) {
        err = poll_real_refresh(poll, fd);
        if (err < 0) {
            err = errno_map();
            goto out;
        }
    }

    err = 0;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

int poll_mod_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info) {
    int err;
    lock(&fd->poll_lock);
    lock(&poll->lock);
    struct poll_fd *poll_fd = poll_find_fd(poll, fd, fd_no);
    if (poll_fd == NULL) {
        err = _ENOENT;
        goto out;
    }

    poll_fd->types = types;
    poll_fd->info = info;
    poll_fd->triggered_types &= types;
    poll_fd->oneshot_fired = false; // EPOLL_CTL_MOD re-arms a fired oneshot

    if (poll_fd_is_real(poll_fd)) {
        err = poll_real_refresh(poll, fd);
        if (err < 0) {
            err = errno_map();
            goto out;
        }
    }

    err = 0;
out:
    unlock(&poll->lock);
    unlock(&fd->poll_lock);
    return err;
}

void poll_cleanup_fd(struct fd *fd) {
    lock(&fd->poll_lock);
    struct poll_fd *poll_fd, *tmp;
    list_for_each_entry_safe(&fd->poll_fds, poll_fd, tmp, polls) {
        lock(&poll_fd->poll->lock);
        if (poll_fd_is_real(poll_fd))
            real_poll_update(&poll_fd->poll->real, poll_host_fd(fd), 0, poll_fd);
        list_remove(&poll_fd->polls);
        list_remove(&poll_fd->fds);
        // [T-ish-poll-member-race] poll_fd_free() links it onto the poll's
        // freelist: that list belongs to poll->lock like every other one.
        // Freed after the unlock, two member fds closing at once (or a
        // concurrent poll_add_fd taking from the freelist) rewrote the same
        // list without a lock.
        struct poll *poll = poll_fd->poll;
        poll_fd_free(poll_fd);
        unlock(&poll->lock);
    }
    unlock(&fd->poll_lock);
}

void poll_refresh_real_fd(struct fd *fd) {
    lock(&fd->poll_lock);
    struct poll_fd *poll_fd;
    list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
        lock(&poll_fd->poll->lock);
        if (poll_fd_is_real(poll_fd))
            poll_real_refresh(poll_fd->poll, fd);
        unlock(&poll_fd->poll->lock);
    }
    unlock(&fd->poll_lock);
}

// Diagnostic: dump each member fd of a poll set with its current poll state.
void poll_dump_members(struct poll *poll) {
    lock(&poll->lock);
    struct poll_fd *poll_fd;
    list_for_each_entry(&poll->poll_fds, poll_fd, fds) {
        struct fd *fd = poll_fd->fd;
        int ready = (fd->ops && fd->ops->poll) ? fd->ops->poll(fd) : -1;
        fprintf(stderr, "  [epoll-member] fd_no=%d type=%#x want=%#x ready=%#x triggered=%#x real_fd=%d\n",
                poll_fd->fd_no, fd->type, poll_fd->types, ready,
                poll_fd->triggered_types, fd->real_fd);
    }
    unlock(&poll->lock);
}

void poll_wakeup(struct fd *fd, int events) {
    struct poll_fd *poll_fd;
    lock(&fd->poll_lock);
    list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
        struct poll *poll = poll_fd->poll;
        lock(&poll->lock);
        if (poll_fd->oneshot_fired) {
            unlock(&poll->lock);
            continue;
        }
        if (poll_fd->types & POLL_EDGETRIGGERED)
            poll_fd->triggered_types &= ~events;
        if (poll->notify_pipe[1] != -1)
            write(poll->notify_pipe[1], "", 1);
        unlock(&poll->lock);
        // oneshot?
        // An epoll set can be in other sets. fd->poll_lock keeps it alive:
        // it cannot be destroyed with poll_fd still in it.
        if (poll->owner != NULL)
            poll_wakeup(poll->owner, POLL_READ);
    }
    unlock(&fd->poll_lock);
}

// What a member of the set has to report now. poll->lock must be held.
static int poll_fd_ready(struct poll_fd *poll_fd) {
    if (poll_fd->oneshot_fired)
        return 0;
    struct fd *fd = poll_fd->fd;
    int types = fd->ops->poll ? fd->ops->poll(fd) : 0;
    types &= poll_fd->types | POLL_HUP | POLL_ERR;
    if (poll_fd->types & POLL_EDGETRIGGERED)
        types &= ~poll_fd->triggered_types;
    return types;
}

// Events from the host: new edges for the edge-triggered members.
static void poll_host_events(struct real_poll_event *e, int n) {
    for (int i = 0; i < n; i++) {
        struct poll_fd *poll_fd = rpe_data(&e[i]);
        if (poll_fd != NULL && poll_fd->poll != NULL && poll_fd->types & POLL_EDGETRIGGERED)
            poll_fd->triggered_types &= ~rpe_events(&e[i]);
    }
}

// Take the queued host events after a scan that reported edges. One of an fd
// in this report (poll_fd->reported) is part of it: the caller has not
// returned to read anything yet. Any other is a new edge.
static void poll_drop_reported(struct poll *poll) {
    struct real_poll_event e[16];
    struct timespec zero = {0};
    int n = real_poll_wait(&poll->real, e, sizeof(e) / sizeof(e[0]), &zero);
    for (int i = 0; i < n; i++) {
        struct poll_fd *poll_fd = rpe_data(&e[i]);
        if (poll_fd != NULL && poll_fd->poll != NULL && poll_fd->types & POLL_EDGETRIGGERED)
            poll_fd->triggered_types &= ~(rpe_events(&e[i]) & ~poll_fd->reported);
    }
    if (n > 0 && poll->waiters > 1)   // perhaps one of them was for another waiter
        write(poll->notify_pipe[1], "", 1);
    struct poll_fd *poll_fd;
    list_for_each_entry(&poll->poll_fds, poll_fd, fds)
        poll_fd->reported = 0;
}

// Lock order for a set in a set: the outer one's lock, then the inner one's.
bool poll_any_ready(struct poll *poll) {
    bool ready = false;
    lock(&poll->lock);
    for (int pass = 0; !ready; pass++) {
        struct poll_fd *poll_fd;
        list_for_each_entry(&poll->poll_fds, poll_fd, fds) {
            if (poll_fd_ready(poll_fd)) {
                ready = true;
                break;
            }
        }
        if (ready || pass == 1)
            break;
        // Take the host's events, which nobody else may do: edges are in
        // there, and events that are over keep the host poll readable, so
        // that the outer wait would not sleep.
        struct real_poll_event e[4];
        struct timespec zero = {0};
        int n = real_poll_wait(&poll->real, e, sizeof(e) / sizeof(e[0]), &zero);
        if (n <= 0)
            break;
        poll_host_events(e, n);
        if (poll->notify_pipe[1] != -1)   // one of them may have been for a waiter
            write(poll->notify_pipe[1], "", 1);
    }
    unlock(&poll->lock);
    return ready;
}

void poll_member_changed(struct poll *poll, struct fd *fd) {
    if (poll_host_fd(fd) == -1) {
        lock(&poll->lock);
        if (poll->notify_pipe[1] != -1)
            write(poll->notify_pipe[1], "", 1);
        unlock(&poll->lock);
    }
    if (poll->owner != NULL)
        poll_wakeup(poll->owner, POLL_READ);
}

int poll_depth(struct poll *poll, struct poll *target) {
    int depth = 0;
    lock(&poll->lock);
    struct poll_fd *poll_fd;
    list_for_each_entry(&poll->poll_fds, poll_fd, fds) {
        if (poll_fd->fd->ops != &epoll_ops)
            continue;
        struct poll *inner = poll_fd->fd->epollfd.poll;
        int d = inner == target ? -1 : poll_depth(inner, target);
        if (d < 0) {
            depth = -1;
            break;
        }
        if (d + 1 > depth)
            depth = d + 1;
    }
    unlock(&poll->lock);
    return depth;
}

// The queue of poll_wakeup_later(), with a reference to every fd in it. The lock
// is the innermost there is: nothing else is taken with it held.
static pthread_mutex_t wake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake_cond = PTHREAD_COND_INITIALIZER;
static struct fd *wake_queue;
static bool wake_thread_started;

static void *wake_thread(void *UNUSED(arg)) {
    pthread_mutex_lock(&wake_lock);
    for (;;) {
        while (wake_queue == NULL)
            pthread_cond_wait(&wake_cond, &wake_lock);
        struct fd *fd = wake_queue;
        wake_queue = fd->wake_next;
        int events = fd->wake_events;
        fd->wake_events = 0;
        pthread_mutex_unlock(&wake_lock);
        poll_wakeup(fd, events);
        fd_close(fd);
        pthread_mutex_lock(&wake_lock);
    }
    return NULL;
}

void poll_wakeup_later(struct fd *fd, int events) {
    pthread_mutex_lock(&wake_lock);
    if (!wake_thread_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, wake_thread, NULL) == 0) {
            pthread_detach(thread);
            wake_thread_started = true;
        }
    }
    bool queued = fd->wake_events != 0;
    if (!queued) {
        // One that is being closed has nobody left to wake
        unsigned refs = atomic_load(&fd->refcount);
        while (refs != 0 && !atomic_compare_exchange_weak(&fd->refcount, &refs, refs + 1))
            ;
        if (refs != 0) {
            fd->wake_next = wake_queue;
            wake_queue = fd;
            queued = true;
        }
    }
    if (queued) {
        fd->wake_events |= events;
        pthread_cond_signal(&wake_cond);
    }
    pthread_mutex_unlock(&wake_lock);
}

// [T-ish-poll-spin-guard] A wait that keeps waking without anything becoming
// ready must not turn into a host busy loop. The host poll can report an
// fd as ready while the guest fd's own poll() reports nothing the caller
// asked for (a level-triggered EOF/HUP on a pipe or socket is the usual
// shape), so every pass returns from kevent at once, re-scans, finds nothing
// and waits again — all inside ONE guest syscall. The thread then burns 100%
// of a core on the host side, and the background CPU governor cannot brake
// it: its throttle hook only runs between guest blocks, which this thread
// never reaches. Field case 2026-10-07/08: a ripgrep thread sat in ppoll at
// ~100% CPU with its syscall count frozen for minutes, the governor reached
// RED with 3% duty and no effect, and iOS killed the app for exceeding its
// background CPU budget ~50s after it went to the background.
//
// After POLL_SPIN_GRACE wakeups in a row that produced nothing, each further
// pass sleeps first (1ms, then 10ms, then 50ms). A wait that genuinely becomes
// ready breaks out on the next scan, so the cost is at most one sleep of
// latency, and only for a wait that was already spinning. Signals are still
// checked on every pass. The first stretch of a spin is logged once with
// what the host reported, so the misbehaving fd type can be found.
#define POLL_SPIN_GRACE 64
#define POLL_SPIN_LOG_AT 256

static void poll_spin_backoff(unsigned spurious) {
    if (!poll_guard_backoff)
        return;
    poll_stat_backoffs++;
    long ns = spurious < 256 ? 1000000L : (spurious < 2048 ? 10000000L : 50000000L);
    struct timespec ts = {.tv_sec = 0, .tv_nsec = ns};
    nanosleep(&ts, NULL);
}

// Called with poll_->lock held.
static void poll_spin_report(struct poll *poll_, unsigned spurious,
                             struct real_poll_event *last, int last_n) {
    char comm[17];
    memcpy(comm, current->comm, 16);
    comm[16] = '\0';
    printk("POLL-SPIN: pid=%d (%s) %u wakeups in a row with nothing ready; %s\n",
           current->pid, comm, spurious,
           poll_guard_backoff ? "backing off" : "backoff DISABLED, spinning");
    for (int i = 0; i < last_n; i++) {
        struct poll_fd *pfd = rpe_data(&last[i]);
        if (pfd == NULL) {
            printk("POLL-SPIN:   host event %#x on the notify pipe\n", rpe_events(&last[i]));
            continue;
        }
        // A registration removed since the event was queued sits on the
        // freelist with a stale fd pointer (see struct poll): do not touch it.
        if (pfd->poll == NULL) {
            printk("POLL-SPIN:   host event %#x on a removed registration\n", rpe_events(&last[i]));
            continue;
        }
        int ready = (pfd->fd != NULL && pfd->fd->ops->poll) ? pfd->fd->ops->poll(pfd->fd) : -1;
        printk("POLL-SPIN:   host event %#x on guest fd %d: wants %#x, fd poll says %#x, edge-fired %#x, oneshot %d\n",
               rpe_events(&last[i]), pfd->fd_no, pfd->types, ready,
               pfd->triggered_types, pfd->oneshot_fired);
    }
    struct poll_fd *pfd;
    int listed = 0;
    list_for_each_entry(&poll_->poll_fds, pfd, fds) {
        if (++listed > 8) break;
        int ready = (pfd->fd != NULL && pfd->fd->ops->poll) ? pfd->fd->ops->poll(pfd->fd) : -1;
        printk("POLL-SPIN:   registered guest fd %d: wants %#x, fd poll says %#x\n",
               pfd->fd_no, pfd->types, ready);
    }
}

int poll_wait(struct poll *poll_, poll_callback_t callback, void *context, struct timespec *timeout) {
    lock(&poll_->lock);

    // acquire the pipe
    if (poll_->waiters++ == 0) {
        assert(poll_->notify_pipe[0] == -1 && poll_->notify_pipe[1] == -1);
        if (notify_pipe_get(poll_->notify_pipe) < 0) {
            poll_->waiters--;
            poll_->notify_pipe[0] = poll_->notify_pipe[1] = -1;
            unlock(&poll_->lock);
            return errno_map();
        }
        real_poll_update(&poll_->real, poll_->notify_pipe[0], POLL_READ, NULL);
    }

    // TODO this is pretty broken with regards to timeouts
    int res = 0;
    // [T-ish-poll-spin-guard] Consecutive host wakeups that left nothing ready.
    unsigned spurious = 0;
    // A finite wait ends when its time is up. The loop below only treats a
    // host wait that returned NO events as a timeout, so a host that keeps
    // reporting something the guest check then rejects never let a finite
    // wait end - with timeout 0 not even after the first pass.
    // A zero timeout needs no clock: it is over at the first spurious
    // wakeup. Reading the clock is not free everywhere (QueryPerformanceCounter
    // traps to the hypervisor in some VMs: ~3.5 us, more than the poll).
    bool zero_timeout = timeout != NULL && timeout->tv_sec == 0 && timeout->tv_nsec == 0;
    uint64_t deadline_ns = 0;
    if (timeout != NULL && !zero_timeout) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        deadline_ns = (uint64_t) now.tv_sec * 1000000000ULL + now.tv_nsec
            + (uint64_t) timeout->tv_sec * 1000000000ULL + timeout->tv_nsec;
    }
    bool woke = false;
    struct real_poll_event last_events[4];
    int last_n = 0;
    while (true) {
        // check if any fds are ready
        struct poll_fd *poll_fd, *tmp;
        bool edges = false;
        list_for_each_entry_safe(&poll_->poll_fds, poll_fd, tmp, fds) {
            struct fd *fd = poll_fd->fd;
            int poll_types = poll_fd_ready(poll_fd);
            if (poll_types) {
                // No room for it: it stays pending for the next wait. Marked as
                // fired all the same, an edge or a oneshot was lost when more
                // fds were ready than maxevents.
                if (callback(context, poll_types, poll_fd->info) != 1)
                    continue;
                res++;
                if (!woke && poll_fd->types & POLL_EDGETRIGGERED && poll_fd_is_real(poll_fd)) {
                    poll_fd->reported = poll_types;
                    edges = true;
                }

                // The real poll does not actually get the FDs set as oneshot.
                // But this loop is done while holding the lock, so only one
                // thread can get each oneshot event. This doesn't solve the
                // thundering herd problem at all, but at least the semantics
                // are right. I'll just leave that as a TODO.
                if (poll_fd->types & POLL_ONESHOT) {
                    // Disable in place; do NOT unlink. We hold only
                    // poll->lock here, but poll_fd->polls is walked by
                    // poll_wakeup under fd->poll_lock — unlinking/freeing
                    // raced it and crashed the tty input thread (SIGSEGV in
                    // poll_wakeup when bun registers stdin with
                    // EPOLLONESHOT). Linux semantics also keep a fired
                    // oneshot registered, disabled until EPOLL_CTL_MOD.
                    poll_fd->oneshot_fired = true;
                    if (poll_fd_is_real(poll_fd)) {
                        // Refresh the shared host registration to the union
                        // of the still-armed registrations.
                        poll_real_refresh(poll_, fd);
                    }
                }

                if (poll_fd->types & POLL_EDGETRIGGERED) {
                    poll_fd->triggered_types |= poll_types;
                }
            }
        }
        // The host has the same edges queued, unless it just gave them: they
        // are reported now, and would be once more by the next wait.
        if (edges)
            poll_drop_reported(poll_);
        if (res > 0)
            break;

        bool signal_pending = false;
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            signal_pending = !!(current->pending & ~current->blocked);
            unlock(&current->sighand->lock);
        }
        if (signal_pending) {
            res = _EINTR;
            break;
        }

        // [T-ish-poll-spin-guard] The last wakeup produced nothing ready.
        if (woke) {
            woke = false;
            poll_stat_spurious++;
            if (++spurious == POLL_SPIN_GRACE)
                poll_stat_spins++;
            if (spurious == POLL_SPIN_LOG_AT)
                poll_spin_report(poll_, spurious, last_events, last_n);
            if (zero_timeout && poll_guard_deadline) {
                poll_stat_deadline++;
                break; // res is 0: timed out
            }
            if (timeout != NULL && poll_guard_deadline) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                if ((uint64_t) now.tv_sec * 1000000000ULL + now.tv_nsec >= deadline_ns) {
                    poll_stat_deadline++;
                    break; // res is 0: timed out
                }
            }
        }

        // wait for a ready notification
        // [T-ish-sockrestart-set-change] Count the sockets this wait began and
        // end exactly that many afterwards. Ending "every socket in the set"
        // again went wrong when another thread changed the epoll set during
        // the wait (tokio does, in codex): the count never got back to 0, the
        // task stayed on sockrestart's listen_tasks after it was freed, and
        // the next poll anywhere wrote through the dangling link (Linux host,
        // SIGSEGV in sockrestart_begin_listen_wait).
        int listen_waits = 0;
        list_for_each_entry(&poll_->poll_fds, poll_fd, fds) {
            if (sockrestart_begin_listen_wait(poll_fd->fd))
                listen_waits++;
        }
        unlock(&poll_->lock);
        if (spurious >= POLL_SPIN_GRACE)
            poll_spin_backoff(spurious);
        int err;
        int saved_errno;
        struct real_poll_event e[4];
        // Use a bounded timeout to avoid indefinite blocks. Guest signal
        // delivery via SIGUSR1 wakes kevent, but if the signal arrives
        // between our pending check and kevent entry, we'd block forever.
        // A 5-second cap ensures we re-check signals periodically.
        // Cap all waits to 1 second to avoid macOS condvar issues.
        // pthread_cond_timedwait_relative_np can block forever under
        // thread contention. Short caps ensure we re-check periodically.
        struct timespec bounded_timeout = {.tv_sec = 1, .tv_nsec = 0};
        struct timespec *wait_timeout;
        if (timeout == NULL) {
            wait_timeout = &bounded_timeout;
        } else if (timeout->tv_sec >= 1) {
            wait_timeout = &bounded_timeout; // Cap long timeouts
        } else {
            wait_timeout = timeout; // Short/zero timeouts pass through
        }
        current->blocking = true;
        do {
            err = real_poll_wait(&poll_->real, e, sizeof(e)/sizeof(e[0]), wait_timeout);
            saved_errno = errno;  // save immediately before anything clobbers it
        } while (saved_errno == EINTR && sockrestart_should_restart_listen_wait());
        current->blocking = false;
        // [T-ish-leaked-thread-poll] If do_exit_group's safety valve leaked
        // this thread while it slept, its group is torn down (NULL, or freed
        // memory): every branch below dereferences current->group, and the
        // idle check does so holding pids_lock. A fault there parks the thread
        // in jit_crash_handler with pids_lock held and no fork ever completes
        // again (2026-10-14, gh's netpoller in epoll_pwait). Leave now; the
        // post-syscall guard ends the thread.
        if (task_orphaned(current)) {
            lock(&poll_->lock);
            sockrestart_end_listen_waits(listen_waits);
            res = _EINTR;
            break;
        }
        // Only update last_unblocked_ns when actual events were received.
        // Timeout returns (err==0) don't count as real progress — the poll_wait
        // loop is just cycling. This prevents the deadlock detector from being
        // fooled by idle poll_wait loops during exit cleanup.
        if (err > 0) {
            uint64_t now = coarse_now_ns();
            current->last_unblocked_ns = now;
            atomic_store_explicit(&current->group->last_progress_ns, now,
                                  memory_order_relaxed);
        }
        // If we timed out from our bounded timeout, loop back to re-check
        // fd readiness and signal pending.
        if (err == 0 && wait_timeout == &bounded_timeout) {
            spurious = 0;
            lock(&poll_->lock);
            sockrestart_end_listen_waits(listen_waits);
            // Check for group exit so blocking threads unblock promptly
            if (current->group->doing_group_exit) {
                res = _EINTR;
                break;
            }
            // Safety valve: if no thread in this process group has
            // done real work for >60s and there are no live child
            // processes, force exit. Catches V8/libuv exit cleanup
            // hangs where the event loop spins idle forever.
            //
            // Exceptions:
            //   - pid 1 (init): legitimately idles, killing halts the system
            //   - processes with a controlling TTY: interactive shells idle
            //     waiting for user input and must not be killed
            //   - a wait on a listening socket: a server idles until a
            //     client comes (adb's server, `python3 -m http.server`).
            //     Ending it left a port nobody answers, and every later
            //     client hung on it (MinisApp FIX-261212-19).
            bool serving = false;
            list_for_each_entry(&poll_->poll_fds, poll_fd, fds) {
                if (sockrestart_is_listening(poll_fd->fd)) {
                    serving = true;
                    break;
                }
            }
            if (!serving && current->pid != 1 && current->group->tty == NULL) {
                // the clock the progress marks are taken with
                uint64_t now_ns = coarse_now_ns();
                uint64_t last = atomic_load_explicit(
                    &current->group->last_progress_ns, memory_order_relaxed);
                int64_t idle_s = (int64_t)(now_ns - last) / 1000000000LL;
                if (idle_s >= 60) {
                    bool has_live_children = false;
                    int thread_count = 0;
                    lock(&pids_lock);
                    lock(&current->group->lock);
                    struct task *t_iter;
                    list_for_each_entry(&current->group->threads, t_iter, group_links) {
                        thread_count++;
                        struct task *child;
                        list_for_each_entry(&t_iter->children, child, siblings) {
                            if (child->group != current->group && !child->zombie)
                                has_live_children = true;
                        }
                    }
                    unlock(&current->group->lock);
                    unlock(&pids_lock);
                    if (!has_live_children) {
                        if (ish_exec_trace())
                            printk("SAFETY-VALVE[poll]: pid=%d idle %llds, %d threads → exit_group\n",
                                   current->pid, (long long)idle_s, thread_count);
                        // Not from here: poll->lock is held, and the exit
                        // closes this set's member fds, whose cleanup takes
                        // poll->lock - the thread waited on itself forever,
                        // its fds (a listening port) never closed. The
                        // syscall return does it (kernel/calls.c).
                        current->idle_exit = true;
                        res = _EINTR;
                        break;
                    }
                }
            }
            if (timeout != NULL) {
                // Timed wait: subtract elapsed time
                timeout->tv_sec -= 1;
                if (timeout->tv_sec < 0) {
                    // Original timeout expired
                    break;
                }
            }
            continue;
        }
        lock(&poll_->lock);
        sockrestart_end_listen_waits(listen_waits);

        if (err < 0) {
            errno = saved_errno;
            res = errno_map();
            break;
        }
        if (err == 0) {
            // timed out and still nobody is ready
            break;
        }

        // dead with any edge-triggered notifications
        poll_host_events(e, err);

        woke = true;
        last_n = err < 4 ? err : 4;
        memcpy(last_events, e, sizeof(e[0]) * last_n);

        char fuck;
        if (read(poll_->notify_pipe[0], &fuck, 1) < 0 && errno != EAGAIN) {
            res = errno_map();
            break;
        }
    }

    // release the pipe
    if (--poll_->waiters == 0) {
        real_poll_update(&poll_->real, poll_->notify_pipe[0], 0, NULL);
        notify_pipe_put(poll_->notify_pipe);
        poll_->notify_pipe[0] = -1;
        poll_->notify_pipe[1] = -1;
    }

    unlock(&poll_->lock);
    return res;
}

void poll_spin_describe(char *out, size_t size) {
    snprintf(out, size,
             "regfile %d\n"
             "hupedge %d\n"
             "deadline %d\n"
             "backoff %d\n"
             "spurious_wakeups %llu\n"
             "spinning_waits %llu\n"
             "backoff_sleeps %llu\n"
             "deadline_returns %llu\n"
             "regfile_skips %llu\n",
             (int) poll_guard_regfile, (int) poll_guard_hupedge, (int) poll_guard_deadline, (int) poll_guard_backoff,
             (unsigned long long) poll_stat_spurious, (unsigned long long) poll_stat_spins,
             (unsigned long long) poll_stat_backoffs, (unsigned long long) poll_stat_deadline,
             (unsigned long long) poll_stat_regfile_skips);
}

int poll_spin_control(const char *cmd, size_t len) {
    char buf[64];
    if (len >= sizeof(buf))
        return -1;
    memcpy(buf, cmd, len);
    buf[len] = '\0';
    char name[16];
    int value;
    if (sscanf(buf, " %15[a-z] = %d", name, &value) != 2 &&
            sscanf(buf, " %15[a-z] %d", name, &value) != 2)
        return -1;
    if (value != 0 && value != 1)
        return -1;
    if (strcmp(name, "regfile") == 0)
        poll_guard_regfile = value;
    else if (strcmp(name, "hupedge") == 0)
        poll_guard_hupedge = value;
    else if (strcmp(name, "deadline") == 0)
        poll_guard_deadline = value;
    else if (strcmp(name, "backoff") == 0)
        poll_guard_backoff = value;
    else
        return -1;
    printk("POLL-SPIN: guard %s set to %d\n", name, value);
    return 0;
}

void poll_destroy(struct poll *poll) {
    // [T-ish-poll-member-race] A member fd's last close can run at the same
    // time: poll_cleanup_fd() holds fd->poll_lock, takes poll->lock, unlinks
    // its poll_fd and moves it to the freelist. Walking the members without
    // poll->lock raced it - both sides unlinked the same poll_fd (one of them
    // through the 0xba fill) and it was freed twice, once per list, which is
    // host heap corruption. Hold poll->lock; the usual order is fd->poll_lock
    // first, so take each member's with trylock and back off on contention.
    // A poll_fd still on poll_fds under poll->lock means its fd has not
    // finished poll_cleanup_fd(), so poll_fd->fd is still alive here.
    struct poll_fd *poll_fd;
    struct poll_fd *tmp;
    for (;;) {
        lock(&poll->lock);
        if (list_empty(&poll->poll_fds))
            break;
        poll_fd = list_first_entry(&poll->poll_fds, struct poll_fd, fds);
        struct fd *fd = poll_fd->fd;
        if (trylock(&fd->poll_lock) != 0) {
            unlock(&poll->lock);
            sched_yield();
            continue;
        }
        list_remove(&poll_fd->polls);
        list_remove(&poll_fd->fds);
        unlock(&fd->poll_lock);
        unlock(&poll->lock);
        free(poll_fd);
    }

    list_for_each_entry_safe(&poll->pollfd_freelist, poll_fd, tmp, fds) {
        list_remove(&poll_fd->fds);
        free(poll_fd);
    }
    unlock(&poll->lock);

    real_poll_close(&poll->real);
    free(poll);
}

// Platform-specific real_poll implementations

#if HAVE_EPOLL

static int real_poll_init(struct real_poll *real) {
    real->fd = epoll_create1(0);
    if (real->fd < 0)
        return -1;
    return 0;
}

static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout) {
    int timeout_millis = -1;
    if (timeout != NULL)
        timeout_millis = timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000;
    return epoll_wait(real->fd, (struct epoll_event *) events, max, timeout_millis);
}

static int real_poll_update(struct real_poll *real, int fd, int types, void *data) {
    types &= ~EPOLLONESHOT;
    if (types == 0) {
        // Nothing to take out is not a failure: a regular file or directory
        // is never put in (poll_fd_wants_host), and kqueue's delete of such
        // an fd succeeds. Failing here made poll_add_fd drop the fd from the
        // poll altogether, so on a Linux host poll() never reported a file
        // readable: busybox `read x < file` (it polls first) waited for ever,
        // and an autoconf configure stopped at its first one.
        int err = epoll_ctl(real->fd, EPOLL_CTL_DEL, fd, NULL);
        // (EPERM is what epoll says of a file it cannot watch at all.)
        if (err < 0 && (errno == ENOENT || errno == EPERM))
            err = 0;
        return err;
    }
    struct epoll_event epevent = {.events = types, .data.ptr = data};
    int err = epoll_ctl(real->fd, EPOLL_CTL_MOD, fd, &epevent);
    if (err < 0 && errno == ENOENT)
        err = epoll_ctl(real->fd, EPOLL_CTL_ADD, fd, &epevent);
    return err;
}

static void *rpe_data(struct real_poll_event *rpe) {
    return rpe->real.data.ptr;
}
static int rpe_events(struct real_poll_event *rpe) {
    return rpe->real.events;
}

#elif HAVE_KQUEUE

static int real_poll_init(struct real_poll *real) {
    real->fd = kqueue();
    if (real->fd < 0)
        return -1;
    return 0;
}

static int real_poll_update(struct real_poll *real, int fd, int types, void *data) {
    struct kevent e[3] = {
        {.filter = EVFILT_READ, .flags = types & (POLL_READ | POLL_HUP) ? EV_ADD : EV_DELETE},
        {.filter = EVFILT_WRITE, .flags = types & POLL_WRITE ? EV_ADD : EV_DELETE},
        {.filter = EVFILT_EXCEPT, .flags = types & POLL_ERR ? EV_ADD : EV_DELETE},
    };
    if (!(types & POLL_READ) && types & POLL_HUP) {
        // Set the low water mark really high so we'll only get woken up on a hangup
        e[0].fflags = NOTE_LOWAT;
        e[0].data = INT_MAX;
        // [T-ish-poll-spin-guard] xnu clamps the low water mark of a pipe to
        // its buffer size, so a FULL pipe fires EVFILT_READ anyway, level-
        // triggered, while the guest check (rightly) reports no hangup. A
        // reader that probes before reading - the Rust runtime polls fds 0-2
        // with events=0 before main() - then waits forever on a pipe its
        // upstream filled first, and the upstream stays blocked on that full
        // pipe: `head -n 7604 big.py | rg ...` hung at 100% CPU in the field.
        // Edge-triggered, the full buffer wakes the wait once; a real hangup
        // is still caught by the guest-side scan, which runs before every
        // wait, so nothing is missed.
        if (poll_guard_hupedge)
            e[0].flags |= EV_CLEAR;
    }
    for (int i = 0; i < 3; i++) {
        e[i].ident = fd;
        e[i].udata = data;
        e[i].flags |= EV_RECEIPT;
        if (types & POLL_EDGETRIGGERED)
            e[i].flags |= EV_CLEAR;
    }

    return kevent(real->fd, e, 3, e, 3, NULL);
}

static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout) {
    return kevent(real->fd, NULL, 0, (struct kevent *) events, max, timeout);
}

static void *rpe_data(struct real_poll_event *rpe) {
    return rpe->real.udata;
}
static int rpe_events(struct real_poll_event *rpe) {
    if (rpe->real.filter == EVFILT_READ) {
        int events = 0;
        if (rpe->real.data > 0)
            events |= POLL_READ;
        if (rpe->real.flags & EV_EOF)
            events |= POLL_HUP;
        return events;
    }
    if (rpe->real.filter == EVFILT_WRITE) return POLL_WRITE;
    if (rpe->real.filter == EVFILT_EXCEPT) return POLL_ERR;
    return 0;
}

#elif HAVE_PX_POLL

// No epoll or kqueue: keep the interest set here and hand it to poll() (the
// px layer's, which waits on sockets, pipes and stdin alike) on every wait.
// poll() is level-triggered; edge-triggered registrations are emulated here.
// [T-ish-px-poll-edge] Reported as is, a socket that stays writable (the
// common case: tokio registers every socket EPOLLET for read and write)
// woke every wait at once, and since a host event re-arms the guest-side
// edge (poll_wait), the guest saw the same event again on every
// epoll_wait: codex spun two threads at 100% CPU and never got anywhere.
// So a bit is reported once and left out of the wait while it stays set,
// and armed again when a check finds it clear. Linux also fires again when
// more data arrives on an fd still readable, and a reader that got EAGAIN
// just before new data came would otherwise wait forever (codex's code-mode
// runtime did): a bit left out is armed again after PX_EDGE_SLICE_MS even if
// still set. So a missed edge costs at most that long, and an fd nobody
// reads wakes a waiter at most that often instead of on every wait.
struct real_poll_set {
    pthread_mutex_t lock;
    struct real_poll_entry {
        int fd;
        int types;
        void *data;
        bool edge;
        int fired; // edge: bits reported and not yet seen clear
        long long fired_ms; // when fired last grew
    } *entries;
    int count, capacity;
    int start; // round-robin start, so one busy fd cannot starve the rest
};

#define PX_EDGE_SLICE_MS 50

static long long px_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int real_poll_init(struct real_poll *real) {
    real->fd = -1;
    real->set = calloc(1, sizeof(*real->set));
    if (real->set == NULL)
        return -1;
    pthread_mutex_init(&real->set->lock, NULL);
    return 0;
}

static int real_poll_update(struct real_poll *real, int fd, int types, void *data) {
    struct real_poll_set *set = real->set;
    bool edge = (types & POLL_EDGETRIGGERED) != 0;
    types &= POLL_READ | POLL_PRI | POLL_WRITE | POLL_ERR | POLL_HUP;
    pthread_mutex_lock(&set->lock);
    int i;
    for (i = 0; i < set->count; i++)
        if (set->entries[i].fd == fd)
            break;
    if (types == 0) {
        if (i < set->count)
            set->entries[i] = set->entries[--set->count];
    } else {
        if (i == set->count) {
            if (set->count == set->capacity) {
                set->capacity = set->capacity ? set->capacity * 2 : 8;
                set->entries = realloc(set->entries, set->capacity * sizeof(*set->entries));
            }
            set->count++;
        }
        // a new or changed registration is armed again, as EPOLL_CTL_MOD is
        set->entries[i] = (struct real_poll_entry) {fd, types, data, edge, 0, 0};
    }
    pthread_mutex_unlock(&set->lock);
    return 0;
}

static int real_poll_wait(struct real_poll *real, struct real_poll_event *events, int max, struct timespec *timeout) {
    struct real_poll_set *set = real->set;
    int millis = -1;
    if (timeout != NULL)
        millis = timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    struct pollfd *pfds = NULL;
    void **datas = NULL;
    int *idx = NULL;
    int res;
    while (true) {
        pthread_mutex_lock(&set->lock);
        int n = set->count;
        pfds = realloc(pfds, (n ? n : 1) * sizeof(*pfds));
        datas = realloc(datas, (n ? n : 1) * sizeof(*datas));
        idx = realloc(idx, (n ? n : 1) * sizeof(*idx));
        bool any_fired = false;
        for (int i = 0; i < n; i++) {
            pfds[i] = (struct pollfd) {.fd = set->entries[i].fd, .events = set->entries[i].types};
            datas[i] = set->entries[i].data;
            idx[i] = i;
            any_fired |= set->entries[i].edge && set->entries[i].fired != 0;
        }
        int start = n ? set->start++ % n : 0;
        pthread_mutex_unlock(&set->lock);

        // Where a bit is held back, look at the state first: what has gone
        // clear is armed again, and what is still set stays out of the wait.
        int m = n;
        if (any_fired) {
            if (poll(pfds, n, 0) < 0) {
                res = -1;
                break;
            }
            m = 0;
            long long now = px_now_ms();
            pthread_mutex_lock(&set->lock);
            for (int i = 0; i < n; i++) {
                struct real_poll_entry *ent = i < set->count && set->entries[i].fd == pfds[i].fd ?
                    &set->entries[i] : NULL;
                short events = pfds[i].events;
                if (ent != NULL && ent->edge) {
                    ent->fired &= pfds[i].revents;
                    if (now - ent->fired_ms >= PX_EDGE_SLICE_MS)
                        ent->fired = 0;
                    events &= ~ent->fired;
                    // poll() always reports HUP and ERR: leave an fd whose
                    // only news is a hangup already reported out entirely
                    if (events == 0 || (ent->fired & (POLL_HUP | POLL_ERR)))
                        continue;
                }
                pfds[m] = (struct pollfd) {.fd = pfds[i].fd, .events = events};
                datas[m] = datas[i];
                idx[m] = i;
                m++;
            }
            pthread_mutex_unlock(&set->lock);
            if (m > 0)
                start %= m;
        }

        int wait = millis;
        if (any_fired && (wait < 0 || wait > PX_EDGE_SLICE_MS))
            wait = PX_EDGE_SLICE_MS;
        res = poll(pfds, m, wait);
        if (res < 0)
            break;
        if (res > 0) {
            int out = 0;
            long long now = px_now_ms();
            pthread_mutex_lock(&set->lock);
            for (int j = 0; j < m && out < max; j++) {
                int i = (start + j) % m;
                short revents = pfds[i].revents;
                if (revents == 0)
                    continue;
                int k = idx[i];
                if (k < set->count && set->entries[k].fd == pfds[i].fd && set->entries[k].edge) {
                    revents &= ~set->entries[k].fired;
                    if (revents == 0)
                        continue;
                    set->entries[k].fired |= revents;
                    set->entries[k].fired_ms = now;
                }
                events[out].data = datas[i];
                events[out].events = revents;
                out++;
            }
            pthread_mutex_unlock(&set->lock);
            res = out;
            if (res > 0)
                break;
        }
        if (millis >= 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long elapsed = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (elapsed >= millis) {
                res = 0;
                break;
            }
            millis -= elapsed;
            t0 = now;
        }
        if (!any_fired && res == 0)
            break; // a plain wait that timed out
    }
    free(pfds);
    free(datas);
    free(idx);
    return res;
}

static void *rpe_data(struct real_poll_event *rpe) {
    return rpe->data;
}
static int rpe_events(struct real_poll_event *rpe) {
    return rpe->events;
}

#endif

static void real_poll_close(struct real_poll *real) {
#if HAVE_PX_POLL
    free(real->set->entries);
    pthread_mutex_destroy(&real->set->lock);
    free(real->set);
#else
    safe_close(real->fd);
#endif
}

