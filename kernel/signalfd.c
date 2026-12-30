// signalfd: blocked signals read from a file descriptor.
#include <string.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/poll.h"

static struct fd_ops signalfd_ops;

struct signalfd_siginfo_ {
    uint32_t signo;
    int32_t sig_errno;
    int32_t code;
    uint32_t pid;
    uint32_t uid;
    int32_t fd;
    uint32_t tid;
    uint32_t band;
    uint32_t overrun;
    uint32_t trapno;
    int32_t status;
    int32_t sigval_int;
    uint64_t ptr;
    uint64_t utime;
    uint64_t stime;
    uint64_t addr;
    uint8_t pad[48];
};
_Static_assert(sizeof(struct signalfd_siginfo_) == 128, "signalfd_siginfo is 128 bytes");

// Every open signalfd, so that a signal arriving can wake the ones waiting for
// it. The count keeps signal delivery off the lock while there are none.
static lock_t signalfds_lock = LOCK_INITIALIZER;
static struct list signalfds = LIST_INITIALIZER(signalfds);
static atomic_uint num_signalfds;

int_t sys_signalfd4(int_t f, addr_t mask_addr, uint_t sigset_size, int_t flags) {
    if (sigset_size != sizeof(sigset_t_) || flags & ~(O_CLOEXEC_|O_NONBLOCK_))
        return _EINVAL;
    sigset_t_ mask;
    if (user_get(mask_addr, mask))
        return _EFAULT;
    STRACE("signalfd4(%d, %#llx, %#x)", f, (long long) mask, flags);
    mask &= ~(sig_mask(SIGKILL_) | sig_mask(SIGSTOP_));

    if (f != -1) {
        FD_HELD fd = f_get_retained(f);
        if (fd == NULL)
            return _EBADF;
        if (fd->ops != &signalfd_ops)
            return _EINVAL;
        __atomic_store_n(&fd->signalfd.mask, mask, __ATOMIC_RELEASE);
        poll_wakeup(fd, POLL_READ);
        return f;
    }

    struct fd *fd = adhoc_fd_create(&signalfd_ops);
    if (fd == NULL)
        return _ENOMEM;
    fd->signalfd.mask = mask;
    lock(&signalfds_lock);
    list_add(&signalfds, &fd->signalfd.links);
    num_signalfds++;
    unlock(&signalfds_lock);
    return f_install(fd, flags);
}

int_t sys_signalfd(int_t f, addr_t mask_addr, uint_t sigset_size) {
    return sys_signalfd4(f, mask_addr, sigset_size, 0);
}

static int signalfd_close(struct fd *fd) {
    lock(&signalfds_lock);
    list_remove(&fd->signalfd.links);
    num_signalfds--;
    unlock(&signalfds_lock);
    return 0;
}

void signalfd_wake(int sig) {
    if (atomic_load_explicit(&num_signalfds, memory_order_relaxed) == 0)
        return;
    lock(&signalfds_lock);
    struct fd *fd;
    list_for_each_entry(&signalfds, fd, signalfd.links) {
        if (sigset_has(__atomic_load_n(&fd->signalfd.mask, __ATOMIC_ACQUIRE), sig))
            poll_wakeup_later(fd, POLL_READ);
    }
    unlock(&signalfds_lock);
}

// A signal for the process that every thread blocks waits on the leader.
static struct task *other_queue(void) {
    struct task *leader = current->group->leader;
    return leader != current && leader->sighand == current->sighand ? leader : NULL;
}

// Lock-free: called with poll locks held, and signals are sent with any lock held.
static int signalfd_poll(struct fd *fd) {
    sigset_t_ mask = __atomic_load_n(&fd->signalfd.mask, __ATOMIC_ACQUIRE);
    sigset_t_ pending = __atomic_load_n(&current->pending, __ATOMIC_ACQUIRE);
    struct task *leader = other_queue();
    if (leader != NULL)
        pending |= __atomic_load_n(&leader->pending, __ATOMIC_ACQUIRE);
    return pending & mask ? POLL_READ : 0;
}

static ssize_t signalfd_read(struct fd *fd, void *buf, size_t bufsize) {
    struct signalfd_siginfo_ *out = buf;
    size_t max = bufsize / sizeof(*out), n = 0;
    if (max == 0)
        return _EINVAL;
    while (n < max) {
        sigset_t_ mask = __atomic_load_n(&fd->signalfd.mask, __ATOMIC_ACQUIRE);
        struct siginfo_ info;
        // Only the first signal is waited for
        int err = signal_dequeue(mask, n == 0 && !(fd->flags & O_NONBLOCK_), other_queue(), &info);
        if (err < 0) {
            if (n == 0)
                return err;
            break;
        }
        struct signalfd_siginfo_ si = {.signo = info.sig, .sig_errno = info.sig_errno, .code = info.code};
        if (info.code == SI_TIMER_) {
            si.tid = info.timer.timer;
            si.overrun = info.timer.overrun;
            si.ptr = (uint64_t) info.timer.value.sv_ptr;
            si.sigval_int = (int32_t) si.ptr;
        } else if (info.sig == SIGSEGV_ || info.sig == SIGBUS_ || info.sig == SIGILL_ ||
                info.sig == SIGFPE_ || info.sig == SIGTRAP_) {
            si.addr = info.fault.addr;
        } else {
            si.pid = info.kill.pid;
            si.uid = info.kill.uid;
            if (info.sig == SIGCHLD_) {
                si.status = info.child.status;
                si.utime = info.child.utime;
                si.stime = info.child.stime;
            }
        }
        out[n++] = si;
    }
    return n * sizeof(*out);
}

static struct fd_ops signalfd_ops = {
    .kind = "signalfd",
    .read = signalfd_read,
    .poll = signalfd_poll,
    .close = signalfd_close,
};
