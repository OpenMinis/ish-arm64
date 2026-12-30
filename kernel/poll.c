#include <stdlib.h>
#include <string.h>
#include "debug.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "kernel/calls.h"

static int user_read_or_zero(addr_t addr, void *data, size_t size) {
    if (addr == 0)
        memset(data, 0, size);
    else if (user_read(addr, data, size))
        return _EFAULT;
    return 0;
}

#define SELECT_READ (POLL_READ | POLL_HUP | POLL_ERR)
#define SELECT_WRITE (POLL_WRITE | POLL_ERR)
#define SELECT_EX (POLL_PRI)
struct select_context {
    char *readfds;
    char *writefds;
    char *exceptfds;
    // what was asked for: a hangup or an error is told in those sets only
    const char *want_read;
    const char *want_write;
    const char *want_except;
};
static int select_event_callback(void *context, int types, union poll_fd_info info) {
    struct select_context *c = context;
    int found = 0;
    if (types & SELECT_READ && bit_test(info.fd, c->want_read))
        bit_set(info.fd, c->readfds), found = 1;
    if (types & SELECT_WRITE && bit_test(info.fd, c->want_write))
        bit_set(info.fd, c->writefds), found = 1;
    if (types & SELECT_EX && bit_test(info.fd, c->want_except))
        bit_set(info.fd, c->exceptfds), found = 1;
    return found;
}

static dword_t select_common(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, struct timespec *timeout_addr, const char *name) {
    if (nfds < 0)
        return _EINVAL;
    if (nfds == 0 && readfds_addr == 0 && writefds_addr == 0 && exceptfds_addr == 0 &&
            timeout_addr != NULL && timeout_addr->tv_sec == 0 && timeout_addr->tv_nsec == 0)
        return 0;
    // Like Linux, look no further than the fd table goes, and copy whole
    // guest longs: the bits above nfds in the last one are written back as 0.
    lock(&current->files->lock);
    unsigned max_fds = current->files->size > 64 ? current->files->size : 64;
    if ((unsigned) nfds > max_fds)
        nfds = max_fds;
    unlock(&current->files->lock);
#ifdef GUEST_64BIT
    const size_t guest_long = 8;
#else
    const size_t guest_long = 4;
#endif
    // (a zero-length array is undefined, so nfds == 0 still gets one word)
    size_t fdset_size = nfds == 0 ? 0 : ((nfds - 1) / (guest_long * 8) + 1) * guest_long;
    size_t fdset_alloc = fdset_size == 0 ? guest_long : fdset_size;
    char readfds[fdset_alloc];
    if (user_read_or_zero(readfds_addr, readfds, fdset_size))
        return _EFAULT;
    char writefds[fdset_alloc];
    if (user_read_or_zero(writefds_addr, writefds, fdset_size))
        return _EFAULT;
    char exceptfds[fdset_alloc];
    if (user_read_or_zero(exceptfds_addr, exceptfds, fdset_size))
        return _EFAULT;

    STRACE("%s(%d, 0x%x, 0x%x, 0x%x, 0x%x {%lus %luns}) ",
           name, nfds, readfds_addr, writefds_addr, exceptfds_addr,
           timeout_addr, timeout_addr ? timeout_addr->tv_sec : 0,
           timeout_addr ? timeout_addr->tv_nsec : 0);

    struct poll *poll = poll_create();
    if (IS_ERR(poll))
        return PTR_ERR(poll);

    for (fd_t i = 0; i < nfds; i++) {
        int events = 0;
        if (bit_test(i, readfds))
            events |= SELECT_READ;
        if (bit_test(i, writefds))
            events |= SELECT_WRITE;
        if (bit_test(i, exceptfds))
            events |= SELECT_EX;
        if (events != 0) {
            STRACE("%d{%s%s%s} ", i,
                    bit_test(i, readfds) ? "r" : "",
                    bit_test(i, writefds) ? "w" : "",
                    bit_test(i, exceptfds) ? "x" : "");
            // [FIX-261109-13, FIX-261109-06] Taken with the reference inside files->lock:
            // a close() of i from another thread between f_get() and
            // poll_add_fd() freed the fd poll_add_fd() then linked into the
            // set. Once linked, a later close is unlinked by
            // poll_cleanup_fd(), so the reference is only held for the add.
            struct fd *fd = f_get_retained(i);
            if (fd == NULL) {
                poll_destroy(poll);
                return _EBADF;
            }
            poll_add_fd(poll, fd, i, events, (union poll_fd_info) i);
            fd_close(fd);
        }
    }
    STRACE("...\n");

    char want_read[fdset_alloc], want_write[fdset_alloc], want_except[fdset_alloc];
    memcpy(want_read, readfds, fdset_size);
    memcpy(want_write, writefds, fdset_size);
    memcpy(want_except, exceptfds, fdset_size);
    memset(readfds, 0, fdset_size);
    memset(writefds, 0, fdset_size);
    memset(exceptfds, 0, fdset_size);
    struct select_context context = {readfds, writefds, exceptfds, want_read, want_write, want_except};
    int err = poll_wait(poll, select_event_callback, &context, timeout_addr);
    STRACE("%d end %s ", current->pid, name);
    for (fd_t i = 0; i < nfds; i++) {
        if (bit_test(i, readfds) || bit_test(i, writefds) || bit_test(i, exceptfds)) {
            STRACE("%d{%s%s%s} ", i,
                    bit_test(i, readfds) ? "r" : "",
                    bit_test(i, writefds) ? "w" : "",
                    bit_test(i, exceptfds) ? "x" : "");
        }
    }
    poll_destroy(poll);
    if (err < 0)
        return err;
    // One that can be read and written counts twice.
    err = 0;
    for (fd_t i = 0; i < nfds; i++)
        err += !!bit_test(i, readfds) + !!bit_test(i, writefds) + !!bit_test(i, exceptfds);

    if (readfds_addr && user_write(readfds_addr, readfds, fdset_size))
        return _EFAULT;
    if (writefds_addr && user_write(writefds_addr, writefds, fdset_size))
        return _EFAULT;
    if (exceptfds_addr && user_write(exceptfds_addr, exceptfds, fdset_size))
        return _EFAULT;
    return err;
}

dword_t sys_select(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, addr_t timeout_addr) {
    struct timespec timeout_ts = {};
    struct timespec *timeout_ts_addr = NULL;
    if (timeout_addr != 0) {
        struct timeval_ timeout_timeval;
        if (user_get(timeout_addr, timeout_timeval))
            return _EFAULT;
        timeout_ts = convert_timeval(timeout_timeval);
        timeout_ts_addr = &timeout_ts;
    }
    // XXX we do not implement the Linux behavior of writing the timeout with remaining time here.
    return select_common(nfds, readfds_addr, writefds_addr, exceptfds_addr, timeout_ts_addr, "select");
}

struct poll_context {
    struct pollfd_ *polls;
    struct fd **files;
    int nfds;
};
#define POLL_ALWAYS_LISTENING (POLL_ERR|POLL_HUP|POLL_NVAL)
static int poll_event_callback(void *context, int types, union poll_fd_info info) {
    struct poll_context *c = context;
    struct pollfd_ *polls = c->polls;
    int nfds = c->nfds;
    int res = 0;
    for (int i = 0; i < nfds; i++) {
        if (c->files[i] == info.ptr) {
            polls[i].revents = types & (polls[i].events | POLL_ALWAYS_LISTENING);
            res = 1;
        }
    }
    return res;
}
// timeout: NULL waits for ever
static dword_t poll_common(addr_t fds, dword_t nfds, struct timespec *timeout) {
    STRACE("poll(0x%x, %d, %ld.%09ld)", fds, nfds, timeout ? (long) timeout->tv_sec : -1L,
           timeout ? (long) timeout->tv_nsec : 0L);
    if (nfds == 0 && timeout != NULL && timeout->tv_sec == 0 && timeout->tv_nsec == 0)
        return 0;
    // As many as the guest says: not more than it can have open, and only a
    // few of them on the stack.
    if (nfds > rlimit(RLIMIT_NOFILE_))
        return _EINVAL;
    struct {
        struct pollfd_ poll;
        struct fd *file;
    } few[64];
    void *many = NULL;
    if (nfds > sizeof(few) / sizeof(few[0]) && (many = malloc(nfds * sizeof(few[0]))) == NULL)
        return _ENOMEM;
    struct fd **files = many != NULL ? many : (void *) few;
    struct pollfd_ *polls = (void *) (files + nfds);
    if (fds != 0 || nfds != 0)
        if (user_read(fds, polls, sizeof(struct pollfd_) * nfds)) {
            free(many);
            return _EFAULT;
        }
    struct poll *poll = poll_create();
    if (IS_ERR(poll)) {
        free(many);
        return PTR_ERR(poll);
    }

    for (unsigned i = 0; i < nfds; i++)
        STRACE(" {%d, %#x}", polls[i].fd, polls[i].events);
    STRACE("...\n");

    for (unsigned i = 0; i < nfds; i++) {
        // [FIX-261109-13, FIX-261109-06] The reference is taken inside files->lock.
        // It was taken after f_get() returned (the old FIXME): a close() of
        // the number in between freed the fd, and this poll went on with it,
        // retaining freed memory and polling a closed host fd. Darwin's
        // realfs_poll() papers over the POLLNVAL; elsewhere it asserts.
        files[i] = f_get_retained(polls[i].fd);
        // clear revents, which is reused to mark whether a pollfd has been added or not
        polls[i].revents = 0;
    }

    // convert polls array into poll_add_fd calls
    // FIXME this is quadratic
    for (unsigned i = 0; i < nfds; i++) {
        if (polls[i].fd < 0 || polls[i].revents)
            continue;

        // if the same fd is listed more than once, merge the events bits together
        int events = polls[i].events;
        polls[i].revents = 1;
        if (files[i] == NULL)
            continue;
        for (unsigned j = 0; j < nfds; j++) {
            if (polls[j].revents)
                continue;
            if (files[i] == files[j]) {
                events |= polls[j].events;
                polls[j].revents = 1;
            }
        }

        poll_add_fd(poll, files[i], polls[i].fd, events | POLL_ALWAYS_LISTENING, (union poll_fd_info) (void *) files[i]);
    }

    for (unsigned i = 0; i < nfds; i++) {
        polls[i].revents = 0;
        if (polls[i].fd >= 0 && files[i] == NULL)
            polls[i].revents = POLL_NVAL;
    }
    struct poll_context context = {polls, files, nfds};
    int res = poll_wait(poll, poll_event_callback, &context, timeout);
    poll_destroy(poll);
    for (unsigned i = 0; i < nfds; i++) {
        if (files[i] != NULL)
            fd_close(files[i]);
    }
    STRACE("%d end poll", current->pid);
    for (unsigned i = 0; i < nfds; i++)
        STRACE(" {%d, %#x}", polls[i].fd, polls[i].revents);

    if (res >= 0 && (fds != 0 || nfds != 0))
        if (user_write(fds, polls, sizeof(struct pollfd_) * nfds))
            res = _EFAULT;
    free(many);
    return res;
}

dword_t sys_poll(addr_t fds, dword_t nfds, int_t timeout) {
    struct timespec timeout_ts = {.tv_sec = timeout / 1000, .tv_nsec = (timeout % 1000) * 1000000};
    return poll_common(fds, nfds, timeout < 0 ? NULL : &timeout_ts);
}

dword_t sys_pselect(fd_t nfds, addr_t readfds_addr, addr_t writefds_addr, addr_t exceptfds_addr, addr_t timeout_addr, addr_t sigmask_addr) {
    struct timespec_ timeout_timespec;
    struct timespec timeout_ts;
    struct timespec *timeout_ts_addr = NULL;
    if (timeout_addr != 0) {
        if (user_get(timeout_addr, timeout_timespec))
            return _EFAULT;
        if (!timespec_take(&timeout_timespec))
            return _EINVAL;
        timeout_ts = convert_timespec(timeout_timespec);
        timeout_ts_addr = &timeout_ts;
    }
    // A system call can only take 6 parameters, so the last two are passed as
    // a pointer to a struct. The pointer itself may be NULL: glibc's select()
    // passes that.
    struct {
        addr_t mask_addr;
        dword_t mask_size;
    } sigmask = {0};
#ifdef GUEST_64BIT
    struct {
        uint64_t mask_addr;
        uint64_t mask_size;
    } sigmask64 = {0};
    if (sigmask_addr != 0 && user_get(sigmask_addr, sigmask64))
        return _EFAULT;
    sigmask.mask_addr = (addr_t) sigmask64.mask_addr;
    sigmask.mask_size = (dword_t) sigmask64.mask_size;
#else
    if (sigmask_addr != 0 && user_get(sigmask_addr, sigmask))
        return _EFAULT;
#endif
    sigset_t_ mask;

    if (sigmask.mask_addr != 0) {
        int err = user_get_sigset(sigmask.mask_addr, sigmask.mask_size, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }
    return select_common(nfds, readfds_addr, writefds_addr, exceptfds_addr, timeout_ts_addr, "pselect");
}

dword_t sys_ppoll(addr_t fds, dword_t nfds, addr_t timeout_addr, addr_t sigmask_addr, dword_t sigsetsize) {
    // the whole timespec: in milliseconds a timeout under 1 ms was 0, and
    // a loop of ppoll(500 us) spun instead of sleeping
    struct timespec timeout_ts;
    if (timeout_addr != 0) {
        struct timespec_ timeout_timespec;
        if (user_get(timeout_addr, timeout_timespec))
            return _EFAULT;
        if (!timespec_take(&timeout_timespec))
            return _EINVAL;
        timeout_ts = convert_timespec(timeout_timespec);
    }

    sigset_t_ mask;
    if (sigmask_addr != 0) {
        int err = user_get_sigset(sigmask_addr, sigsetsize, &mask);
        if (err)
            return err;
        sigmask_set_temp(mask);
    }

    return poll_common(fds, nfds, timeout_addr != 0 ? &timeout_ts : NULL);
}
