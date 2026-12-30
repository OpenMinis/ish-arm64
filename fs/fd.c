#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/resource.h"
#include "kernel/fs.h"
#include "fs/poll.h"
#include "fs/fd.h"
#include "fs/netfs.h"
#include "fs/inode.h"
#include "fs/notify.h"

struct fd *fd_create(const struct fd_ops *ops) {
    struct fd *fd = malloc(sizeof(struct fd));
    if (fd == NULL)
        return NULL;
    *fd = (struct fd) {};
    fd->ops = ops;
    fd->refcount = 1;
    fd->flags = 0;
    fd->host_nonblock_cache = -1;   // not read yet (fs/fd.h)
    fd->mount = NULL;
    fd->offset = 0;
    list_init(&fd->poll_fds);
    list_init(&fd->pidfd_links);
    lock_init(&fd->poll_lock);
    lock_init(&fd->lock);
    cond_init(&fd->cond);
    return fd;
}

struct fd *fd_retain(struct fd *fd) {
    fd->refcount++;
    return fd;
}

int fd_close(struct fd *fd) {
    int err = 0;
    if (--fd->refcount == 0) {
        if (inotify_active())
            inotify_fd_event(fd, (fd->flags & O_ACCMODE_) == O_RDONLY_ ? IN_CLOSE_NOWRITE_ : IN_CLOSE_WRITE_);
        poll_cleanup_fd(fd);
        if (fd->ops->close)
            err = fd->ops->close(fd);
        // see comment in close in kernel/fs.h
        if (fd->mount && fd->mount->fs->close && fd->mount->fs->close != fd->ops->close) {
            int new_err = fd->mount->fs->close(fd);
            if (new_err < 0)
                err = new_err;
        }

        if (fd->inode)
            inode_release(fd->inode);
        if (fd->place)
            vfsmount_release(fd->place);
        if (fd->mount)
            mount_release(fd->mount);
        free(fd->dir_path);
        free(fd->dir_pending);
        free(fd);
    }
    return err;
}

static int fdtable_resize(struct fdtable *table, unsigned size);

struct fdtable *fdtable_new(int size) {
    struct fdtable *fdt = malloc(sizeof(struct fdtable));
    if (fdt == NULL)
        return ERR_PTR(_ENOMEM);
    fdt->refcount = 1;
    fdt->orphans = 0;
    fdt->size = 0;
    fdt->files = NULL;
    fdt->cloexec = NULL;
    lock_init(&fdt->lock);
    int err = fdtable_resize(fdt, size);
    if (err < 0) {
        free(fdt);
        return ERR_PTR(err);
    }
    return fdt;
}

static int fdtable_close(struct fdtable *table, fd_t f);

// FIXME this looks like it has the classic refcount UAF
static void fdtable_release_locked(struct fdtable *table) {
    unsigned refs = --table->refcount;
    if (refs == table->orphans) // nobody, or nobody alive
        for (fd_t f = 0; (unsigned) f < table->size; f++)
            fdtable_close(table, f);
    if (refs != 0) {
        unlock(&table->lock);
        return;
    }
    free(table->files);
    free(table->cloexec);
    unlock(&table->lock);
    free(table);
}
void fdtable_release(struct fdtable *table) {
    lock(&table->lock);
    fdtable_release_locked(table);
}
void fdtable_release_orphan(struct fdtable *table) {
    lock(&table->lock);
    table->orphans--;
    fdtable_release_locked(table);
}
void fdtable_orphan(struct fdtable *table) {
    lock(&table->lock);
    if (++table->orphans == table->refcount)
        for (fd_t f = 0; (unsigned) f < table->size; f++)
            fdtable_close(table, f);
    unlock(&table->lock);
}

static int fdtable_resize(struct fdtable *table, unsigned size) {
    // currently the only legitimate use of this is to expand the table
    assert(size > table->size);

    struct fd **files = malloc(sizeof(struct fd *) * size);
    if (files == NULL)
        return _ENOMEM;
    memset(files, 0, sizeof(struct fd *) * size);
    if (table->files)
        memcpy(files, table->files, sizeof(struct fd *) * table->size);

    bits_t *cloexec = malloc(BITS_SIZE(size));
    if (cloexec == NULL) {
        free(files);
        return _ENOMEM;
    }
    memset(cloexec, 0, BITS_SIZE(size));
    if (table->cloexec)
        memcpy(cloexec, table->cloexec, BITS_SIZE(table->size));

    free(table->files);
    table->files = files;
    free(table->cloexec);
    table->cloexec = cloexec;
    table->size = size;
    return 0;
}

struct fdtable *fdtable_copy(struct fdtable *table) {
    lock(&table->lock);
    int size = table->size;
    struct fdtable *new_table = fdtable_new(size);
    if (IS_ERR(new_table)) {
        unlock(&table->lock);
        return new_table;
    }
    memcpy(new_table->files, table->files, sizeof(struct fd *) * size);
    for (fd_t f = 0; f < size; f++)
        if (new_table->files[f])
            new_table->files[f]->refcount++;
    memcpy(new_table->cloexec, table->cloexec, BITS_SIZE(size));
    unlock(&table->lock);
    return new_table;
}

// Gives current a table of its own if it shares one (CLONE_FILES), so that what
// it does to its descriptors next does not reach the tasks it shared it with.
int fdtable_unshare(void) {
    struct fdtable *shared = current->files;
    if (shared->refcount == 1)
        return 0;
    struct fdtable *own = fdtable_copy(shared);
    if (IS_ERR(own))
        return PTR_ERR(own);
    // /proc/<pid>/fd readers take general_lock to read task->files.
    lock(&current->general_lock);
    current->files = own;
    unlock(&current->general_lock);
    fdtable_release(shared);
    return 0;
}

static int fdtable_expand(struct fdtable *table, fd_t max) {
    if (max < 0)
        return _EBADF;
    unsigned size = (unsigned) max + 1;
    if (size > rlimit(RLIMIT_NOFILE_))
        return _EMFILE;
    if (table->size >= size)
        return 0;
    return fdtable_resize(table, size);
}

struct fd *fdtable_get(struct fdtable *table, fd_t f) {
    // table's own size: callers pass other tables too (procfs reads another
    // task's, do_exit closes its own after detaching it from current).
    if (f < 0 || (unsigned) f >= table->size)
        return NULL;
    return table->files[f];
}

struct fd *f_get(fd_t f) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, f);
    unlock(&current->files->lock);
    return fd;
}

// [T-ish-poll-member-race] f_get() plus a reference taken while files->lock
// is still held, so a concurrent close() of the number cannot free the fd
// while the caller uses it. Release with fd_close().
struct fd *f_get_retained(fd_t f) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, f);
    if (fd != NULL)
        fd_retain(fd);
    unlock(&current->files->lock);
    return fd;
}

// For reading, writing and the like: an O_PATH descriptor is a name, no open
// file, and EBADF to them.
struct fd *f_get_io_retained(fd_t f) {
    lock(&current->files->lock);
    struct fd *fd = fdtable_get(current->files, f);
    fd = fd != NULL && !(fd->flags & O_PATH_) ? fd_retain(fd) : NULL;
    unlock(&current->files->lock);
    return fd;
}

static fd_t f_install_start(struct fd *fd, fd_t start) {
    assert(start >= 0);
    struct fdtable *table = current->files;
    unsigned size = rlimit(RLIMIT_NOFILE_);
    if (size > table->size)
        size = table->size;

    fd_t f;
    for (f = start; (unsigned) f < size; f++)
        if (table->files[f] == NULL)
            break;
    if ((unsigned) f >= size) {
        int err = fdtable_expand(table, f);
        if (err < 0)
            f = err;
    }

    if (f >= 0) {
        table->files[f] = fd;
        bit_clear(f, table->cloexec);
    } else {
        fd_close(fd);
    }
    return f;
}

fd_t f_install(struct fd *fd, int flags) {
    lock(&current->files->lock);
    fd_t f = f_install_start(fd, 0);
    if (f >= 0) {
        if (flags & O_CLOEXEC_)
            bit_set(f, current->files->cloexec);
        if (flags & O_NONBLOCK_)
            fd_setflags(fd, fd_getflags(fd) | O_NONBLOCK_);   // keeping O_APPEND: it sets both
    }
    unlock(&current->files->lock);
    return f;
}

static int fdtable_close(struct fdtable *table, fd_t f) {
    struct fd *fd = fdtable_get(table, f);
    if (fd == NULL)
        return _EBADF;
    if (fd->inode != NULL) // temporary hack for files like sockets that right now don't have inodes but will eventually
        file_lock_remove_owned_by(fd, table);
    int err = fd_close(fd);
    table->files[f] = NULL;
    bit_clear(f, table->cloexec);
    return err;
}

int f_close(fd_t f) {
    struct fdtable *table = current->files;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    if (fd == NULL) {
        unlock(&table->lock);
        return _EBADF;
    }
    // Out of the table under the lock, closed without it, as Linux does: a
    // close can take long (a written file on a slow disk, a netfs upload),
    // and the process's other threads use their descriptors meanwhile.
    if (fd->inode != NULL)
        file_lock_remove_owned_by(fd, table);
    table->files[f] = NULL;
    bit_clear(f, table->cloexec);
    unlock(&table->lock);
    return fd_close(fd);
}

dword_t sys_close(fd_t f) {
    STRACE("close(%d)", f);
    return f_close(f);
}

void fdtable_do_cloexec(struct fdtable *table) {
    lock(&table->lock);
    for (fd_t f = 0; (unsigned) f < table->size; f++)
        if (bit_test(f, table->cloexec))
            fdtable_close(table, f);
    unlock(&table->lock);
}

#define F_DUPFD_ 0
#define F_GETFD_ 1
#define F_SETFD_ 2
#define F_GETFL_ 3
#define F_SETFL_ 4

#define F_GETLK_ 5
#define F_SETLK_ 6
#define F_SETLKW_ 7
#define F_SETOWN_ 8
#define F_GETOWN_ 9
#define F_GETLK64_ 12
#define F_SETLK64_ 13
#define F_SETLKW64_ 14

#define F_DUPFD_CLOEXEC_ 1030
#define F_SETPIPE_SZ_ 1031
#define F_GETPIPE_SZ_ 1032
#define PIPE_CAPACITY 65536

dword_t sys_dup(fd_t f) {
    STRACE("dup(%d)", f);
    struct fd *fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return f_install(fd, 0);
}

static int do_dup3(fd_t f, fd_t new_f, int_t flags) {
    if (new_f < 0 || (rlim_t_) new_f >= rlimit(RLIMIT_NOFILE_))
        return _EBADF;
    // All under the lock, as other threads open files at the same time: they
    // got the same number, or had the table resized under them.
    struct fdtable *table = current->files;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    int err = fd == NULL ? _EBADF : fdtable_expand(table, new_f);
    if (err < 0) {
        unlock(&table->lock);
        return err;
    }
    struct fd *old = table->files[new_f];
    if (old != NULL && old->inode != NULL)
        file_lock_remove_owned_by(old, table);
    table->files[new_f] = fd_retain(fd);
    if (flags & O_CLOEXEC_)
        bit_set(new_f, table->cloexec);
    else
        bit_clear(new_f, table->cloexec);
    unlock(&table->lock);
    if (old != NULL)
        fd_close(old);
    return new_f;
}
dword_t sys_dup3(fd_t f, fd_t new_f, int_t flags) {
    STRACE("dup3(%d, %d, %d)", f, new_f, flags);
    if (f == new_f || flags & ~O_CLOEXEC_)
        return _EINVAL;
    return do_dup3(f, new_f, flags);
}
dword_t sys_dup2(fd_t f, fd_t new_f) {
    STRACE("dup2(%d, %d)", f, new_f);
    if (f == new_f)
        return f_get(f) != NULL ? new_f : _EBADF;
    return do_dup3(f, new_f, 0);
}

int fd_getflags(struct fd *fd) {
    if (fd->ops->getflags)
        return fd->ops->getflags(fd);
    return fd->flags;
}

#define FD_ALLOWED_FLAGS (O_APPEND_ | O_NONBLOCK_ | O_ASYNC_)
int fd_setflags(struct fd *fd, int flags) {
    if (fd->ops->setflags)
        return fd->ops->setflags(fd, flags);
    fd->flags = (fd->flags & ~FD_ALLOWED_FLAGS) | (flags & FD_ALLOWED_FLAGS);
    return 0;
}

// [T-ish-flock-64bit-layout] The struct flock of F_GETLK/F_SETLK/F_SETLKW.
// A 32-bit guest has 32-bit offsets, packed. A 64-bit guest (arm64, x86_64)
// has only the one struct, laid out as C does: the 64-bit offsets start at
// 8, after padding, and pid is at 24. It was read as the 32-bit one, so a
// lock of byte N became one of bytes 0..N-1: SQLite's WAL locks bytes
// 120..127 of the -shm file one by one, every one of them overlapped every
// other, and codex's databases failed with SQLITE_BUSY and SQLITE_PROTOCOL
// ("locking protocol"), each after a 10 s busy wait.
#ifdef GUEST_64BIT
struct flock_native_ {
    word_t type;
    word_t whence;
    dword_t pad;
    qword_t start;
    qword_t len;
    dword_t pid;
    dword_t pad2;
} __attribute__((packed));
_Static_assert(sizeof(struct flock_native_) == 32, "64-bit struct flock");
#else
#define flock_native_ flock32_
#endif

static int flock_read_native(addr_t arg, struct flock_ *flock) {
    struct flock_native_ native;
    if (user_read(arg, &native, sizeof(native)))
        return _EFAULT;
    flock->type = native.type;
    flock->whence = native.whence;
    flock->start = (off_t_) native.start;
    flock->len = (off_t_) native.len;
    flock->pid = native.pid;
#ifndef GUEST_64BIT
    // 32-bit offsets are signed: SEEK_END/SEEK_CUR take negative starts
    flock->start = (int32_t) native.start;
    flock->len = (int32_t) native.len;
#endif
    return 0;
}

static int flock_write_native(addr_t arg, struct flock_ *flock) {
    struct flock_native_ native = {
        .type = flock->type,
        .whence = flock->whence,
        .start = flock->start,
        .len = flock->len,
        .pid = flock->pid,
    };
    return user_write(arg, &native, sizeof(native)) ? _EFAULT : 0;
}

static fd_t f_dup_from(fd_t f, addr_t start, bool cloexec) {
    if (start >= rlimit(RLIMIT_NOFILE_))
        return _EINVAL;
    struct fdtable *table = current->files;
    lock(&table->lock);
    struct fd *fd = fdtable_get(table, f);
    fd_t new_f = fd == NULL ? _EBADF : f_install_start(fd_retain(fd), (fd_t) start);
    if (new_f >= 0 && cloexec)
        bit_set(new_f, table->cloexec);
    unlock(&table->lock);
    return new_f;
}

dword_t sys_fcntl(fd_t f, dword_t cmd, addr_t arg) {
    struct fdtable *table = current->files;
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    struct flock_ flock;
    int err;
    switch (cmd) {
        case F_DUPFD_:
            STRACE("fcntl(%d, F_DUPFD, %d)", f, arg);
            return f_dup_from(f, arg, false);

        case F_DUPFD_CLOEXEC_:
            STRACE("fcntl(%d, F_DUPFD_CLOEXEC, %d)", f, arg);
            return f_dup_from(f, arg, true);

        // Every pipe is a host pipe, which takes this much however it is asked.
        case F_SETPIPE_SZ_:
            if (arg > PIPE_CAPACITY)
                return _EPERM;
            // fallthrough
        case F_GETPIPE_SZ_:
            STRACE("fcntl(%d, F_%sETPIPE_SZ, %d)", f, cmd == F_GETPIPE_SZ_ ? "G" : "S", arg);
            return S_ISFIFO(fd->type) || S_ISFIFO(fd->stat.mode) ? PIPE_CAPACITY : _EBADF;

        case F_GETFD_:
            STRACE("fcntl(%d, F_GETFD)", f);
            return bit_test(f, table->cloexec);
        case F_SETFD_:
            STRACE("fcntl(%d, F_SETFD, 0x%x)", f, arg);
            if (arg & 1)
                bit_set(f, table->cloexec);
            else
                bit_clear(f, table->cloexec);
            return 0;

        case F_GETFL_:
            STRACE("fcntl(%d, F_GETFL)", f);
            return fd_getflags(fd);
        case F_SETFL_:
            STRACE("fcntl(%d, F_SETFL, %#x)", f, arg);
            return fd_setflags(fd, arg);

        case F_GETLK_:
            STRACE("fcntl(%d, F_GETLK, %#x)", f, arg);
            err = flock_read_native(arg, &flock);
            if (err < 0)
                return err;
            err = fcntl_getlk(fd, &flock);
            if (err >= 0)
                err = flock_write_native(arg, &flock);
            return err;

        case F_GETLK64_:
            STRACE("fcntl(%d, F_GETLK64, %#x)", f, arg);
            if (user_read(arg, &flock, sizeof(flock)))
                return _EFAULT;
            err = fcntl_getlk(fd, &flock);
            if (err >= 0)
                if (user_write(arg, &flock, sizeof(flock)))
                    return _EFAULT;
            return err;

        case F_SETLK_:
        case F_SETLKW_:
            STRACE("fcntl(%d, F_SETLK%*s, %#x)", f, cmd == F_SETLKW_, "W", arg);
            err = flock_read_native(arg, &flock);
            if (err < 0)
                return err;
            return fcntl_setlk(fd, &flock, cmd == F_SETLKW_);

        case F_SETLK64_:
        case F_SETLKW64_:
            STRACE("fcntl(%d, F_SETLK%*s64, %#x)", f, cmd == F_SETLKW64_, "W", arg);
            if (user_read(arg, &flock, sizeof(flock)))
                return _EFAULT;
            return fcntl_setlk(fd, &flock, cmd == F_SETLKW64_);

        // nginx's master sets every worker channel FIOASYNC and F_SETOWN,
        // and gives up spawning workers if either fails. Accepted and
        // remembered; no signal follows (see struct fd.owner).
        case F_SETOWN_:
            STRACE("fcntl(%d, F_SETOWN, %d)", f, arg);
            fd->owner = (pid_t_) arg;
            return 0;
        case F_GETOWN_:
            STRACE("fcntl(%d, F_GETOWN)", f);
            return fd->owner;
        default:
            STRACE("fcntl(%d, %d)", f, cmd);
            return _EINVAL;
    }
}

dword_t sys_fcntl32(fd_t fd, dword_t cmd, addr_t arg) {
    switch (cmd) {
        case F_GETLK64_:
        case F_SETLK64_:
        case F_SETLKW64_:
            return _EINVAL;
    }
    return sys_fcntl(fd, cmd, arg);
}

// close_range(unsigned first, unsigned last, unsigned flags) — Linux 5.9+ syscall #436.
// Closes all open fds in [first, last]. Used by Anthropic claude-cli, openssh,
// systemd, etc.; without this, claude-cli loops on missing-syscall ENOSYS.
// The bounds are unsigned: "everything from 3 up" is last = ~0U.
#define CLOSE_RANGE_UNSHARE_ 0x02
#define CLOSE_RANGE_CLOEXEC_ 0x04
dword_t sys_close_range(uint32_t first, uint32_t last, uint32_t flags) {
    STRACE("close_range(%u, %u, 0x%x)", first, last, flags);
    if (flags & ~(CLOSE_RANGE_UNSHARE_ | CLOSE_RANGE_CLOEXEC_))
        return _EINVAL;
    if (first > last)
        return _EINVAL;
    if (flags & CLOSE_RANGE_UNSHARE_) {
        int err = fdtable_unshare();
        if (err < 0)
            return err;
    }
    struct fdtable *table = current->files;
    lock(&table->lock);
    for (uint32_t f = first; f <= last && f < table->size; f++) {
        if (table->files[f] == NULL)
            continue;
        if (flags & CLOSE_RANGE_CLOEXEC_)
            bit_set(f, table->cloexec);
        else
            fdtable_close(table, f);
    }
    unlock(&table->lock);
    return 0;  // Linux always returns 0 on success even if some close failed
}
