#ifndef FS_POLL_H
#define FS_POLL_H
#include "kernel/fs.h"

struct real_poll {
    int fd;
#ifdef PLATFORM_WINDOWS
    struct real_poll_set *set;
#endif
};

struct poll {
    struct list poll_fds;
    struct real_poll real;
    int notify_pipe[2];
    int waiters; // if nonzero, notify_pipe exists
    struct fd *owner; // the epoll fd this is the set of, NULL for a poll() or select()

    // This is used to solve the race/UaF described here: https://lwn.net/Articles/520012/
    // thread 1: calls poll_wait, real_poll_wait returns an event with a pointer to a poll_fd
    // thread 2: calls poll_del_fd which frees the same poll_fd
    //
    // This can't be solved by adding locks because thread 1 could get
    // suspended after real_poll_wait returns but before it has a chance to
    // lock anything.
    //
    // An attempt was made to solve this with a Linux kernel patch, which
    // almost went in 3.7 but was backed out after discussion at
    // https://lkml.org/lkml/2012/10/16/302, and anyway wouldn't have solved
    // the problem on Darwin. My solution is to just not free poll_fds, and
    // instead move them to a freelist where they can be reused.
    struct list pollfd_freelist;

    lock_t lock;
};

struct poll_fd {
    // locked by containing struct poll
    struct fd *fd;
    // Guest fd number this registration was made with. Linux keys epoll
    // registrations on the (fd number, open file description) PAIR: two
    // different fd numbers referring to the same description (dup) may both
    // be registered in one epoll set. Matching on struct fd alone returned
    // a false EEXIST for that case (observed with bun, which dups stdout
    // and stderr — sharing one description after the shell's dup2(1,2) —
    // and registers both dups in its event loop).
    int fd_no;
    struct list fds;
    int types;
    union poll_fd_info {
        void *ptr;
        int fd;
        uint64_t num;
    } info;
    // Used to implement edge-triggered notifications. When an event is
    // returned its bits are set here, and those bits are ignored on the next
    // call to poll_wait. The bits are cleared by poll_wakeup.
    int triggered_types;
    int reported;   // the edges in the report being made, see poll_drop_reported()
    // A fired POLL_ONESHOT registration is DISABLED in place (Linux keeps
    // the registration and re-arms it on EPOLL_CTL_MOD), never unlinked from
    // inside poll_wait: unlinking there holds only poll->lock while
    // poll_wakeup walks fd->poll_fds under fd->poll_lock, so the tty input
    // thread would race the free and crash. Written under poll->lock.
    bool oneshot_fired;

    // locked by containing struct fd
    struct poll *poll;
    struct list polls;
};

// these are defined in system headers somewhere (which must not come later)
#include <signal.h>
#undef POLL_IN
#undef POLL_OUT
#undef POLL_MSG
#undef POLL_ERR
#undef POLL_PRI
#undef POLL_HUP
#undef POLL_RDHUP

#define POLL_READ 1
#define POLL_PRI 2
#define POLL_WRITE 4
#define POLL_ERR 8
#define POLL_HUP 16
#define POLL_NVAL 32
#define POLL_RDHUP 0x2000
#define POLL_ONESHOT (1 << 30)
#define POLL_EDGETRIGGERED (1ul << 31)
struct poll_event {
    struct fd *fd;
    int types;
};
struct poll *poll_create(void);
// Registrations are keyed on the (guest fd number, struct fd) pair to match
// Linux epoll semantics; fd_no is the guest fd number the caller used.
bool poll_has_fd(struct poll *poll, struct fd *fd, int fd_no);
int poll_add_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info);
int poll_mod_fd(struct poll *poll, struct fd *fd, int fd_no, int types, union poll_fd_info info);
int poll_del_fd(struct poll *poll, struct fd *fd, int fd_no);
// Indicates that the specified events have been triggered. Each call will
// generate a new edge-triggered notification.
// please do not call this while holding any locks you would acquire in your poll operation
void poll_wakeup(struct fd *fd, int events);
// The same, from a thread that holds no locks. For callers that may hold any
// lock, e.g. whoever sends a signal: the tty does that with its lock held, which
// tty_poll takes under poll->lock. `fd` may be on its way out (refcount 0) as
// long as it is not freed during the call.
void poll_wakeup_later(struct fd *fd, int events);
// Waits for events on the fds in this poll, and calls the callback for each one found.
// Returns the number of times the callback returned 1, or negative for error.
typedef int (*poll_callback_t)(void *context, int types, union poll_fd_info info);
int poll_wait(struct poll *poll, poll_callback_t callback, void *context, struct timespec *timeout);
// Epoll sets in epoll sets (or in a poll()): is anything in there ready?
// Nothing is taken from the set: the next wait on it still gets it all.
bool poll_any_ready(struct poll *poll);
// fd was added to the set or its events changed: whoever waits looks again.
void poll_member_changed(struct poll *poll, struct fd *fd);
// How many levels of sets there are below this one, -1 if target is one of them.
int poll_depth(struct poll *poll, struct poll *target);
extern struct fd_ops epoll_ops;

// does not lock the poll because lock ordering, you must ensure no other
// thread will add or remove fds from this poll
void poll_destroy(struct poll *poll);

// for fd_close
void poll_cleanup_fd(struct fd *fd);

// fd->real_fd now refers to a different host file (fs/xnet.c puts a socket in
// place of another with dup2()), which has none of the old one's host poll
// registrations: register it again in every poll the fd is in. Follow with
// poll_wakeup().
void poll_refresh_real_fd(struct fd *fd);

// [T-ish-poll-spin-guard] /proc/ish/poll_spin: counters of host wakeups that
// found nothing ready, plus switches for the four guards (regfile, hupedge, deadline,
// backoff) so their effect can be measured A/B on a device without a rebuild.
// describe writes a text report; control takes "<name> <0|1>" or
// "<name>=<0|1>" and returns 0, or -1 for an unknown command.
void poll_spin_describe(char *out, size_t size);
int poll_spin_control(const char *cmd, size_t len);

#endif
