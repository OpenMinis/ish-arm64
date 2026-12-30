#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "debug.h"
#include "fs/fd.h"
#include "fs/pipenode.h"
#include "fs/inode.h"
#include "fs/poll.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

#define CAPACITY (64 << 10)
// A write of up to this many is never mixed with another one's (PIPE_BUF).
#define WHOLE (4 << 10)

struct pipe_node {
    lock_t lock;
    cond_t changed;
    unsigned readers, writers;  // that have it open
    unsigned reads, writes;     // that ever had: who waits for the other end also sees one that has left again
    size_t start, used;
    // Of the descriptors, for poll. Never taken with `lock`: poll asks for `lock` with its own locks held, and is woken with this one.
    lock_t ends_lock;
    struct list ends;
    char data[CAPACITY];
};

// fd->data
struct end {
    struct pipe_node *fifo;
    struct fd *fd;
    struct list ends;
    bool reads, writes;
    unsigned seen;              // `writes` when it was opened without a writer: nobody has hung up on it yet
};

static const struct fd_ops fifo_fdops;

static struct pipe_node *fifo_new(void) {
    struct pipe_node *fifo = malloc(sizeof(struct pipe_node));
    if (fifo == NULL)
        return NULL;
    memset(fifo, 0, offsetof(struct pipe_node, data));
    lock_init(&fifo->lock);
    lock_init(&fifo->ends_lock);
    cond_init(&fifo->changed);
    list_init(&fifo->ends);
    return fifo;
}

void pipe_node_free(struct pipe_node *fifo) {
    if (fifo == NULL)
        return;
    cond_destroy(&fifo->changed);
    free(fifo);
}

// After any change, without `lock`.
static void wake(struct pipe_node *fifo) {
    lock(&fifo->ends_lock);
    struct end *end;
    list_for_each_entry(&fifo->ends, end, ends)
        poll_wakeup(end->fd, POLL_READ | POLL_WRITE | POLL_ERR | POLL_HUP);
    unlock(&fifo->ends_lock);
}

// With `lock`. Everybody who polls is to be told after it.
static void uncount(struct end *end) {
    struct pipe_node *fifo = end->fifo;
    fifo->readers -= end->reads;
    fifo->writers -= end->writes;
    if (fifo->readers + fifo->writers == 0)
        fifo->used = 0;
    notify(&fifo->changed);
}

static void leave(struct end *end) {
    struct pipe_node *fifo = end->fifo;
    lock(&fifo->lock);
    uncount(end);
    unlock(&fifo->lock);
    wake(fifo);
    free(end);
}

int pipe_node_open(struct fd *fd, int flags) {
    lock(&fd->inode->lock);
    if (fd->inode->pipe == NULL)
        fd->inode->pipe = fifo_new();
    struct pipe_node *fifo = fd->inode->pipe;
    unlock(&fd->inode->lock);
    struct end *end = fifo == NULL ? NULL : malloc(sizeof(struct end));
    if (end == NULL)
        return _ENOMEM;
    bool waits = !(flags & O_NONBLOCK_);
    *end = (struct end) {.fifo = fifo, .fd = fd, .reads = !(flags & O_WRONLY_), .writes = flags & (O_WRONLY_ | O_RDWR_)};
    int err = 0;
    lock(&fifo->lock);
    if (!end->reads && !waits && fifo->readers == 0) {
        unlock(&fifo->lock);
        free(end);
        return _ENXIO;
    }
    fifo->readers += end->reads;
    fifo->reads += end->reads;
    fifo->writers += end->writes;
    fifo->writes += end->writes;
    notify(&fifo->changed);
    bool alone = end->reads ? fifo->writers == 0 : fifo->readers == 0;
    if (alone && waits) {
        unsigned *others = end->reads ? &fifo->writes : &fifo->reads, before = *others;
        while (err == 0 && *others == before)
            err = wait_for(&fifo->changed, &fifo->lock, NULL);
        // Somebody came, be there a signal, too, or not: who is told to try again may find them gone.
        if (*others != before)
            err = 0;
        alone = false;
    }
    end->seen = alone ? fifo->writes : fifo->writes - 1;
    // At once: an open of the other end in between would take this one for somebody who stays.
    if (err < 0)
        uncount(end);
    unlock(&fifo->lock);
    if (err < 0) {
        wake(fifo);
        free(end);
        return _EINTR;
    }
    lock(&fifo->ends_lock);
    list_add(&fifo->ends, &end->ends);
    unlock(&fifo->ends_lock);
    fd->data = end;
    fd->ops = &fifo_fdops;
    wake(fifo);
    return 0;
}

static int fifo_close(struct fd *fd) {
    struct end *end = fd->data;
    lock(&end->fifo->ends_lock);
    list_remove(&end->ends);
    unlock(&end->fifo->ends_lock);
    leave(end);
    return 0;
}

static ssize_t fifo_read(struct fd *fd, void *buf, size_t size) {
    struct end *end = fd->data;
    struct pipe_node *fifo = end->fifo;
    if (!end->reads)
        return _EBADF;
    if (size == 0)
        return 0;
    lock(&fifo->lock);
    while (fifo->used == 0) {
        int err = fifo->writers == 0 ? 0 : fd->flags & O_NONBLOCK_ ? _EAGAIN : wait_for(&fifo->changed, &fifo->lock, NULL) < 0 ? _EINTR : 1;
        if (err <= 0) {
            unlock(&fifo->lock);
            return err;
        }
    }
    if (size > fifo->used)
        size = fifo->used;
    size_t first = size < CAPACITY - fifo->start ? size : CAPACITY - fifo->start;
    memcpy(buf, fifo->data + fifo->start, first);
    memcpy((char *) buf + first, fifo->data, size - first);
    fifo->start = (fifo->start + size) % CAPACITY;
    fifo->used -= size;
    notify(&fifo->changed);
    unlock(&fifo->lock);
    wake(fifo);
    return (ssize_t) size;
}

static ssize_t fifo_write(struct fd *fd, const void *buf, size_t size) {
    struct end *end = fd->data;
    struct pipe_node *fifo = end->fifo;
    if (!end->writes)
        return _EBADF;
    size_t done = 0, told = 0;
    int err = 0;
    lock(&fifo->lock);
    while (done < size && err == 0) {
        size_t room = CAPACITY - fifo->used;
        if (fifo->readers == 0) {
            err = _EPIPE;
        } else if (room >= (size <= WHOLE ? size : 1)) {
            size_t n = size - done < room ? size - done : room, at = (fifo->start + fifo->used) % CAPACITY;
            size_t first = n < CAPACITY - at ? n : CAPACITY - at;
            memcpy(fifo->data + at, (const char *) buf + done, first);
            memcpy(fifo->data, (const char *) buf + done + first, n - first);
            fifo->used += n;
            done += n;
            notify(&fifo->changed);
        } else if (fd->flags & O_NONBLOCK_) {
            err = _EAGAIN;
        } else if (told < done) {
            // Those who poll are to read what is there, or there will never be room.
            told = done;
            unlock(&fifo->lock);
            wake(fifo);
            lock(&fifo->lock);
        } else if (wait_for(&fifo->changed, &fifo->lock, NULL) < 0) {
            err = _EINTR;
        }
    }
    unlock(&fifo->lock);
    if (told < done)
        wake(fifo);
    if (err == _EPIPE)
        send_signal(current, SIGPIPE_, SIGINFO_NIL);
    return done > 0 ? (ssize_t) done : err;
}

static int fifo_poll(struct fd *fd) {
    struct end *end = fd->data;
    struct pipe_node *fifo = end->fifo;
    int types = 0;
    lock(&fifo->lock);
    if (end->reads && fifo->used > 0)
        types |= POLL_READ;
    if (end->reads && fifo->writers == 0 && end->seen != fifo->writes)
        types |= POLL_HUP;
    if (end->writes && CAPACITY - fifo->used >= WHOLE)
        types |= POLL_WRITE;
    if (end->writes && fifo->readers == 0)
        types |= POLL_ERR;
    unlock(&fifo->lock);
    return types;
}

static ssize_t fifo_pread(struct fd *UNUSED(fd), void *UNUSED(buf), size_t UNUSED(size), off_t UNUSED(at)) { return _ESPIPE; }
static ssize_t fifo_pwrite(struct fd *UNUSED(fd), const void *UNUSED(buf), size_t UNUSED(size), off_t UNUSED(at)) { return _ESPIPE; }

static ssize_t fifo_ioctl_size(int cmd) { return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1; }

static int fifo_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    struct pipe_node *fifo = ((struct end *) fd->data)->fifo;
    lock(&fifo->lock);
    *(dword_t *) arg = (dword_t) fifo->used;
    unlock(&fifo->lock);
    return 0;
}

static const struct fd_ops fifo_fdops = {
    .close = fifo_close,
    .read = fifo_read,
    .write = fifo_write,
    .pread = fifo_pread,
    .pwrite = fifo_pwrite,
    .poll = fifo_poll,
    .ioctl_size = fifo_ioctl_size,
    .ioctl = fifo_ioctl,
};
