#define DEFAULT_CHANNEL debug
#include "debug.h"
#include <limits.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/ns.h"
#include "fs/poll.h"
#include "fs/tty.h"
#include "fs/devices.h"

extern struct tty_driver pty_master;
extern struct tty_driver pty_slave;

struct tty_driver *tty_drivers[256] = {
    [TTY_CONSOLE_MAJOR] = NULL, // will be filled in by create_stdio
    [TTY_PSEUDO_MASTER_MAJOR] = &pty_master,
    [TTY_PSEUDO_SLAVE_MAJOR] = &pty_slave,
};

// lock this before locking a tty
lock_t ttys_lock = LOCK_INITIALIZER;

struct tty *tty_alloc(struct tty_driver *driver, int type, int num) {
    struct tty *tty = malloc(sizeof(struct tty));
    if (tty == NULL)
        return NULL;

    tty->refcount = 0;
    tty->driver = driver;
    tty->type = type;
    tty->num = num;
    tty->hung_up = false;
    tty->ever_opened = false;
    tty->wrote_cr = false;
    memset(&tty->pty, 0, sizeof(tty->pty));
    tty->session = 0;
    tty->fg_group = 0;
    list_init(&tty->fds);
    atomic_init(&tty->fd_count, 0);   // malloc: nothing here is zero by itself

    tty->termios.iflags = ICRNL_ | IXON_;
    tty->termios.oflags = OPOST_ | ONLCR_;
    tty->termios.cflags = 0;
    tty->termios.lflags = ISIG_ | ICANON_ | ECHO_ | ECHOE_ | ECHOK_ | ECHOCTL_ | ECHOKE_ | IEXTEN_;
    // from include/asm-generic/termios.h
    memcpy(tty->termios.cc, "\003\034\177\025\004\0\1\0\021\023\032\0\022\017\027\026\0\0\0", 19);
    memset(&tty->winsize, 0, sizeof(tty->winsize));

    lock_init(&tty->lock);
    lock_init(&tty->fds_lock);
    cond_init(&tty->produced);
    cond_init(&tty->consumed);
    memset(tty->buf_flag, false, sizeof(tty->buf_flag));
    tty->bufsize = 0;
    tty->packet_flags = 0;

    return tty;
}

struct tty *tty_get(struct tty_driver *driver, int type, int num) {
    lock(&ttys_lock);
    struct tty *tty = driver->ttys[num];
    // pty_reserve_next stores 1 to avoid races on the same tty
    if (tty == NULL || tty == (void *) 1 /* ew */) {
        tty = tty_alloc(driver, type, num);
        if (tty == NULL) {
            unlock(&ttys_lock);
            return ERR_PTR(_ENOMEM);
        }

        if (driver->ops->init) {
            int err = driver->ops->init(tty);
            if (err < 0) {
                unlock(&ttys_lock);
                free(tty);
                return ERR_PTR(err);
            }
        }
        driver->ttys[num] = tty;
    }
    lock(&tty->lock);
    tty->refcount++;
    unlock(&tty->lock);
    unlock(&ttys_lock);
    return tty;
}

// Of a pair, the other one, for a while: it may be closed meanwhile. NULL: there is none (any more).
static struct tty *tty_pin_other(struct tty *tty) {
    if (tty->driver != &pty_master && tty->driver != &pty_slave)
        return NULL;
    lock(&ttys_lock);
    struct tty *other = tty->pty.other;
    if (other != NULL) {
        lock(&other->lock);
        other->refcount++;
        unlock(&other->lock);
    }
    unlock(&ttys_lock);
    return other;
}
static void tty_unpin(struct tty *tty) {
    lock(&ttys_lock);
    tty_release(tty);
    unlock(&ttys_lock);
}

int pty_write(struct tty *tty, const void *buf, size_t len, bool blocking) {
    struct tty *other = tty_pin_other(tty);
    if (other == NULL)
        return _EIO;
    int err = (int) tty_input(other, buf, len, blocking);
    tty_unpin(other);
    return err;
}

static struct tty *get_slave_side_tty(struct tty *tty) {
  if (tty->type == TTY_PSEUDO_MASTER_MAJOR) {
      return tty->pty.other;
  } else {
      return tty;
  }
}

static void tty_poll_wakeup(struct tty *tty, int events) {
    unlock(&tty->lock);
    struct fd *fd;
    lock(&tty->fds_lock);
    list_for_each_entry(&tty->fds, fd, tty_other_fds) {
        poll_wakeup(fd, events);
    }
    unlock(&tty->fds_lock);
    lock(&tty->lock);
}

void tty_release(struct tty *tty) {
    lock(&tty->lock);
    if (--tty->refcount == 0) {
        struct tty_driver *driver = tty->driver;
        if (driver->ops->cleanup)
            driver->ops->cleanup(tty);
        driver->ttys[tty->num] = NULL;
        unlock(&tty->lock);
        cond_destroy(&tty->produced);
        cond_destroy(&tty->consumed);
        free(tty);
    } else {
        unlock(&tty->lock);
    }
}

// must call with tty lock
static void tty_set_controlling(struct tgroup *group, struct tty *tty) {
    lock(&group->lock);
    if (group->tty == NULL) {
        tty->refcount++;
        group->tty = tty;
        tty->session = group->sid;
        tty->fg_group = group->pgid;
    }
    unlock(&group->lock);
}

// by default, /dev/console is /dev/tty1
int console_major = TTY_CONSOLE_MAJOR;
int console_minor = 1;

static bool leads_session(struct tgroup *group) { return group->sid == group->leader->pid; }

int tty_open(struct tty *tty, struct fd *fd) {
    fd->tty = tty;

    lock(&tty->lock);
    tty->ever_opened = true;
    unlock(&tty->lock);

    lock(&tty->fds_lock);
    list_add(&tty->fds, &fd->tty_other_fds);
    atomic_fetch_add(&tty->fd_count, 1);
    unlock(&tty->fds_lock);

    if (!(fd->flags & O_NOCTTY_) && tty->driver != &pty_master) {
        // Make this our controlling terminal if:
        // - the terminal doesn't already have a session
        // - we're a session leader
        lock(&pids_lock);
        lock(&tty->lock);
        if (tty->session == 0 && leads_session(current->group))
            tty_set_controlling(current->group, tty);
        unlock(&tty->lock);
        unlock(&pids_lock);
    }

    return 0;
}

static int tty_device_open(int major, int minor, struct fd *fd) {
    struct tty *tty;
    if (major == TTY_ALTERNATE_MAJOR) {
        if (minor == DEV_TTY_MINOR) {
            lock(&ttys_lock);
            lock(&current->group->lock);
            tty = current->group->tty;
            unlock(&current->group->lock);
            if (tty != NULL) {
                lock(&tty->lock);
                tty->refcount++;
                unlock(&tty->lock);
            }
            unlock(&ttys_lock);
            if (tty == NULL)
                return _ENXIO;
        } else if (minor == DEV_CONSOLE_MINOR) {
            return tty_device_open(console_major, console_minor, fd);
        } else if (minor == DEV_PTMX_MINOR) {
            return ptmx_open(fd);
        } else {
            return _ENXIO;
        }
    } else {
        // The number may be anything: who may make a device names what they like.
        struct tty_driver *driver = tty_drivers[major];
        if (driver == NULL || minor < 0 || (unsigned) minor >= driver->limit)
            return _ENXIO;
        // A master is only had from /dev/ptmx.
        if (driver == &pty_master)
            return _EIO;
        tty = tty_get(driver, major, minor);
        if (IS_ERR(tty))
            return PTR_ERR(tty);
    }

    int err = 0;
    if (tty->driver->ops->open)
        err = tty->driver->ops->open(tty);
    if (err < 0) {
        tty_unpin(tty);
        return err;
    }

    return tty_open(tty, fd);
}

// Its session has it no longer: nobody's terminal any more. With pids_lock, and a reference of one's own.
static void tty_leave(struct tty *tty, pid_t_ sid, pid_t_ front) {
    struct pid *pid = pid_get(sid);
    if (pid == NULL)
        return;
    struct tgroup *group;
    list_for_each_entry(&pid->session, group, session) {
        lock(&group->lock);
        bool had = group->tty == tty;
        if (had)
            group->tty = NULL;
        unlock(&group->lock);
        if (!had)
            continue;
        if (leads_session(group))
            group->tty_front = front;
        lock(&tty->lock);
        tty->refcount--;
        unlock(&tty->lock);
    }
}

static pid_t_ tty_end_session(struct tty *tty, pid_t_ *front) {
    lock(&tty->lock);
    pid_t_ sid = tty->session;
    *front = tty->fg_group;
    tty->session = tty->fg_group = 0;
    unlock(&tty->lock);
    return sid;
}

// The other side of a terminal is closed for good: who leads its session gets SIGHUP. In a thread of its own: who closes
// may have any lock, even pids_lock (do_exit_group, for a thread that does not end).
static void *tty_hangup_session(void *arg) {
    struct tty *tty = arg;
    lock(&pids_lock);
    pid_t_ front, sid = tty_end_session(tty, &front);
    if (sid != 0) {
        tty_leave(tty, sid, front);
        struct pid *pid = pid_get(sid);
        if (pid != NULL && pid->task != NULL && leads_session(pid->task->group)) {
            send_process_signal_locked(pid->task->group, SIGHUP_, SIGINFO_NIL);
            send_process_signal_locked(pid->task->group, SIGCONT_, SIGINFO_NIL);
        }
    }
    unlock(&pids_lock);
    tty_unpin(tty);
    return NULL;
}

void tty_leader_exits(struct tgroup *group) {
    pid_t_ front = group->tty_front;
    struct tty *tty = group->tty;
    if (tty != NULL) {
        lock(&tty->lock);
        tty->refcount++;
        unlock(&tty->lock);
        if (tty_end_session(tty, &front) != 0)
            tty_leave(tty, group->sid, 0);
        tty_unpin(tty);
    }
    if (front != 0) {
        send_group_signal_locked(front, SIGHUP_, SIGINFO_NIL);
        send_group_signal_locked(front, SIGCONT_, SIGINFO_NIL);
    }
}

// Nothing comes from the other side any more: whoever waits here is to look again.
static void tty_wake_all(struct tty *tty) {
    notify(&tty->produced);
    notify(&tty->consumed);
    tty_poll_wakeup(tty, POLL_READ | POLL_WRITE | POLL_ERR | POLL_HUP);
}

static int tty_close(struct fd *fd) {
    struct tty *tty = fd->tty;
    if (tty == NULL)
        return 0;
    lock(&tty->fds_lock);
    list_remove_safe(&fd->tty_other_fds);
    unlock(&tty->fds_lock);

    lock(&tty->lock);
    bool last = atomic_fetch_sub(&tty->fd_count, 1) == 1;
    bool is_master = tty->driver == &pty_master;
    // Who writes to it from the other side is not to wait for it.
    if (last && is_master) {
        tty->hung_up = true;
        notify(&tty->consumed);
    }
    unlock(&tty->lock);

    struct tty *other = last ? tty_pin_other(tty) : NULL;
    lock(&ttys_lock);
    if (last && tty->driver->ops->close)
        tty->driver->ops->close(tty);
    tty_release(tty);
    unlock(&ttys_lock);
    if (other == NULL)
        return 0;

    lock(&other->lock);
    if (is_master)
        other->hung_up = true;
    bool has_session = is_master && other->session != 0;
    tty_wake_all(other);
    unlock(&other->lock);
    pthread_t thread;
    if (has_session && pthread_create(&thread, NULL, tty_hangup_session, other) == 0)
        pthread_detach(thread);
    else
        tty_unpin(other);
    return 0;
}

static void tty_input_wakeup(struct tty *tty) {
    notify(&tty->produced);
    tty_poll_wakeup(tty, POLL_READ);
}

static size_t tty_canon_size(struct tty *tty) {
    bool *flag_ptr = memchr(tty->buf_flag, true, tty->bufsize);
    if (flag_ptr == NULL)
        return -1;
    return flag_ptr - tty->buf_flag + 1;
}

// Of a line that does not end nothing is read: when it is longer than fits, the rest of it is dropped.
static bool tty_line_too_long(struct tty *tty) {
    return tty->termios.lflags & ICANON_ && tty->bufsize >= sizeof(tty->buf) - 1 && tty_canon_size(tty) == (size_t) -1;
}

// Whether poll() says that it can be written to.
#define TTY_ROOM 256
static bool tty_has_room(struct tty *tty) {
    return tty->bufsize + TTY_ROOM <= sizeof(tty->buf) || tty_line_too_long(tty);
}

static int tty_wait_for_room(struct tty *tty, bool blocking) {
    while (tty->bufsize >= sizeof(tty->buf)) {
        if (tty->hung_up)
            return _EIO;
        if (!blocking)
            return _EAGAIN;
        // Who reads is to know of what there is already. The lock is let go for it.
        tty_input_wakeup(tty);
        if (tty->bufsize >= sizeof(tty->buf) && !tty->hung_up && wait_for(&tty->consumed, &tty->lock, NULL) < 0)
            return _EINTR;
    }
    return tty->hung_up ? _EIO : 0;
}

static int tty_push_char(struct tty *tty, char ch, bool flag, bool blocking) {
    if (!flag && tty_line_too_long(tty))
        return 0;
    int err = tty_wait_for_room(tty, blocking);
    if (err < 0)
        return err;
    tty->buf[tty->bufsize] = ch;
    tty->buf_flag[tty->bufsize++] = flag;
    return 0;
}

// The lock is let go for it: of a pair, the master's comes first.
static void tty_echo(struct tty *tty, const char *data, size_t size) {
    unlock(&tty->lock);
    tty->driver->ops->write(tty, data, size, false);
    lock(&tty->lock);
}

static bool tty_send_input_signal(struct tty *tty, char ch, sigset_t_ *queue) {
    if (!(tty->termios.lflags & ISIG_))
        return false;
    unsigned char *cc = tty->termios.cc;
    int sig;
    if (ch == '\0')
        return false; // '\0' is used to disable cc entries
    else if (ch == cc[VINTR_])
        sig = SIGINT_;
    else if (ch == cc[VQUIT_])
        sig = SIGQUIT_;
    else if (ch == cc[VSUSP_])
        sig = SIGTSTP_;
    else
        return false;

    if (tty->fg_group != 0) {
        if (!(tty->termios.lflags & NOFLSH_))
            tty->bufsize = 0;
        sigset_add(queue, sig);
    }
    return true;
}

ssize_t tty_input(struct tty *tty, const char *input, size_t size, bool blocking) {
    int err = 0;
    size_t done_size = 0;
    sigset_t_ queue = 0; // to prevent having to lock tty->lock and pids_lock at the same time

    lock(&tty->lock);
    if (tty->hung_up) {
        unlock(&tty->lock);
        return _EIO;
    }
    dword_t lflags = tty->termios.lflags;
    dword_t iflags = tty->termios.iflags;
    unsigned char *cc = tty->termios.cc;

#define SHOULD_ECHOCTL(ch) \
    (lflags & ECHOCTL_ && \
     ((0 <= ch && ch < ' ') || ch == '\x7f') && \
     !(ch == '\t' || ch == '\n' || ch == cc[VSTART_] || ch == cc[VSTOP_]))

    if (lflags & ICANON_) {
        for (size_t i = 0; i < size; i++) {
            done_size++;
            char ch = input[i];
            bool echo = lflags & ECHO_;

            if (iflags & INLCR_ && ch == '\n')
                ch = '\r';
            else if (iflags & ICRNL_ && ch == '\r')
                ch = '\n';
            if (iflags & IGNCR_ && ch == '\r')
                continue;

            if (ch == '\0') {
                // '\0' is used to disable cc entries
                goto no_special;
            } else if (ch == cc[VERASE_] || ch == cc[VKILL_]) {
                // FIXME ECHOE and ECHOK are supposed to enable these
                // ECHOKE enables erasing the line instead of echoing the kill char and outputting a newline
                echo = lflags & ECHOK_;
                int count = tty->bufsize;
                if (ch == cc[VERASE_] && tty->bufsize > 0) {
                    echo = lflags & ECHOE_;
                    count = 1;
                }
                if (!(lflags & ECHO_))
                    echo = false;
                for (int i = 0; i < count && tty->bufsize > 0; i++) {
                    // don't delete past a flag
                    if (tty->buf_flag[tty->bufsize - 1])
                        break;
                    char gone = tty->buf[--tty->bufsize];
                    if (echo) {
                        tty_echo(tty, "\b \b", 3);
                        if (SHOULD_ECHOCTL(gone))
                            tty_echo(tty, "\b \b", 3);
                    }
                }
                echo = false;
            } else if (ch == cc[VEOF_]) {
                ch = '\0';
                goto canon_wake;
            } else if (ch == '\n' || ch == cc[VEOL_]) {
                // echo it now, before the read call goes through
                if (echo)
                    tty_echo(tty, "\r\n", 2);
canon_wake:
                err = tty_push_char(tty, ch, /*flag*/true, blocking);
                if (err < 0) {
                    done_size--;
                    break;
                }
                echo = false;
                tty_input_wakeup(tty);
            } else {
                if (!tty_send_input_signal(tty, ch, &queue)) {
no_special:
                    err = tty_push_char(tty, ch, /*flag*/false, blocking);
                    if (err < 0) {
                        done_size--;
                        break;
                    }
                }
            }

            if (echo) {
                if (SHOULD_ECHOCTL(ch)) {
                    tty_echo(tty, "^", 1);
                    ch ^= '\100';
                }
                tty_echo(tty, &ch, 1);
            }
        }
    } else if (lflags & (ISIG_ | ECHO_) || iflags & (INLCR_ | ICRNL_ | IGNCR_)) {
        for (size_t i = 0; i < size; i++) {
            done_size++;
            char ch = input[i];
            if (iflags & IGNCR_ && ch == '\r')
                continue;
            if (iflags & INLCR_ && ch == '\n')
                ch = '\r';
            else if (iflags & ICRNL_ && ch == '\r')
                ch = '\n';
            if (!tty_send_input_signal(tty, ch, &queue)) {
                err = tty_push_char(tty, ch, /*flag*/false, blocking);
                if (err < 0) {
                    done_size--;
                    break;
                }
            }
            if (!(lflags & ECHO_))
                continue;
            if (ch == '\n') {
                tty_echo(tty, "\r\n", 2);
            } else if (SHOULD_ECHOCTL(ch)) {
                char shown[2] = {'^', ch ^ '\100'};
                tty_echo(tty, shown, 2);
            } else {
                tty_echo(tty, &ch, 1);
            }
        }
        if (tty->bufsize > 0)
            tty_input_wakeup(tty);
    } else {
        // Nothing is looked at: so is all that a program writes on its way to the master.
        while (done_size < size) {
            err = tty_wait_for_room(tty, blocking);
            if (err < 0)
                break;
            size_t some = sizeof(tty->buf) - tty->bufsize;
            if (some > size - done_size)
                some = size - done_size;
            memcpy(tty->buf + tty->bufsize, input + done_size, some);
            memset(tty->buf_flag + tty->bufsize, false, some);
            tty->bufsize += some;
            done_size += some;
        }
        if (tty->bufsize > 0)
            tty_input_wakeup(tty);
    }

    pid_t_ fg_group = tty->fg_group;
    assert(tty->bufsize <= sizeof(tty->buf));
    unlock(&tty->lock);

    if (fg_group != 0) {
        for (int sig = 1; sig < NUM_SIGS; sig++) {
            if (sigset_has(queue, sig))
                send_group_signal(fg_group, sig, SIGINFO_NIL);
        }
    }

    if (done_size > 0)
        return done_size;
    return err;
}

// expects bufsize <= tty->bufsize
static void tty_read_into_buf(struct tty *tty, void *buf, size_t bufsize) {
    assert(bufsize <= tty->bufsize);
    memcpy(buf, tty->buf, bufsize);
    tty->bufsize -= bufsize;
    memmove(tty->buf, tty->buf + bufsize, tty->bufsize); // magic!
    memmove(tty->buf_flag, tty->buf_flag + bufsize, tty->bufsize);
    notify(&tty->consumed);
}

// Nobody has the slave open any more: read() says EIO when all is read, until somebody opens it again.
static bool pty_is_half_closed_master(struct tty *tty) {
    if (tty->driver != &pty_master)
        return false;
    struct tty *slave = tty->pty.other;
    lock(&slave->lock);
    bool half_closed = slave->ever_opened && atomic_load(&slave->fd_count) == 0;
    unlock(&slave->lock);
    return half_closed;
}

// Who writes from the other side, and does not wait, looks again.
static void tty_tell_writers(struct tty *tty) {
    struct tty *other = tty_pin_other(tty);
    if (other == NULL)
        return;
    lock(&other->lock);
    tty_poll_wakeup(other, POLL_WRITE);
    unlock(&other->lock);
    tty_unpin(other);
}

static bool tty_is_current(struct tty *tty) {
    lock(&current->group->lock);
    bool is_current = current->group->tty == tty;
    unlock(&current->group->lock);
    return is_current;
}

static int tty_signal_if_background(struct tty *tty, pid_t_ current_pgid, int sig) {
    // you can apparently access a terminal that's not your controlling
    // terminal all you want
    if (!tty_is_current(tty))
        return 0;
    // check if we're in the foreground
    if (tty->fg_group == 0 || current_pgid == tty->fg_group)
        return 0;

    if (!try_self_signal(sig))
        return _EIO;
    else
        return _EINTR;
}

static ssize_t tty_read(struct fd *fd, void *buf, size_t bufsize) {
    // important because otherwise we'll block
    if (bufsize == 0)
        return 0;

    int err = 0;
    struct tty *tty = fd->tty;
    lock(&pids_lock);
    pid_t_ current_pgid = current->group->pgid;
    unlock(&pids_lock);
    lock(&tty->lock);
    if (tty->hung_up)
        goto error;
    err = tty_signal_if_background(tty, current_pgid, SIGTTIN_);
    if (err < 0)
        goto error;

    int bufsize_extra = 0;
    if (tty->driver == &pty_master && tty->pty.packet_mode) {
        char *cbuf = buf;
        *cbuf++ = tty->packet_flags;
        bufsize--;
        bufsize_extra++;
        buf = cbuf;
        if (tty->packet_flags != 0) {
            bufsize = 0;
            goto out;
        }

        // check again in case bufsize was 1
        if (bufsize == 0)
            goto out;
    }

    size_t ready;
    bool lines, expired = false;
    for (;;) {
        // How it reads may change while it waits.
        lines = tty->termios.lflags & ICANON_;
        ready = tty->bufsize;
        size_t min = tty->termios.cc[VMIN_];
        unsigned time = tty->termios.cc[VTIME_];    // in tenths of a second
        if (lines) {
            ready = tty_canon_size(tty);
            if (ready == (size_t) -1)
                ready = 0;
            min = 1;
            time = 0;
        }
        if (min > bufsize)
            min = bufsize;
        if (ready >= min && (ready != 0 || time == 0))
            break;
        if (pty_is_half_closed_master(tty)) {
            if (ready != 0)
                break;
            err = _EIO;
            goto error;
        }
        err = 0;
        if (tty->hung_up)
            goto error;
        if (expired)
            break;
        if (fd->flags & O_NONBLOCK_) {
            if (ready != 0)
                break;
            err = _EAGAIN;
            goto error;
        }
        struct timespec timeout = {.tv_sec = time / 10, .tv_nsec = (long) (time % 10) * 100000000};
        // With VMIN, time only runs from the first one on.
        err = wait_for(&tty->produced, &tty->lock, time == 0 || (min != 0 && ready == 0) ? NULL : &timeout);
        if (err == _ETIMEDOUT)
            expired = true;
        else if (err < 0)
            goto error;
    }

    // A null byte that ends a line is where ^D was typed. It goes with what is before it, and is never read.
    bool is_eof = lines && ready > 0 && tty->buf[ready - 1] == '\0';
    if (is_eof)
        ready--;
    if (bufsize > ready)
        bufsize = ready;
    bool had_room = tty_has_room(tty);
    tty_read_into_buf(tty, buf, bufsize);
    if (is_eof && bufsize == ready) {
        char dummy;
        tty_read_into_buf(tty, &dummy, 1);
    }
    bool has_room = tty_has_room(tty);
    unlock(&tty->lock);
    if (has_room && !had_room)
        tty_tell_writers(tty);
    return bufsize + bufsize_extra;

out:
    unlock(&tty->lock);
    return bufsize + bufsize_extra;
error:
    unlock(&tty->lock);
    return err;
}

static ssize_t tty_write(struct fd *fd, const void *buf, size_t bufsize) {
    struct tty *tty = fd->tty;
    bool blocking = !(fd->flags & O_NONBLOCK_);
    size_t done = 0;
    int err = 0;
    while (done < bufsize) {
        lock(&tty->lock);
        bool hung_up = tty->hung_up, wrote_cr = tty->wrote_cr;
        dword_t oflags = tty->termios.oflags;
        // we have to unlock it now to avoid lock ordering problems with ptys
        // the code below is safe because it only accesses tty->driver which is immutable
        // I reviewed real driver and ios driver and they're safe
        unlock(&tty->lock);
        err = _EIO;
        if (hung_up)
            break;

        const char *in = (const char *) buf + done;
        size_t left = bufsize - done;
        if (!(oflags & OPOST_)) {
            size_t some = left > 65536 ? 65536 : left;
            err = tty->driver->ops->write(tty, in, some, blocking);
            if (err > 0)
                done += err;
            if (err < 0 || (size_t) err < some)
                break;
            continue;
        }

        // There may only be room for some of it: what each byte of the output is of is `taken` of the input, together with
        // it, unless it is the first `half` of a newline.
        char out[1024];
        unsigned taken[1024];
        bool half[1024];
        size_t made = 0;
        unsigned used = 0;
        for (; used < left && used < UINT_MAX && made + 2 <= sizeof(out); used++) {
            char ch = in[used];
            if (ch == '\r' && oflags & ONLRET_)
                continue;
            else if (ch == '\r' && oflags & OCRNL_)
                ch = '\n';
            else if (ch == '\n' && oflags & ONLCR_ && !(used == 0 && wrote_cr)) {
                taken[made] = used;
                half[made] = true;
                out[made++] = '\r';
            }
            taken[made] = used + 1;
            half[made] = false;
            out[made++] = ch;
        }
        if (made != 0) {
            err = tty->driver->ops->write(tty, out, made, blocking);
            if (err <= 0)
                break;
            lock(&tty->lock);
            tty->wrote_cr = half[err - 1];
            unlock(&tty->lock);
            if ((size_t) err < made) {
                done += taken[err - 1];
                err = blocking ? _EINTR : _EAGAIN;
                break;
            }
        }
        done += used;
    }
    if (done > 0 || bufsize == 0)
        return done;
    return err == 0 ? _EAGAIN : err;
}

static int tty_poll(struct fd *fd) {
    struct tty *tty = fd->tty;
    lock(&tty->lock);
    int types = 0;
    bool hung_up = tty->hung_up;
    if (hung_up) {
        types |= POLL_READ | POLL_WRITE | POLL_ERR | POLL_HUP;
    } else {
        if (pty_is_half_closed_master(tty))
            types |= POLL_HUP;
        if (tty->termios.lflags & ICANON_ ? tty_canon_size(tty) != (size_t) -1 : tty->bufsize > 0)
            types |= POLL_READ;
    }
    if (tty->driver == &pty_master && tty->packet_flags != 0)
        types |= POLL_PRI;
    unlock(&tty->lock);
    if (hung_up)
        return types;

    struct tty *other = tty_pin_other(tty);
    if (other == NULL)
        return types | POLL_WRITE;
    lock(&other->lock);
    if (tty_has_room(other))
        types |= POLL_WRITE;
    unlock(&other->lock);
    tty_unpin(other);
    return types;
}

static ssize_t tty_ioctl_size(int cmd) {
    switch (cmd) {
        case TCGETS_: case TCSETS_: case TCSETSF_: case TCSETSW_:
            return sizeof(struct termios_);
        case TCGETS2_: case TCSETS2_: case TCSETSF2_: case TCSETSW2_:
            return sizeof(struct termios2_);
        case TIOCGWINSZ_: case TIOCSWINSZ_:
            return sizeof(struct winsize_);
        case TIOCGPGRP_: case TIOCSPGRP_: case TIOCGSID_:
        case TIOCSPTLCK_: case TIOCGPTN_:
        case TIOCPKT_: case TIOCGPKT_:
        case FIONREAD_: case TIOCOUTQ_:
            return sizeof(dword_t);
        case TCFLSH_: case TIOCSCTTY_:
        case TCSBRK_: case TCSBRKP_: case TCXONC_:
            return 0;
    }
    return -1;
}

static int tiocsctty(struct tty *tty, int force) {
    int err = 0;
    lock(&pids_lock);
    lock(&tty->lock);
    // do nothing if this is already our controlling tty
    if (leads_session(current->group) && current->group->sid == tty->session)
        goto out;
    // must lead a session, and not already have a tty
    err = _EPERM;
    if (!leads_session(current->group) || current->group->tty != NULL)
        goto out;

    if (tty->session) {
        if (force != 1 || !superuser())
            goto out;
        // steal it
        struct pid *pid = pid_get(tty->session);
        struct tgroup *tgroup;
        if (pid != NULL) {
            list_for_each_entry(&pid->session, tgroup, session) {
                lock(&tgroup->lock);
                if (tgroup->tty == tty) {
                    tgroup->tty = NULL;
                    tty->refcount--;
                }
                unlock(&tgroup->lock);
            }
        }
    }

    err = 0;
    tty_set_controlling(current->group, tty);
out:
    unlock(&tty->lock);
    unlock(&pids_lock);
    return err;
}

// Whom ^C and the like go to: a group of the session's own.
static int tiocspgrp(struct tty *tty, pid_t_ pgid) {
    int err;
    lock(&pids_lock);
    lock(&tty->lock);
    err = _ENOTTY;
    pid_t_ sid = current->group->sid;
    if (!tty_is_current(tty) || sid != tty->session)
        goto out;
    err = _EINVAL;
    if (pgid < 0)
        goto out;
    err = _ESRCH;
    pgid = pid_from(pgid);
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        goto out;
    struct tgroup *group = NULL;
    if (!list_empty(&pid->pgroup))
        group = list_first_entry(&pid->pgroup, struct tgroup, pgroup);
    else if (pid->task != NULL)
        group = pid->task->group;
    if (group == NULL)
        goto out;
    err = _EPERM;
    if (group->sid != sid)
        goto out;
    tty->fg_group = pgid;
    STRACE("tty group set to = %d\n", tty->fg_group);
    err = 0;
out:
    unlock(&tty->lock);
    unlock(&pids_lock);
    return err;
}

static int tiocgpgrp(struct tty *tty, pid_t_ *fg_group) {
    int err = 0;
    struct tty *slave = get_slave_side_tty(tty);
    if (slave != tty) {
        lock(&slave->lock);
    }

    if (tty == slave && (!tty_is_current(slave) || slave->fg_group == 0)) {
        err = _ENOTTY;
        goto error_no_ctrl_tty;
    }
    *fg_group = pid_nr(slave->fg_group);
    STRACE("tty group = %d\n", slave->fg_group);

error_no_ctrl_tty:
    if (slave != tty)
        unlock(&slave->lock);
    return err;
}

static int tiocgsid(struct tty *tty, pid_t_ *sid) {
    struct tty *slave = get_slave_side_tty(tty);
    if (slave != tty)
        lock(&slave->lock);
    int err = slave->session == 0 || (tty == slave && !tty_is_current(tty)) ? _ENOTTY : 0;
    if (err == 0)
        *sid = pid_nr(slave->session);
    if (slave != tty)
        unlock(&slave->lock);
    return err;
}

// These ioctls are separated out because they have to operate on the slave
// side of a pseudoterminal pair even if the master is specified
static int tty_mode_ioctl(struct tty *in_tty, int cmd, void *arg) {
    int err = 0;
    struct tty *tty = in_tty;
    if (in_tty->driver == &pty_master) {
        tty = in_tty->pty.other;
        lock(&tty->lock);
    }

    switch (cmd) {
        case TCGETS_:
            *(struct termios_ *) arg = tty->termios;
            break;
        case TCSETSF_: case TCSETSF2_:
            tty->bufsize = 0;
            notify(&tty->consumed);
            fallthrough;
        case TCSETSW_: case TCSETSW2_:
            // we have no output buffer currently
        case TCSETS_: case TCSETS2_:
            // The larger structure begins with the other. Who reads may have to do it another way now.
            tty->termios = *(struct termios_ *) arg;
            notify(&tty->produced);
            break;

        case TCGETS2_:
            *(struct termios2_ *) arg = (struct termios2_) {.old = tty->termios, .ispeed = 38400, .ospeed = 38400};
            break;

        case TIOCGWINSZ_:
            *(struct winsize_ *) arg = tty->winsize;
            break;

        default:
            err = _ENOTTY;
            break;
    }

    if (in_tty->driver == &pty_master)
        unlock(&tty->lock);
    return err;
}

static int tty_ioctl(struct fd *fd, int cmd, void *arg) {
    int err = 0;
    struct tty *tty = fd->tty;
    lock(&tty->lock);
    if (tty->hung_up) {
        unlock(&tty->lock);
        if (cmd == TIOCSPGRP_)
            return _ENOTTY;
        return _EIO;
    }

    // These take pids_lock, which comes before a terminal's.
    if (cmd == TIOCSCTTY_ || cmd == TIOCSPGRP_ || cmd == TIOCSWINSZ_) {
        unlock(&tty->lock);
        struct tty *slave = get_slave_side_tty(tty);
        if (cmd == TIOCSCTTY_)
            return tiocsctty(slave, (int) (uintptr_t) arg);
        if (cmd == TIOCSPGRP_)
            return tiocspgrp(slave, *(pid_t_ *) arg);
        lock(&slave->lock);
        tty_set_winsize(slave, *(struct winsize_ *) arg);
        unlock(&slave->lock);
        return 0;
    }

    switch (cmd) {
        case TCFLSH_:
            // only input flushing is currently useful
            switch ((uintptr_t) arg) {
                case TCIFLUSH_:
                case TCIOFLUSH_:
                    tty->bufsize = 0;
                    notify(&tty->consumed);
                    break;
                case TCOFLUSH_:
                    break;
                default:
                    err = _EINVAL;
                    break;
            };
            break;

        case TIOCGPGRP_:
            err = tiocgpgrp(tty, (pid_t_ *) arg);
            break;

        case TIOCGSID_:
            err = tiocgsid(tty, (pid_t_ *) arg);
            break;

        // Nothing is on its way out, and nothing stops it.
        case TCSBRK_: case TCSBRKP_: case TCXONC_:
            break;
        case TIOCOUTQ_:
            *(dword_t *) arg = 0;
            break;

        case FIONREAD_:
            *(dword_t *) arg = tty->bufsize;
            break;

        default:
            err = tty_mode_ioctl(tty, cmd, arg);
            if (err == _ENOTTY && tty->driver->ops->ioctl)
                err = tty->driver->ops->ioctl(tty, cmd, arg);
    }

    unlock(&tty->lock);
    return err;
}

void tty_set_winsize(struct tty *tty, struct winsize_ winsize) {
    if (memcmp(&tty->winsize, &winsize, sizeof(winsize)) == 0)
        return;
    tty->winsize = winsize;
    pid_t_ fg_group = tty->fg_group;
    if (fg_group == 0)
        return;
    unlock(&tty->lock);
    send_group_signal(fg_group, SIGWINCH_, SIGINFO_NIL);
    lock(&tty->lock);
}

void tty_hangup(struct tty *tty) {
    tty->hung_up = true;
    // Wake up any threads blocked in tty_read via condvar.
    notify(&tty->produced);
    notify(&tty->consumed);
    // Wake up poll waiters by writing to their notify pipes directly,
    // avoiding poll_wakeup which acquires fd->poll_lock and can deadlock
    // when called from [Terminal destroy] on the main thread during exit.
    unlock(&tty->lock);
    struct fd *fd;
    lock(&tty->fds_lock);
    list_for_each_entry(&tty->fds, fd, tty_other_fds) {
        // Use trylock to avoid blocking — if we can't get poll_lock,
        // the poll loop's 1-second timeout will pick up hung_up anyway.
        if (trylock(&fd->poll_lock) == 0) {
            struct poll_fd *poll_fd;
            list_for_each_entry(&fd->poll_fds, poll_fd, polls) {
                struct poll *poll = poll_fd->poll;
                if (trylock(&poll->lock) == 0) {
                    if (poll->notify_pipe[1] != -1)
                        write(poll->notify_pipe[1], "", 1);
                    unlock(&poll->lock);
                }
            }
            unlock(&fd->poll_lock);
        }
    }
    unlock(&tty->fds_lock);
    lock(&tty->lock);
}

struct dev_ops tty_dev = {
    .open = tty_device_open,
    .fd.close = tty_close,
    .fd.read = tty_read,
    .fd.write = tty_write,
    .fd.poll = tty_poll,
    .fd.ioctl_size = tty_ioctl_size,
    .fd.ioctl = tty_ioctl,
};
