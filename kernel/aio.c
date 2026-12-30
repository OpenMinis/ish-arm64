// Linux AIO: io_setup, io_destroy, io_submit, io_cancel, io_getevents.
// Requests complete synchronously: io_submit does the reads and writes on
// the calling thread and queues the completion events; io_getevents hands
// them out and blocks for what other threads submit. InnoDB's native AIO
// (its io threads block in io_getevents while others submit), nginx (which
// probes io_setup at every worker start and logged [emerg] io_setup()
// failed, and serves with aio on), fio and other libaio users get the API
// instead of ENOSYS. The context id is the address of a readable guest
// page as on Linux: libaio reads the ring header there and, finding no
// AIO_RING_MAGIC, goes through the syscalls.
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/errno.h"
#include "kernel/memory.h"
#include "fs/fd.h"
#include "util/list.h"
#include "util/sync.h"

struct io_event_ {
    qword_t data;
    qword_t obj;
    sqword_t res;
    sqword_t res2;
};
struct iocb_ {
    qword_t data;
    dword_t key;
    sdword_t rw_flags;
    word_t lio_opcode;
    int16_t reqprio;
    dword_t fildes;
    qword_t buf;
    qword_t nbytes;
    sqword_t offset;
    qword_t reserved2;
    dword_t flags;
    dword_t resfd;
};
#define IOCB_CMD_PREAD_ 0
#define IOCB_CMD_PWRITE_ 1
#define IOCB_CMD_FSYNC_ 2
#define IOCB_CMD_FDSYNC_ 3
#define IOCB_CMD_NOOP_ 6
#define IOCB_CMD_PREADV_ 7
#define IOCB_CMD_PWRITEV_ 8
#define IOCB_FLAG_RESFD_ 1
#define AIO_MAX_BYTES (64u << 20)
#define AIO_MAX_EVENTS (1u << 16)

struct aio_slot {
    struct io_event_ ev;
    bool ready;
};
struct aio_ctx {
    struct list ctxs;       // aio_ctxs, under aio_lock
    bool listed;            // under aio_lock
    unsigned refs;          // under aio_lock
    addr_t id;              // the ring page
    struct mem *mem;        // the address space it belongs to
    unsigned nr_events;
    struct aio_slot *slots; // ring of completions, under lock
    unsigned head, count;
    lock_t lock;
    cond_t cond;
    bool dead;
};
static lock_t aio_lock = LOCK_INITIALIZER;
static struct list aio_ctxs;

static struct aio_ctx *aio_get(addr_t id) {
    struct aio_ctx *found = NULL;
    lock(&aio_lock);
    if (!list_null(&aio_ctxs)) {
        struct aio_ctx *ctx;
        list_for_each_entry(&aio_ctxs, ctx, ctxs) {
            if (ctx->id == id && ctx->mem == current->mem) {
                found = ctx;
                break;
            }
        }
    }
    if (found != NULL)
        found->refs++;
    unlock(&aio_lock);
    return found;
}

static void aio_free(struct aio_ctx *ctx) {
    free(ctx->slots);
    free(ctx);
}

static void aio_put(struct aio_ctx *ctx) {
    lock(&aio_lock);
    bool last = --ctx->refs == 0;
    unlock(&aio_lock);
    if (last)
        aio_free(ctx);
}

int_t sys_io_setup(dword_t nr_events, addr_t ctxp) {
    STRACE("io_setup(%u, %#x)", nr_events, ctxp);
    addr_t existing;
    if (user_get(ctxp, existing))
        return _EFAULT;
    if (existing != 0 || nr_events == 0 || nr_events > AIO_MAX_EVENTS)
        return _EINVAL;
    addr_t ring = sys_mmap2(0, PAGE_SIZE, P_READ | P_WRITE, 0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
    if ((sqword_t) ring < 0 && (sqword_t) ring >= -0xfff)
        return (int_t) ring;
    struct aio_ctx *ctx = calloc(1, sizeof(*ctx));
    struct aio_slot *slots = ctx == NULL ? NULL : calloc(nr_events, sizeof(*slots));
    if (slots == NULL) {
        free(ctx);
        sys_munmap(ring, PAGE_SIZE);
        return _ENOMEM;
    }
    ctx->id = ring;
    ctx->mem = current->mem;
    ctx->refs = 1;   // the list's
    ctx->listed = true;
    ctx->nr_events = nr_events;
    ctx->slots = slots;
    lock_init(&ctx->lock);
    cond_init(&ctx->cond);
    if (user_put(ctxp, ring)) {
        aio_free(ctx);
        sys_munmap(ring, PAGE_SIZE);
        return _EFAULT;
    }
    lock(&aio_lock);
    if (list_null(&aio_ctxs))
        list_init(&aio_ctxs);
    list_add_tail(&aio_ctxs, &ctx->ctxs);
    unlock(&aio_lock);
    return 0;
}

// Takes the context off the list and wakes its waiters; the caller holds a
// reference from aio_get and aio_lock.
static void aio_unlist(struct aio_ctx *ctx) {
    ctx->listed = false;
    list_remove(&ctx->ctxs);
    lock(&ctx->lock);
    ctx->dead = true;
    notify(&ctx->cond);
    unlock(&ctx->lock);
}

int_t sys_io_destroy(addr_t id) {
    STRACE("io_destroy(%#x)", id);
    struct aio_ctx *ctx = aio_get(id);
    if (ctx == NULL)
        return _EINVAL;
    lock(&aio_lock);
    bool listed = ctx->listed;
    if (listed) {
        aio_unlist(ctx);
        ctx->refs--;   // the list's
    }
    unlock(&aio_lock);
    if (listed)
        sys_munmap(id, PAGE_SIZE);
    aio_put(ctx);
    return listed ? 0 : _EINVAL;
}

// Every context of an address space that goes away.
void aio_release_mem(struct mem *mem) {
    lock(&aio_lock);
    if (!list_null(&aio_ctxs)) {
        struct aio_ctx *ctx, *tmp;
        list_for_each_entry_safe(&aio_ctxs, ctx, tmp, ctxs) {
            if (ctx->mem != mem)
                continue;
            aio_unlist(ctx);
            if (--ctx->refs == 0)
                aio_free(ctx);
        }
    }
    unlock(&aio_lock);
}

static sqword_t aio_rw(struct fd *fd, bool write, addr_t buf_addr, qword_t nbytes, sqword_t offset) {
    if (nbytes > AIO_MAX_BYTES)
        return _EINVAL;
    if (write ? fd->ops->pwrite == NULL : fd->ops->pread == NULL)
        return _ESPIPE;
    char *buf = malloc(nbytes > 0 ? nbytes : 1);
    if (buf == NULL)
        return _ENOMEM;
    sqword_t res;
    if (write) {
        if (user_read(buf_addr, buf, nbytes)) {
            free(buf);
            return _EFAULT;
        }
        lock(&fd->lock);
        res = fd->ops->pwrite(fd, buf, nbytes, offset);
        unlock(&fd->lock);
    } else {
        lock(&fd->lock);
        res = fd->ops->pread(fd, buf, nbytes, offset);
        unlock(&fd->lock);
        if (res > 0 && user_write(buf_addr, buf, res))
            res = _EFAULT;
    }
    free(buf);
    return res;
}

static sqword_t aio_rwv(struct fd *fd, bool write, addr_t iov_addr, qword_t iovcnt, sqword_t offset) {
    if (iovcnt > 1024)
        return _EINVAL;
    sqword_t total = 0;
    for (qword_t i = 0; i < iovcnt; i++) {
        struct iovec_ iov;
        if (user_get(iov_addr + i * sizeof(iov), iov))
            return total > 0 ? total : _EFAULT;
        if (iov.len == 0)
            continue;
        sqword_t n = aio_rw(fd, write, iov.base, iov.len, offset);
        if (n < 0)
            return total > 0 ? total : n;
        total += n;
        offset += n;
        if ((qword_t) n < iov.len)
            break;
    }
    return total;
}

static sqword_t aio_perform(const struct iocb_ *iocb) {
    FD_HELD fd = f_get_retained(iocb->fildes);
    if (fd == NULL)
        return _EBADF;
    switch (iocb->lio_opcode) {
        case IOCB_CMD_PREAD_:
            return aio_rw(fd, false, iocb->buf, iocb->nbytes, iocb->offset);
        case IOCB_CMD_PWRITE_:
            return aio_rw(fd, true, iocb->buf, iocb->nbytes, iocb->offset);
        case IOCB_CMD_PREADV_:
            return aio_rwv(fd, false, iocb->buf, iocb->nbytes, iocb->offset);
        case IOCB_CMD_PWRITEV_:
            return aio_rwv(fd, true, iocb->buf, iocb->nbytes, iocb->offset);
        case IOCB_CMD_FSYNC_:
        case IOCB_CMD_FDSYNC_: {
            if (fd->ops->fsync == NULL)
                return 0;
            lock(&fd->lock);
            int err = fd->ops->fsync(fd);
            unlock(&fd->lock);
            return err;
        }
        case IOCB_CMD_NOOP_:
            return 0;
    }
    return _EINVAL;
}

int_t sys_io_submit(addr_t id, sdword_t nr, addr_t iocbpp) {
    STRACE("io_submit(%#x, %d, %#x)", id, nr, iocbpp);
    if (nr < 0)
        return _EINVAL;
    struct aio_ctx *ctx = aio_get(id);
    if (ctx == NULL)
        return _EINVAL;
    int done = 0, err = 0;
    for (sdword_t i = 0; i < nr; i++) {
        addr_t iocb_addr;
        if (user_get(iocbpp + i * sizeof(addr_t), iocb_addr)) {
            err = _EFAULT;
            break;
        }
        struct iocb_ iocb;
        if (user_read(iocb_addr, &iocb, sizeof(iocb))) {
            err = _EFAULT;
            break;
        }
        if (iocb.reserved2 != 0 || (iocb.flags & ~(dword_t) IOCB_FLAG_RESFD_)) {
            err = _EINVAL;
            break;
        }
        FD_HELD resfd = NULL;
        if (iocb.flags & IOCB_FLAG_RESFD_) {
            resfd = f_get_retained(iocb.resfd);
            if (resfd == NULL || !fd_is_eventfd(resfd)) {
                err = _EINVAL;
                break;
            }
        }
        // The completion slot is reserved first: a full ring is EAGAIN
        // before any I/O is done, and completions come out in order.
        lock(&ctx->lock);
        if (ctx->dead) {
            unlock(&ctx->lock);
            err = _EINVAL;
            break;
        }
        if (ctx->count == ctx->nr_events) {
            unlock(&ctx->lock);
            err = _EAGAIN;
            break;
        }
        unsigned slot = (ctx->head + ctx->count) % ctx->nr_events;
        ctx->count++;
        ctx->slots[slot].ready = false;
        unlock(&ctx->lock);

        sqword_t res = aio_perform(&iocb);

        lock(&ctx->lock);
        ctx->slots[slot].ev = (struct io_event_) {.data = iocb.data, .obj = iocb_addr, .res = res, .res2 = 0};
        ctx->slots[slot].ready = true;
        notify(&ctx->cond);
        unlock(&ctx->lock);
        if (resfd != NULL) {
            uint64_t one = 1;
            resfd->ops->write(resfd, &one, sizeof(one));
        }
        done++;
    }
    aio_put(ctx);
    return done > 0 ? done : err;
}

int_t sys_io_cancel(addr_t id, addr_t iocb_addr, addr_t result_addr) {
    STRACE("io_cancel(%#x, %#x, %#x)", id, iocb_addr, result_addr);
    struct aio_ctx *ctx = aio_get(id);
    if (ctx == NULL)
        return _EINVAL;
    aio_put(ctx);
    return _EINVAL;   // every request has completed already: not found, as on Linux
}

int_t sys_io_getevents(addr_t id, sdword_t min_nr, sdword_t nr, addr_t events_addr, addr_t timeout_addr) {
    STRACE("io_getevents(%#x, %d, %d, %#x, %#x)", id, min_nr, nr, events_addr, timeout_addr);
    if (nr < 0 || min_nr < 0 || min_nr > nr)
        return _EINVAL;
    struct aio_ctx *ctx = aio_get(id);
    if (ctx == NULL)
        return _EINVAL;
    struct timespec timeout, *tp = NULL;
    if (timeout_addr != 0) {
        struct timespec_ t;
        if (user_get(timeout_addr, t)) {
            aio_put(ctx);
            return _EFAULT;
        }
        if ((sqword_t) t.sec < 0 || (sqword_t) t.nsec < 0 || (sqword_t) t.nsec >= 1000000000) {
            aio_put(ctx);
            return _EINVAL;
        }
        timeout.tv_sec = t.sec;
        timeout.tv_nsec = t.nsec;
        tp = &timeout;
    }
    int got = 0, err = 0;
    lock(&ctx->lock);
    for (;;) {
        while (got < nr && ctx->count > 0 && ctx->slots[ctx->head].ready) {
            struct io_event_ ev = ctx->slots[ctx->head].ev;
            ctx->head = (ctx->head + 1) % ctx->nr_events;
            ctx->count--;
            if (user_write(events_addr + got * sizeof(ev), &ev, sizeof(ev))) {
                err = _EFAULT;
                break;
            }
            got++;
        }
        if (err != 0 || got >= min_nr || ctx->dead)
            break;
        if (tp != NULL && tp->tv_sec == 0 && tp->tv_nsec == 0)
            break;
        int w = wait_for(&ctx->cond, &ctx->lock, tp);
        if (w == _EINTR) {
            if (got == 0)
                err = _EINTR;
            break;
        }
        if (w == _ETIMEDOUT)
            break;
    }
    unlock(&ctx->lock);
    aio_put(ctx);
    return got > 0 ? got : err;
}
