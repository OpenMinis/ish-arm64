// Named pipes (FIFOs): who has one open.
//
// The data goes through the FIFO node on the host, each open of which is a
// host descriptor of its own. What a read or write then does is the host's
// business and right on every host: end of file, EPIPE, data left for the
// next reader, sides that come and go, O_NONBLOCK of one open and not of
// another. Two things are not, and are done here:
//
// - Darwin never reports a FIFO's end of file through poll, select or
//   kqueue: after its last writer closes, read() returns 0 but no wait ever
//   wakes for it (pipes are fine). Everything that waits before it reads -
//   tokio, libuv, Go, Python's asyncio, websocat - then sits on `cmd < fifo`
//   for ever. So the opens of a node are counted, fifo_poll tells realfs_poll
//   what the host does not, and the last writer to go wakes the readers.
//
// - An open that waits for the other side cannot be left to the host as the
//   count has to be right when it returns. realfs_open never waits and
//   fifo_open does, as Linux does (fifo_open and wait_for_partner in its
//   fs/pipe.c): for an open of the other side to have happened, not for one
//   to be there. `echo x > fifo` can come and go before the reader it woke
//   runs again; the reader has its descriptor all along, so the data is
//   still there for it.
//
// (And a big write to one wakes no poll on Darwin: see realfs_write.)
//
// What is left: a read() that goes to sleep at the very moment the last
// writer closes can miss it on Darwin and sleep on. Any program there can see
// that, about once in ten thousand such closes on a busy machine.
//
// Only opens by guest processes count, all of them threads of this process.
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/fifo.h"
#include "fs/poll.h"
#include "util/list.h"
#include "util/sync.h"

struct fifo {
    struct list fifos;
    struct mount *mount;
    ino_t inode;
    struct list fds;                      // fd->fifo_fds of everything open on the node
    _Atomic unsigned readers, writers;    // of them, with read / write access (O_RDWR: both)
    _Atomic unsigned r_opens, w_opens;    // how many of each there have ever been
    cond_t cond;
};

// Taken before any lock of a poll (fifo_wake): fifo_poll, which is called
// with those held, does without.
static lock_t fifos_lock = LOCK_INITIALIZER;
static struct list fifos = LIST_INITIALIZER(fifos);

static bool fifo_reads(int flags) {
    return (flags & O_ACCMODE_) != O_WRONLY_;
}
static bool fifo_writes(int flags) {
    return (flags & O_ACCMODE_) != O_RDONLY_;
}

static struct fifo *fifo_find(struct mount *mount, ino_t inode) {
    struct fifo *f;
    list_for_each_entry(&fifos, f, fifos) {
        if (f->mount == mount && f->inode == inode)
            return f;
    }
    return NULL;
}

static struct fifo *fifo_new(struct mount *mount, ino_t inode) {
    struct fifo *f = calloc(1, sizeof(*f));
    if (f == NULL)
        return NULL;
    f->mount = mount;
    f->inode = inode;
    list_init(&f->fds);
    cond_init(&f->cond);
    list_add_tail(&fifos, &f->fifos);
    return f;
}

static int wait_for_partner(struct fifo *f, _Atomic unsigned *opens) {
    unsigned before = *opens;
    while (*opens == before) {
        int err = wait_for(&f->cond, &fifos_lock, NULL);
        if (err < 0 && *opens == before)
            return err;
    }
    return 0;
}

int fifo_open(struct fd *fd, int flags) {
    bool rd = fifo_reads(flags), wr = fifo_writes(flags);
    bool nonblock = flags & O_NONBLOCK_;

    lock(&fifos_lock);
    struct fifo *f = fifo_find(fd->mount, fd->open_stat.inode);
    if (nonblock && !rd && (f == NULL || f->readers == 0)) {
        unlock(&fifos_lock);
        return _ENXIO;
    }
    if (f == NULL)
        f = fifo_new(fd->mount, fd->open_stat.inode);
    if (f == NULL) {
        unlock(&fifos_lock);
        return _ENOMEM;
    }
    fd->fifo = f;
    list_add_tail(&f->fds, &fd->fifo_fds);
    if (rd) {
        f->readers++;
        f->r_opens++;
    }
    if (wr) {
        f->writers++;    // in this order: see fifo_poll
        f->w_opens++;
    }
    notify(&f->cond);

    int err = 0;
    if (f->writers == 0 && nonblock)
        fd->fifo_no_hup = f->w_opens;   // no hangup before a writer has been
    else if (f->writers == 0)
        err = wait_for_partner(f, &f->w_opens);
    else if (f->readers == 0)
        err = wait_for_partner(f, &f->r_opens);
    unlock(&fifos_lock);
    if (err < 0)
        return err;

    // realfs_open's O_NONBLOCK was for the open only: here it matters
    if (fd->host_nonblock_extra) {
        fcntl(fd->real_fd, F_SETFL, fcntl(fd->real_fd, F_GETFL) & ~O_NONBLOCK);
        fd->host_nonblock_extra = false;
    }
    return 0;
}

// One side has no descriptor left: tell those on the other. (At once, not
// with poll_wakeup_later: that keeps a descriptor open for as long as it
// takes, and the next to come would count on one the guest has closed.)
static void fifo_wake(struct fifo *f, int events) {
    struct fd *fd;
    list_for_each_entry(&f->fds, fd, fifo_fds)
        poll_wakeup(fd, events);
}

// The host's close and the count are one step for every other open and close
// here, and who is woken finds the end of file.
int fifo_close(struct fd *fd) {
    lock(&fifos_lock);
    int err = close(fd->real_fd) < 0 ? errno_map() : 0;
    struct fifo *f = fd->fifo;
    list_remove(&fd->fifo_fds);
    if (fifo_writes(fd->flags) && --f->writers == 0)
        fifo_wake(f, POLL_HUP);
    if (fifo_reads(fd->flags) && --f->readers == 0)
        fifo_wake(f, POLL_ERR);
    if (list_empty(&f->fds)) {
        list_remove(&f->fifos);
        cond_destroy(&f->cond);
        free(f);
    }
    unlock(&fifos_lock);
    return err;
}

int fifo_poll(struct fd *fd) {
    int types = 0;
    struct fifo *f = fd->fifo;
    // w_opens before writers: the first writer is not to look like one gone
    if (fifo_reads(fd->flags) && f->w_opens != fd->fifo_no_hup && f->writers == 0)
        types |= POLL_HUP;
    if (fifo_writes(fd->flags) && f->readers == 0)
        types |= POLL_ERR;
    return types;
}
