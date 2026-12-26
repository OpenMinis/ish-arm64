// Named pipes (FIFOs), carried by host pipes.
//
// Darwin never reports a FIFO's end of file through poll, select or kqueue:
// after its last writer closes, read() returns 0 but no wait ever wakes for
// it (pipes are fine). Everything that waits before it reads - tokio, libuv,
// Go, Python's asyncio, websocat - then sits on `cmd < fifo` for ever. So
// the FIFO node on the host only names the pipe: an open of it (realfs_open
// opens the node without waiting, generic_openat calls fifo_adopt) becomes
// an end of a host pipe shared by every opener of that node in this process
// - all guest processes are its threads - with Linux's open semantics done
// here: a reader waits for a writer and a writer for a reader, O_NONBLOCK
// makes the reader's open return at once and the writer's fail with ENXIO,
// O_RDWR never waits.
//
// A pipe lives once. Its write end is held here until the first writer has
// an end of it, so a reader that came first sees no end of file (as Linux:
// no hangup before a writer has been and gone), and dies with the last
// writer, which is the end of file Darwin would not report. Its read end
// is held until the last reader has gone, so writers then get EPIPE as on
// Linux. A later opener on a dead side starts a new pipe: descriptors still
// on the old one keep their end of file or EPIPE, where Linux would join
// them up again. The `while read x < fifo` and `cmd < fifo` idioms reopen.
//
// The ends are dup()s, so O_NONBLOCK set with fcntl on one reader's
// descriptor is seen by every reader of that pipe (Linux gives each open its
// own description).
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include "debug.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/fifo.h"
#include "util/list.h"
#include "util/sync.h"

// One life of a host pipe.
struct fifo_pipe {
    int r, w;            // the ends this object holds, -1 once that side is dead
    unsigned nr, nw;     // descriptors holding a dup of each end
    bool had_writer;
};

struct fifo {
    struct list fifos;
    struct mount *mount;
    ino_t inode;
    unsigned refs;              // descriptors open on this node
    unsigned readers, writers;  // of them, with read / write access (O_RDWR: both)
    struct fifo_pipe *cur;      // the pipe new openers join, NULL before the first
    cond_t cond;
};

static lock_t fifos_lock = LOCK_INITIALIZER;
static struct list fifos = LIST_INITIALIZER(fifos);

static struct fifo *fifo_get(struct mount *mount, ino_t inode) {
    struct fifo *f;
    list_for_each_entry(&fifos, f, fifos) {
        if (f->mount == mount && f->inode == inode)
            return f;
    }
    f = calloc(1, sizeof(*f));
    if (f == NULL)
        return NULL;
    f->mount = mount;
    f->inode = inode;
    cond_init(&f->cond);
    list_add_tail(&fifos, &f->fifos);
    return f;
}

static void fifo_put(struct fifo *f) {
    if (--f->refs > 0)
        return;
    struct fifo_pipe *p = f->cur;
    if (p != NULL) {
        // Only a pipe nobody took an end of can still be here: one made for
        // an open that failed after it.
        if (p->r != -1)
            close(p->r);
        if (p->w != -1)
            close(p->w);
        free(p);
    }
    list_remove(&f->fifos);
    cond_destroy(&f->cond);
    free(f);
}

// A descriptor's end of a pipe is gone: drop the hold of a side without
// descriptors, free a pipe with none left on either side.
static void fifo_pipe_drop(struct fifo *f, struct fifo_pipe *p, bool rd, bool wr) {
    if (rd && --p->nr == 0 && p->r != -1) {
        close(p->r);
        p->r = -1;
    }
    if (wr && --p->nw == 0 && p->w != -1) {
        close(p->w);
        p->w = -1;
    }
    if (p->nr == 0 && p->nw == 0) {
        if (p->r != -1)
            close(p->r);
        if (p->w != -1)
            close(p->w);
        if (f->cur == p)
            f->cur = NULL;
        free(p);
    }
}

// The pipe an opener with this access joins: the current one, if the sides
// it needs are alive, otherwise a new one.
static struct fifo_pipe *fifo_pipe_for(struct fifo *f, bool rd, bool wr) {
    struct fifo_pipe *p = f->cur;
    if (p != NULL && !(rd && p->r == -1) && !(wr && p->w == -1))
        return p;
    p = calloc(1, sizeof(*p));
    if (p == NULL)
        return NULL;
    int fds[2];
    if (pipe(fds) < 0) {
        free(p);
        return NULL;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    p->r = fds[0];
    p->w = fds[1];
    // The one it replaces stays with the descriptors that have its ends and
    // frees itself with the last of them (fifo_pipe_drop); it had an end
    // of it taken, or it would not be dead on a side.
    f->cur = p;
    return p;
}

int fifo_adopt(struct fd *fd, int flags) {
    int acc = flags & O_ACCMODE_;
    bool rd = acc != O_WRONLY_, wr = acc != O_RDONLY_;
    bool nonblock = flags & O_NONBLOCK_;

    lock(&fifos_lock);
    struct fifo *f = fifo_get(fd->mount, fd->open_stat.inode);
    if (f == NULL) {
        unlock(&fifos_lock);
        return _ENOMEM;
    }
    f->refs++;
    if (rd)
        f->readers++;
    if (wr)
        f->writers++;
    notify(&f->cond);

    int err = 0;
    if (rd && !wr && !nonblock) {
        while (f->writers == 0) {
            err = wait_for(&f->cond, &fifos_lock, NULL);
            if (err < 0)
                goto undo;
        }
    } else if (wr && !rd) {
        if (f->readers == 0 && nonblock) {
            err = _ENXIO;
            goto undo;
        }
        while (f->readers == 0) {
            err = wait_for(&f->cond, &fifos_lock, NULL);
            if (err < 0)
                goto undo;
        }
    }

    struct fifo_pipe *p = fifo_pipe_for(f, rd, wr);
    if (p == NULL) {
        err = _ENOMEM;
        goto undo;
    }
    int rfd = -1, wfd = -1;
    if (rd) {
        rfd = dup(p->r);
        if (rfd < 0) {
            err = errno_map();
            goto undo;
        }
    }
    if (wr) {
        wfd = dup(p->w);
        if (wfd < 0) {
            err = errno_map();
            if (rfd != -1)
                close(rfd);
            goto undo;
        }
    }
    if (nonblock) {
        if (rfd != -1)
            fcntl(rfd, F_SETFL, O_NONBLOCK);
        if (wfd != -1)
            fcntl(wfd, F_SETFL, O_NONBLOCK);
    }
    if (rd)
        p->nr++;
    if (wr) {
        p->nw++;
        p->had_writer = true;
    }
    unlock(&fifos_lock);

    // The host FIFO's own descriptor was only for the fstat: from here the
    // description is the pipe end (the write end too, for O_RDWR).
    close(fd->real_fd);
    fd->real_fd = rd ? rfd : wfd;
    fd->fifo_wfd = rd && wr ? wfd + 1 : 0;
    fd->fifo = f;
    fd->fifo_pipe = p;
    fd->host_nonblock_extra = false;
    STRACE(" fifo %s%s%s pipe %d/%d", rd ? "r" : "", wr ? "w" : "", nonblock ? " nonblock" : "", rfd, wfd);
    return 0;

undo:
    if (rd)
        f->readers--;
    if (wr)
        f->writers--;
    fifo_put(f);
    unlock(&fifos_lock);
    return err;
}

void fifo_release(struct fd *fd) {
    struct fifo *f = fd->fifo;
    int acc = fd->flags & O_ACCMODE_;
    bool rd = acc != O_WRONLY_, wr = acc != O_RDONLY_;
    if (fd->fifo_wfd != 0) {
        close(fd->fifo_wfd - 1);
        fd->fifo_wfd = 0;
    }
    lock(&fifos_lock);
    if (rd)
        f->readers--;
    if (wr)
        f->writers--;
    fifo_pipe_drop(f, fd->fifo_pipe, rd, wr);
    fd->fifo_pipe = NULL;
    fd->fifo = NULL;
    fifo_put(f);
    unlock(&fifos_lock);
}
