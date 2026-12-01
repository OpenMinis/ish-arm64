#if defined(__linux__)
#define _GNU_SOURCE   // O_PATH
#endif
#include <string.h>
#include "util/verbosetrace.h"
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/xattr.h>
#include <sys/file.h>
#ifndef _WIN32
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>
#endif
#include <sys/statvfs.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <poll.h>

#include "debug.h"
#include "misc.h"
#include "kernel/errno.h"
#include "kernel/calls.h"
#include "kernel/sctimes.h"
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/real.h"
#include "fs/fifo.h"
#include "fs/poll.h"
#include "kernel/sba.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#include "fs/tty.h"
#include "util/fchdir.h"
#include "util/hostfd.h"
#include "util/strl.h"
#include "platform/platform.h"

static int getpath(int fd, char *buf) {
#if defined(__linux__)
    char proc_fd[20];
    sprintf(proc_fd, "/proc/self/fd/%d", fd);
    ssize_t size = readlink(proc_fd, buf, MAX_PATH - 1);
    if (size >= 0)
        buf[size] = '\0';
    return size;
#elif defined(__APPLE__) || defined(_WIN32)
    return fcntl(fd, F_GETPATH, buf);
#endif
}

static int open_flags_real_from_fake(int flags) {
    int real_flags = 0;
    if (flags & O_RDONLY_) real_flags |= O_RDONLY;
    if (flags & O_WRONLY_) real_flags |= O_WRONLY;
    if (flags & O_RDWR_) real_flags |= O_RDWR;
    if (flags & O_CREAT_) real_flags |= O_CREAT;
    if (flags & O_EXCL_) real_flags |= O_EXCL;
    if (flags & O_TRUNC_) real_flags |= O_TRUNC;
    if (flags & O_APPEND_) real_flags |= O_APPEND;
    if (flags & O_NONBLOCK_) real_flags |= O_NONBLOCK;
    if (flags & O_NOFOLLOW_) real_flags |= O_NOFOLLOW;
    // generic_openat checks the type as well, but only after the open, and
    // that waits for the other end of a fifo: opendir() of one never returned
    if (flags & O_DIRECTORY_) real_flags |= O_DIRECTORY;
    /* O_PATH/O_DIRECT have no Darwin equivalent (F_NOCACHE is the closest to
     * O_DIRECT and is advisory), so they stay guest-side only. */
    // O_PATH only names the file: opening a fifo must not wait for its other
    // end, and with O_NOFOLLOW a symlink is opened itself.
    if (flags & O_PATH_) {
        real_flags = O_RDONLY | O_NONBLOCK;
        if (flags & O_NOFOLLOW_) {
#if defined(__APPLE__)
            real_flags |= O_SYMLINK;
#elif defined(__linux__)
            real_flags = O_PATH | O_NOFOLLOW;
#else
            real_flags |= O_NOFOLLOW;
#endif
        }
    }
    return real_flags;
}

static int open_flags_fake_from_real(int flags) {
    int fake_flags = 0;
    if (flags & O_RDONLY) fake_flags |= O_RDONLY_;
    if (flags & O_WRONLY) fake_flags |= O_WRONLY_;
    if (flags & O_RDWR) fake_flags |= O_RDWR_;
    if (flags & O_CREAT) fake_flags |= O_CREAT_;
    if (flags & O_EXCL) fake_flags |= O_EXCL_;
    if (flags & O_TRUNC) fake_flags |= O_TRUNC_;
    if (flags & O_APPEND) fake_flags |= O_APPEND_;
    if (flags & O_NONBLOCK) fake_flags |= O_NONBLOCK_;
    if (flags & O_NOFOLLOW) fake_flags |= O_NOFOLLOW_;
    return fake_flags;
}

// ==== Inside of the mounted folder ====
// The walk of a path has gone through all links, as the guest sees them. One
// that the host still finds on the way was put there since, and could lead to
// anything on the host: none is followed. Only fakefs has some in its folder
// that are for the host, to what the app shows there (fakefs_bind_mount()).
//
// Not on Windows yet: a folder's descriptor is a path in platform/windows, so
// what is opened by it goes all the way again.
#ifdef _WIN32
#define stays_inside(mount) false
#else
#define stays_inside(mount) ((mount)->fs == &realfs)
#endif

static bool has_steps(struct mount *mount, const char *rel) {
    return stays_inside(mount) && strchr(rel, '/') != NULL;
}

#if !defined(O_NOFOLLOW_ANY)
static int open_step_by_step(int root, const char *rel, int flags, int mode) {
    int folder = root;
    const char *slash;
    while (folder >= 0 && (slash = strchr(rel, '/')) != NULL) {
        char name[MAX_NAME + 1];
        size_t len = slash - rel;
        int next = -1;
        if (len >= sizeof(name)) {
            errno = ENAMETOOLONG;
        } else {
            memcpy(name, rel, len);
            name[len] = '\0';
            next = openat(folder, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        int err = errno;
        if (folder != root)
            close(folder);
        errno = err;
        folder = next;
        rel = slash + 1;
    }
    if (folder < 0)
        return -1;
    int fd = openat(folder, rel, flags | O_NOFOLLOW, mode);
    int err = errno;
    if (folder != root)
        close(folder);
    errno = err;
    return fd;
}
#endif

#if defined(O_NOFOLLOW_ANY)
static int open_no_links(int root, const char *rel, int flags, int mode) {
    return openat(root, rel, (flags & ~O_NOFOLLOW) | O_NOFOLLOW_ANY, mode);
}
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(PLATFORM_NT)
// (An app on Android is ended for a call that is not on its list.)
#ifndef SYS_openat2
#define SYS_openat2 437
#endif
#define RESOLVE_NO_SYMLINKS_ 4
static int open_no_links(int root, const char *rel, int flags, int mode) {
    struct { uint64_t flags, mode, resolve; } how = {.resolve = RESOLVE_NO_SYMLINKS_};
    // since Linux 5.6, and only where a sandbox lets it through
    static _Atomic int has_it;
    if (has_it == 0) {
        how.flags = O_PATH | O_CLOEXEC;
        int fd = syscall(SYS_openat2, root, ".", &how, sizeof(how));
        has_it = fd >= 0 ? 1 : -1;
        if (fd >= 0)
            close(fd);
    }
    if (has_it < 0)
        return open_step_by_step(root, rel, flags, mode);
    how.flags = (unsigned) flags | O_NOFOLLOW;
    how.mode = flags & O_CREAT ? mode & 07777 : 0;
    return syscall(SYS_openat2, root, rel, &how, sizeof(how));
}
#else
#define open_no_links open_step_by_step
#endif

static int host_open(struct mount *mount, const char *path, int flags, int mode) {
    if (!stays_inside(mount))
        return openat(mount->root_fd, fix_path(path), flags, mode);
    return open_no_links(mount->root_fd, fix_path(path), flags, mode);
}

// The folder that `path` is in, and *name: what it is called there. -1 and
// errno, or to be given back with folder_done(). What is done with the name
// must not follow it either: LINK_ITSELF.
static int folder_of(struct mount *mount, const char *path, const char **name) {
    const char *rel = *name = fix_path(path);
    if (!has_steps(mount, rel))
        return mount->root_fd;
    char folder[MAX_PATH];
    const char *slash = strrchr(rel, '/');
    memcpy(folder, rel, slash - rel);
    folder[slash - rel] = '\0';
    *name = slash + 1;
    return open_no_links(mount->root_fd, folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
}
static void folder_done(struct mount *mount, int folder) {
    int err = errno;
    if (folder >= 0 && folder != mount->root_fd)
        close(folder);
    errno = err;
}
#define LINK_ITSELF(mount) (stays_inside(mount) ? AT_SYMLINK_NOFOLLOW : 0)

static int host_stat(struct mount *mount, const char *path, struct stat *stat) {
    const char *name = fix_path(path);
#if defined(AT_SYMLINK_NOFOLLOW_ANY)
    static _Atomic bool unknown;    // to an older system
    if (has_steps(mount, name) && !unknown) {
        int err = fstatat(mount->root_fd, name, stat, AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY);
        if (err >= 0 || errno != EINVAL)
            return err;
        unknown = true;
    }
#endif
    int folder = folder_of(mount, path, &name);
    if (folder < 0)
        return -1;
    int err = fstatat(folder, name, stat, AT_SYMLINK_NOFOLLOW);
    folder_done(mount, folder);
    return err;
}

static int host_chmod(struct mount *mount, int folder, const char *name, mode_t mode) {
#if defined(__linux__)
    // Linux has no chmod() that does not follow a link, but a name for the file
    // itself, once it is open.
    if (stays_inside(mount)) {
        int fd = openat(folder, name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return -1;
        struct stat stat;
        char self[32];
        snprintf(self, sizeof(self), "/proc/self/fd/%d", fd);
        int err = fstat(fd, &stat);
        if (err >= 0 && S_ISLNK(stat.st_mode)) {
            errno = EOPNOTSUPP;
            err = -1;
        }
        if (err >= 0)
            err = chmod(self, mode);
        int saved = errno;
        close(fd);
        errno = saved;
        return err;
    }
#endif
    return fchmodat(folder, name, mode, LINK_ITSELF(mount));
}

// Map well-known /dev paths to device numbers. Returns 0 if not recognized.
static dev_t_ realfs_devnum_for_path(const char *path) {
    if (strncmp(path, "/dev/", 5) != 0)
        return 0;
    const char *devname = path + 5;
    if (strcmp(devname, "null") == 0)
        return dev_make(MEM_MAJOR, DEV_NULL_MINOR);
    if (strcmp(devname, "zero") == 0)
        return dev_make(MEM_MAJOR, DEV_ZERO_MINOR);
    if (strcmp(devname, "full") == 0)
        return dev_make(MEM_MAJOR, DEV_FULL_MINOR);
    if (strcmp(devname, "random") == 0)
        return dev_make(MEM_MAJOR, DEV_RANDOM_MINOR);
    if (strcmp(devname, "urandom") == 0)
        return dev_make(MEM_MAJOR, DEV_URANDOM_MINOR);
    if (strcmp(devname, "tty") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_TTY_MINOR);
    if (strcmp(devname, "console") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_CONSOLE_MINOR);
    if (strcmp(devname, "ptmx") == 0)
        return dev_make(TTY_ALTERNATE_MAJOR, DEV_PTMX_MINOR);
    return 0;
}

struct fd *realfs_open(struct mount *mount, const char *path, int flags, int mode) {
    int real_flags = open_flags_real_from_fake(flags) | O_CLOEXEC;
    // A FIFO node must not make the open wait for its other side:
    // generic_openat does that (fifo_open), as Linux does and with every
    // open counted. Nothing else notices O_NONBLOCK on an open
    // (regular files and directories ignore it) and realfs_getflags hides
    // it until the guest's own F_SETFL.
    bool nonblock_extra = !(flags & (O_NONBLOCK_ | O_PATH_));
    if (nonblock_extra)
        real_flags |= O_NONBLOCK;
    struct sct_mark sct_m;
    bool sct = sctimes_enabled();
    if (sct)
        sctimes_begin(&sct_m);
    int fd_no = host_open(mount, path, real_flags, mode);
    // ENXIO: a FIFO opened for writing with no reader on the host side (or
    // a device nobody drives, which generic_openat sorts out). With a reader
    // there for as long as it takes, the open goes through; fifo_open then
    // waits for a real one.
    if (fd_no < 0 && errno == ENXIO && nonblock_extra) {
        int reader = host_open(mount, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
        if (reader >= 0) {
            fd_no = host_open(mount, path, real_flags, mode);
            int err = errno;
            close(reader);
            errno = err;
        }
    }
    if (sct)
        sctimes_end(&sct_m, SCT_HOST_OPEN);
    if (fd_no < 0)
        return ERR_PTR(errno_map());
    struct fd *fd = fd_create(&realfs_fdops);
    fd->real_fd = fd_no;
    fd->host_nonblock_extra = nonblock_extra;
    fd->dir = NULL;

    /* Bind-mount change tracker: any open that may modify the file fires an
     * upsert event. The hook is intentionally agnostic about path layout —
     * we just emit whatever path realfs received. The Swift consumer
     * decides whether the path is one it cares about. */
    if (flags & (O_CREAT_ | O_TRUNC_ | O_WRONLY_ | O_RDWR_ | O_APPEND_)) {
        fakefs_record_change(path, FAKEFS_CHANGE_OP_WRITE);
    }
    return fd;
}

// Closing a host file that was written costs what the host spends on it:
// APFS pushes the file's dirty pages at close, 20 us on an internal disk and
// 80-280 us on an external one, against 0.5 us for a file only read (and
// 0.5 us for Linux). A build writing thousands of files spent a fifth of
// its host CPU there, in the guest's thread. The guest only needs the
// descriptor gone: the host close happens on a thread of its own, a bounded
// queue behind it (full: close here, as before). Nothing the guest can
// observe depends on when the host closes a regular file it wrote: the
// data is in the host's cache either way, flocks go with the proxy above.
#define ACLOSE_MAX 1024
static pthread_mutex_t aclose_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t aclose_cond = PTHREAD_COND_INITIALIZER;
static int aclose_queue[ACLOSE_MAX];
static unsigned aclose_n;
static bool aclose_thread_on;

static void *aclose_thread(void *arg) {
    (void) arg;
    pthread_mutex_lock(&aclose_lock);
    for (;;) {
        while (aclose_n == 0)
            pthread_cond_wait(&aclose_cond, &aclose_lock);
        int fds[64];
        unsigned n = aclose_n < 64 ? aclose_n : 64;
        memcpy(fds, &aclose_queue[aclose_n - n], n * sizeof(int));
        aclose_n -= n;
        pthread_mutex_unlock(&aclose_lock);
        for (unsigned i = 0; i < n; i++)
            close(fds[i]);
        pthread_mutex_lock(&aclose_lock);
    }
    return NULL;
}

static bool aclose_defer(int fd) {
    pthread_mutex_lock(&aclose_lock);
    if (!aclose_thread_on) {
        pthread_t t;
        aclose_thread_on = pthread_create(&t, NULL, aclose_thread, NULL) == 0;
        if (aclose_thread_on)
            pthread_detach(t);
    }
    bool queued = aclose_thread_on && aclose_n < ACLOSE_MAX;
    if (queued) {
        aclose_queue[aclose_n++] = fd;
        pthread_cond_signal(&aclose_cond);
    }
    pthread_mutex_unlock(&aclose_lock);
    return queued;
}

int realfs_close(struct fd *fd) {
    if (fd->dir != NULL)
        closedir(fd->dir);
    int proxy = atomic_load(&fd->flock_proxy);
    if (proxy != 0)
        close(proxy - 1);   // drops this description's flock, like closing the file would
    if (fd->type == S_IFREG && (fd->flags & O_ACCMODE_) != O_RDONLY_ && aclose_defer(fd->real_fd))
        return 0;
    if (fd->fifo != NULL)
        return fifo_close(fd);
    int err = close(fd->real_fd);
    if (err < 0)
        return errno_map();
    return 0;
}

static void copy_stat(struct statbuf *fake_stat, struct stat *real_stat) {
    fake_stat->dev = dev_fake_from_real(real_stat->st_dev);
    fake_stat->inode = real_stat->st_ino;
    fake_stat->mode = real_stat->st_mode;
    fake_stat->nlink = real_stat->st_nlink;
    fake_stat->uid = real_stat->st_uid;
    fake_stat->gid = real_stat->st_gid;
    fake_stat->rdev = dev_fake_from_real(real_stat->st_rdev);
    fake_stat->size = real_stat->st_size;
    fake_stat->blksize = real_stat->st_blksize;
    fake_stat->blocks = real_stat->st_blocks;
    fake_stat->atime = real_stat->st_atime;
    fake_stat->mtime = real_stat->st_mtime;
    fake_stat->ctime = real_stat->st_ctime;
#if __APPLE__
#define TIMESPEC(x) st_##x##timespec
#elif __linux__ || defined(_WIN32)
#define TIMESPEC(x) st_##x##tim
#endif
    fake_stat->atime_nsec = real_stat->TIMESPEC(a).tv_nsec;
    fake_stat->mtime_nsec = real_stat->TIMESPEC(m).tv_nsec;
    fake_stat->ctime_nsec = real_stat->TIMESPEC(c).tv_nsec;
#undef TIMESPEC
}

int realfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    struct stat real_stat;
    if (host_stat(mount, path, &real_stat) < 0)
        return errno_map();
    copy_stat(fake_stat, &real_stat);
    // Override mode/rdev for well-known device paths backed by placeholder files
    dev_t_ devnum = realfs_devnum_for_path(path);
    if (devnum != 0) {
        fake_stat->mode = S_IFCHR | 0666;
        fake_stat->rdev = devnum;
    }
    return 0;
}

int realfs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    struct stat real_stat;
    if (fstat(fd->real_fd, &real_stat) < 0)
        return errno_map();
    copy_stat(fake_stat, &real_stat);
    return 0;
}

// The SIGUSR1 that delivers a guest signal interrupts a blocking host read
// or write with EINTR. Retrying then swallows the signal: a reader blocked on
// an idle pipe ignored SIGKILL, and every .NET process exit waited out the
// exit_group safety valve for its debugger thread. Give up when a guest
// signal is pending (read/write restart under SA_RESTART); retry otherwise.
bool realfs_eintr_retry(void) {
    if (current == NULL || current->sighand == NULL)
        return true;
    int saved_errno = errno;   // callers still test and map errno
    lock(&current->sighand->lock);
    bool pending = !!(current->pending & ~current->blocked);
    unlock(&current->sighand->lock);
    errno = saved_errno;
    return !pending;
}

// A host read cut short by EINTR with a guest signal pending. Linux looks
// for data before it looks for signals, so a pipe or socket that already has
// bytes (or its EOF) returns them: a writer that writes and then exits must
// not have its SIGCHLD turn the reader's read into EINTR. Only reads that
// cannot block are tried. Returns the read's result, or -1 with errno EINTR
// when nothing is ready.
ssize_t realfs_read_ready(int real_fd, void *buf, size_t bufsize) {
    int avail = 0;
    if (ioctl(real_fd, FIONREAD, &avail) == 0 && avail > 0)
        return read(real_fd, buf, bufsize < (size_t) avail ? bufsize : (size_t) avail);
    struct pollfd p = {.fd = real_fd, .events = POLLIN};
    if (avail == 0 && poll(&p, 1, 0) == 1 && (p.revents & POLLHUP))
        return 0;
    errno = EINTR;
    return -1;
}

ssize_t realfs_read(struct fd *fd, void *buf, size_t bufsize) {
    ssize_t res;
    do {
        res = read(fd->real_fd, buf, bufsize);
    } while (res < 0 && errno == EINTR && realfs_eintr_retry());
    if (res < 0 && errno == EINTR)
        res = realfs_read_ready(fd->real_fd, buf, bufsize);
    if (res < 0)
        return errno_map();
    return res;
}

ssize_t realfs_write(struct fd *fd, const void *buf, size_t bufsize) {
    // More than a FIFO holds goes in piece by piece. In one go Darwin wakes
    // no poll or kevent while the writer still has some left, and the writer
    // sleeps until somebody reads: each waited for the other.
    size_t most = fd->fifo != NULL ? FIFO_WRITE_MAX : bufsize, done = 0;
    ssize_t res;
    do {
        size_t size = bufsize - done < most ? bufsize - done : most;
        do {
            res = write(fd->real_fd, (const char *) buf + done, size);
        } while (res < 0 && errno == EINTR && realfs_eintr_retry());
        if (res < 0)
            return done > 0 ? (ssize_t) done : errno_map();
        done += res;
        if ((size_t) res < size)
            break;
    } while (done < bufsize);
    return done;
}

ssize_t realfs_pread(struct fd *fd, void *buf, size_t bufsize, off_t off) {
    ssize_t res;
    do {
        res = pread(fd->real_fd, buf, bufsize, off);
    } while (res < 0 && errno == EINTR);
    if (res < 0)
        return errno_map();
    return res;
}

ssize_t realfs_pwrite(struct fd *fd, const void *buf, size_t bufsize, off_t off) {
    ssize_t res;
    do {
        res = pwrite(fd->real_fd, buf, bufsize, off);
    } while (res < 0 && errno == EINTR);
    if (res < 0)
        return errno_map();
    return res;
}

void realfs_opendir(struct fd *fd) {
    if (fd->dir == NULL) {
        int dirfd = host_dup(fd->real_fd);
        if (dirfd < 0) return;
        fd->dir = fdopendir(dirfd);
        if (fd->dir == NULL) {
            // fdopendir failed (fd may not be a directory, or was closed).
            // Close the dup'd fd and leave fd->dir NULL for callers to handle.
            close(dirfd);
        }
    }
}

int realfs_readdir(struct fd *fd, struct dir_entry *entry) {
    realfs_opendir(fd);
    if (fd->dir == NULL) return _EIO;
    // Darwin filenames (APFS/HFS+) can be up to 255 UTF-16 units, which in
    // UTF-8 may exceed Linux NAME_MAX (255 bytes). An unchecked strcpy into
    // entry->name[NAME_MAX + 1] smashes the caller's stack-allocated
    // dir_entry (see sys_getdents64 in fs/dir.c) and trips __stack_chk_fail.
    // Skip any entry whose name doesn't fit so the guest can continue walking.
    for (;;) {
        errno = 0;
        struct dirent *dirent = readdir(fd->dir);
        if (dirent == NULL) {
            if (errno != 0)
                return errno_map();
            return 0;
        }
        size_t namelen = strlen(dirent->d_name);
        if (namelen > NAME_MAX) {
            FIXME("realfs_readdir: skipping entry with name longer than NAME_MAX (%zu bytes)", namelen);
            continue;
        }
        entry->inode = dirent->d_ino;
        memcpy(entry->name, dirent->d_name, namelen + 1);
        fd->dir_pos++;
        return 1;
    }
}

// The cookie is the count of entries read so far: telldir(3) on macOS
// appends to a list and searches it, which cost getdents a tenth of a
// directory listing; seeking to a count rewinds and reads that many, which
// only a seekdir() or lseek() on a directory does.
unsigned long realfs_telldir(struct fd *fd) {
    return fd->dir_pos;
}

void realfs_seekdir(struct fd *fd, unsigned long ptr) {
    realfs_opendir(fd);
    if (fd->dir == NULL) return;
    free(fd->dir_pending);
    fd->dir_pending = NULL;
    if (ptr == fd->dir_pos)
        return;
    rewinddir(fd->dir);
    fd->dir_pos = 0;
    while (fd->dir_pos < ptr) {
        errno = 0;
        if (readdir(fd->dir) == NULL)
            break;
        fd->dir_pos++;
    }
}

off_t realfs_lseek(struct fd *fd, off_t offset, int whence) {
    if (fd->dir != NULL && whence == LSEEK_SET) {
        realfs_seekdir(fd, offset);
        return offset;
    }

    if (whence == LSEEK_SET)
        whence = SEEK_SET;
    else if (whence == LSEEK_CUR)
        whence = SEEK_CUR;
    else if (whence == LSEEK_END)
        whence = SEEK_END;
    else
        return _EINVAL;
    off_t res = lseek(fd->real_fd, offset, whence);
    if (res < 0)
        return errno_map();
    return res;
}

#if defined(__APPLE__)
// What poll() says of a socket when the other side has ended, or this one has.
// Darwin builds it on kqueue and reports POLLHUP as soon as one direction is at its
// end, without POLLOUT, and POLLPRI with it. On Linux the end of what comes in is
// POLLIN and POLLRDHUP, and POLLHUP means that both directions are.
enum { TCP_IS_ESTABLISHED = 4, TCP_IS_CLOSE_WAIT = 5 };    // tcp_fsm.h, which iOS has not
static int socket_ends(struct fd *fd, const struct sockaddr_storage *name) {
    struct pollfd r = {.fd = fd->real_fd, .events = POLLIN};
    struct pollfd w = {.fd = fd->real_fd, .events = POLLOUT};
    if (poll(&r, 1, 0) < 0)
        r.revents = 0;
    if (poll(&w, 1, 0) < 0)
        w.revents = 0;
    bool no_more_in = r.revents & POLLHUP, no_more_out = w.revents & POLLHUP;
    // Of a TCP socket whose other side has ended, the way out never looks shut: ask TCP
    // itself. Before it has a connection, and after one, it is closed.
    if (name->ss_family == AF_INET || name->ss_family == AF_INET6) {
        struct tcp_connection_info info;
        socklen_t len = sizeof(info);
        if (getsockopt(fd->real_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &len) == 0)
            no_more_out = info.tcpi_state != TCP_IS_ESTABLISHED && info.tcpi_state != TCP_IS_CLOSE_WAIT;
        else
            no_more_out = true;
    }
    int events = (r.revents & (POLLIN | POLLERR)) | (w.revents & (POLLOUT | POLLERR));
    if (no_more_in)
        events |= POLLIN | POLL_RDHUP;
    if (no_more_out)
        events |= POLLOUT; // a write fails at once (EPIPE)
    if (no_more_in && no_more_out)
        events |= POLLHUP;
    return events;
}
#endif

int realfs_poll(struct fd *fd) {
    // Files and folders never make anyone wait. Darwin says nothing of a folder.
    if (S_ISDIR(fd->type))
        return POLL_READ | POLL_WRITE;
    struct pollfd p = {.fd = fd->real_fd, .events = POLLPRI};
#if defined(__linux__)
    p.events |= POLL_RDHUP;
#endif
    // prevent POLLNVAL
    int flags = fcntl(fd->real_fd, F_GETFL, 0);
    if ((flags & O_ACCMODE) != O_WRONLY)
        p.events |= POLLIN;
    if ((flags & O_ACCMODE) != O_RDONLY)
        p.events |= POLLOUT;
    // The other side of a FIFO, which Darwin does not report. Asked before the
    // host is: what a writer left before it went has to be seen with it.
    int gone = fd->fifo != NULL ? fifo_poll(fd) : 0;
    int res = poll(&p, 1, 0);
    if (gone != 0) {
        p.revents = (res > 0 ? p.revents : 0) | gone;
        res = 1;
    }
    if (res <= 0)
        return 0;

    // An empty pipe whose writers are gone is POLLIN|POLLHUP on Darwin and
    // Windows but only POLLHUP on Linux. CoreCLR's PAL worker waits for
    // exactly that bare POLLHUP at shutdown; given POLLIN it spun in ppoll
    // until the 2 s shutdown timeout, on every .NET process exit.
    if ((p.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP)) {
        struct stat st;
        int avail;
        if (fstat(fd->real_fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
                ioctl(fd->real_fd, FIONREAD, &avail) == 0 && avail == 0)
            p.revents &= ~POLLIN;
    }

#if defined(__APPLE__)
    // this is the "WTF is apple smoking" section

    if (p.revents & POLLHUP) {
        struct sockaddr_storage name = {0};
        socklen_t name_len = sizeof(name);
        if (getsockname(fd->real_fd, (struct sockaddr *) &name, &name_len) == 0)
            return socket_ends(fd, &name);
        // The end of a pipe that nobody reads is an error on Linux, and can be written:
        // that fails at once. The end that is read never can be.
        if ((flags & O_ACCMODE) == O_WRONLY)
            p.revents = (p.revents & ~POLLHUP) | POLLERR | POLLOUT;
        else if ((flags & O_ACCMODE) == O_RDWR)
            p.revents |= POLLOUT;
    }
    // An empty pipe whose writers are gone is POLLIN|POLLHUP here but only
    // POLLHUP on Linux. CoreCLR's PAL worker waits for exactly that bare
    // POLLHUP at shutdown; given POLLIN it spun in ppoll until the 2 s
    // shutdown timeout, on every .NET process exit.
    if ((p.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP)) {
        struct stat st;
        int avail;
        if (fstat(fd->real_fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
                ioctl(fd->real_fd, FIONREAD, &avail) == 0 && avail == 0)
            p.revents &= ~POLLIN;
    }
    // apparently you can sometimes get POLLPRI on a pipe??? please ignore how much of a mess this condition is
    if (is_adhoc_fd(fd) && S_ISFIFO(fd->stat.mode))
        p.revents &= ~POLLPRI;

    if (p.revents & POLLNVAL) {
        printk_first(16, "pollnval %d flags %d events %d revents %d\n", fd->real_fd, flags, p.events, p.revents);
        // Seriously, fuck Darwin. I just want to poll on POLLIN|POLLOUT|POLLPRI.
        // But if there's almost any kind of error, you just get POLLNVAL back,
        // and no information about the bits that are in fact set. So ask for each
        // separately and ignore a POLLNVAL.
        // This is no longer atomic but I don't really know what to do about that.
        int events = 0;
        static const int pollbits[] = {POLLIN, POLLOUT, POLLPRI};
        for (unsigned i = 0; i < sizeof(pollbits)/sizeof(pollbits[0]); i++) {
            p.events = pollbits[i];
            if (poll(&p, 1, 0) > 0 && !(p.revents & POLLNVAL))
                events |= p.revents;
        }
        assert(!(events & POLLNVAL));
        return events;
    }
#endif

    assert(!(p.revents & POLLNVAL));
    return p.revents;
}

static int map_host_file(struct fd *fd, int real_fd, off_t base, off_t size, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);
int realfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
#ifdef FASTMEM
    // A private mapping is a copy in the guest window, where translated code
    // reaches it without a check, read in as it is used.
    if (!(flags & MMAP_SHARED)) {
        int err = pt_map_window(mem, start, pages, prot, fd, offset);
        if (err <= 0)
            return err;
    }
#endif
    struct stat st;
    return map_host_file(fd, fd->real_fd, 0, fstat(fd->real_fd, &st) == 0 ? st.st_size : -1, mem, start, pages, offset, prot, flags);
}

int realfs_map(int real_fd, off_t base, off_t size, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    return map_host_file(NULL, real_fd, base, size, mem, start, pages, offset, prot, flags);
}

// size: of the file, which begins at base in real_fd; -1: not known. fd: the guest's, or NULL when real_fd is not it.
static int map_host_file(struct fd *fd, int real_fd, off_t base, off_t size, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    int mmap_flags = 0;
    if (flags & MMAP_PRIVATE) mmap_flags |= MAP_PRIVATE;
    if (flags & MMAP_SHARED) mmap_flags |= MAP_SHARED;
    int mmap_prot = PROT_READ;
    if (prot & P_WRITE) mmap_prot |= PROT_WRITE;

#if ISH_SBA
    // Shadow-backed address space (kernel/sba.h): a private mapping lives in
    // the shadow, where native code reaches it directly. Where the guest
    // address and the file offset agree modulo the host page (ELF segments
    // placed by pt_find_hole() do), the whole host pages are a host mapping
    // of the file; the rest is read in.
    if (!(flags & MMAP_SHARED)) {
        struct sba_region *sba = NULL;
        char *memory = sba_place(mem, start, pages);
        if (memory != NULL) {
            uint64_t len = (uint64_t) pages * PAGE_SIZE, file = 0;
            if (size > offset)
                file = (uint64_t) size - (uint64_t) offset;
            if (file > len)
                file = len;
            uint64_t lo = 0, hi = 0;   // [lo, hi): mapped from the file
            uintptr_t at = (uintptr_t) memory;
            if (((at - (uint64_t) (base + offset)) & (real_page_size - 1)) == 0) {
                lo = ((at + real_page_size - 1) & ~(uintptr_t) (real_page_size - 1)) - at;
                hi = ((at + file) & ~(uintptr_t) (real_page_size - 1)) - at;
                if ((int64_t) lo >= (int64_t) hi)
                    lo = hi = 0;
            }
            sba_anon_around(mem, start, pages, lo, hi, &sba);
            if (lo < hi && !sba_map_file(mem, memory + lo, hi - lo, real_fd, base + offset + (off_t) lo, (prot & P_WRITE) != 0)) {
                sba_zero(mem, memory + lo, hi - lo);
                lo = hi = 0;
            }
            for (int part = 0; part < 2; part++) {
                uint64_t from = part == 0 ? 0 : hi, to = part == 0 ? (lo < hi ? lo : file) : file;
                if (part == 1 && lo >= hi)
                    break;
                while (from < to) {
                    ssize_t n = pread(real_fd, memory + from, to - from, base + offset + (off_t) from);
                    if (n <= 0)
                        break;
                    from += n;
                }
            }
            int err = pt_map(mem, start, pages, memory, 0, prot);
            if (err >= 0)
                mem_pt(mem, start)->data->sba = sba;
            else
                sba_region_put(sba);
            return err;
        }
    }
#endif
    const off_t in_file = offset;
    offset += base;
    off_t real_offset = (offset / real_page_size) * real_page_size;
    off_t correction = offset - real_offset;
    size_t map_size = (pages * PAGE_SIZE) + correction;

    // A shared mapping of a huge, mostly empty file (LMDB: meilisearch maps
    // each index at 2 TiB and probes 80 TiB at start-up) gets its page table
    // entries as its pages are used (pt_map_lazy_data, mem_ptr): an entry
    // per page up front is 28 GB for 2 TiB. The host mapping is the file
    // itself, past its end too, as below.
    if ((mmap_flags & MAP_SHARED) && pages >= LAZY_FILE_PAGES && fd != NULL) {
        char *memory = mmap(NULL, map_size, mmap_prot, mmap_flags, real_fd, real_offset);
        if (memory == MAP_FAILED)
            return _ENOMEM;
        struct data *data = data_new(memory, map_size);
        if (data == NULL) {
            munmap(memory, map_size);
            return _ENOMEM;
        }
        data->fd = fd_retain(fd);
        data->file_offset = in_file;
        int err = pt_map_lazy_data(mem, start, pages, prot, data, correction);
        if (err < 0) {
            data->refcount = 1;
            data_release(data);
        }
        return err;
    }

    // Check if the mapping extends beyond the file size.
    if (size >= 0 && (off_t)(real_offset + map_size) > base + size) {
        // A shared mapping is the file itself, past its end too: the host
        // maps it, and what the file comes to hold there (grown, then
        // written through another descriptor) shows in the mapping, as on
        // Linux. apk extracts into one (posix_fallocate + MAP_SHARED, the
        // file not to be extended by ftruncate here: apk would not truncate
        // it back), bbolt (etcd) maps a database read-only far past its end
        // and reads pages it grows the file to and writes with pwrite(): a
        // zero-filled copy of the tail would be stale for good.
        // (Not one that is a part of a larger file: what comes after it is another's.)
        if ((mmap_flags & MAP_SHARED) && base == 0) {
            char *memory = mmap(NULL, map_size,
                    mmap_prot, mmap_flags, real_fd, real_offset);
            if (memory != MAP_FAILED) {
                return pt_map(mem, start, pages, memory, correction, prot);
            }
            // mmap failed — fall through to anonymous path
        }

#ifdef _WIN32
        // Ending in the file's last page (any file whose size is not a page
        // multiple) is no reason for a copy: the host maps that page whole,
        // zeros past the end. On Windows a copy is committed memory, all of
        // it: lib/modules made every JVM pay 124MB.
        if (!((mmap_flags & MAP_SHARED) && (mmap_prot & PROT_WRITE)) &&
                real_offset + (off_t) map_size <=
                (base + size + real_page_size - 1) / real_page_size * real_page_size) {
            char *memory = mmap(NULL, map_size, mmap_prot, mmap_flags, real_fd, real_offset);
            if (memory != MAP_FAILED)
                return pt_map(mem, start, pages, memory, correction, prot);
        }
#endif
        // Create anonymous backing for the full range (zeros for BSS)
        char *memory = mmap(NULL, map_size,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED)
            return _ENOMEM;
        size_t file_bytes = 0;
        if (base + size > real_offset)
            file_bytes = base + size - real_offset;
        if (file_bytes > map_size)
            file_bytes = map_size;
        size_t file_map_size = (file_bytes / real_page_size) * real_page_size;
        if (file_map_size > 0) {
            char *file_map = mmap(memory, file_map_size,
                    mmap_prot, mmap_flags | MAP_FIXED, real_fd, real_offset);
            if (file_map == MAP_FAILED)
                file_map_size = 0;
        }
        if (file_map_size < file_bytes) {
            size_t remaining = file_bytes - file_map_size;
            size_t total_read = 0;
            while (total_read < remaining) {
                ssize_t n = pread(real_fd, memory + file_map_size + total_read,
                                  remaining - total_read,
                                  real_offset + file_map_size + total_read);
                if (n <= 0) break;
                total_read += n;
            }
        }
        if (!(mmap_prot & PROT_WRITE) && file_map_size < map_size)
            mprotect(memory + file_map_size, map_size - file_map_size, mmap_prot);

        return pt_map(mem, start, pages, memory, correction, prot);
    }

    char *memory = mmap(NULL, map_size,
            mmap_prot, mmap_flags, real_fd, real_offset);
    if (memory == MAP_FAILED)
        return _ENOMEM;

    return pt_map(mem, start, pages, memory, correction, prot);
}

ssize_t realfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    const char *name = fix_path(path);
    if (has_steps(mount, name)) {
        // The walk of every path asks this about each step, and few are links.
        struct stat stat;
        if (host_stat(mount, path, &stat) < 0)
            return errno_map();
        if (!S_ISLNK(stat.st_mode))
            return _EINVAL;
    }
    int folder = folder_of(mount, path, &name);
    ssize_t size = folder < 0 ? -1 : readlinkat(folder, name, buf, bufsize);
    folder_done(mount, folder);
    if (size < 0)
        return errno_map();
    return size;
}

int realfs_getpath(struct fd *fd, char *buf) {
    int err = getpath(fd->real_fd, buf);
    if (err < 0)
        return err;

    /* For bind-mounted dirs, F_GETPATH resolves symlinks and returns the
     * host persistent path (e.g. /Users/.../MinisChat/minis/<sid>/attachments).
     * This won't start with mount->source, so the normal prefix strip fails.
     * Detect and translate back to the Linux path. */
    char linux_path[MAX_PATH];
    if (fakefs_bind_mount_resolve_path_via(fd->bind_mount - 1, buf, linux_path, sizeof(linux_path))) {
        /* [T-ios-log-verbose-tier] Per-resolve trace; see util/verbosetrace.h. */
        if (ish_verbose_trace_enabled && strstr(buf, "minis") != NULL)
            fprintf(stderr, "realfs_getpath: bind_mount_resolve OK: \"%s\" -> \"%s\"\n", buf, linux_path);
        strlcpy(buf, linux_path, MAX_PATH);
        return 0;
    }
    if (ish_verbose_trace_enabled && strstr(buf, "minis") != NULL)
        fprintf(stderr, "realfs_getpath: bind_mount_resolve MISS: F_GETPATH=\"%s\" source=\"%s\"\n", buf, fd->mount->source);

    // Where the mounted folder is, on the host.
    char root[MAX_PATH];
    const char *source = fd->mount->source;
    if (fd->mount->by_folder) {
        if ((err = getpath(fd->mount->root_fd, root)) < 0)
            return err;
        source = root;
    }
    if (strcmp(source, "/") != 0 || strcmp(buf, "/") == 0) {
        size_t source_len = strlen(source);
        /* Verify buf actually starts with mount->source before stripping.
         * F_GETPATH resolves symlinks, so bind-mounted paths may point outside
         * mount->source when the bind mount table has been cleared (e.g. after
         * app restart before mountMinis re-registers the mounts). */
        if (strncmp(buf, source, source_len) == 0) {
            memmove(buf, buf + source_len, MAX_PATH - source_len);
        } else if (strncmp(source, "/var/", 5) == 0 &&
                   strncmp(buf, "/private", 8) == 0 &&
                   strncmp(buf + 8, source, source_len) == 0) {
            /* F_GETPATH returns /private/var/... but mount->source is /var/...
             * Strip /private prefix + mount->source from buf. */
            memmove(buf, buf + 8 + source_len, MAX_PATH - 8 - source_len);
        } else {
            /* Path is outside mount source (stale bind mount symlink resolved
             * by F_GETPATH). Return root as a safe fallback. */
            strcpy(buf, "/");
        }
    }
    return 0;
}

int realfs_link(struct mount *mount, const char *src, const char *dst) {
    const char *src_name, *dst_name;
    int src_folder = folder_of(mount, src, &src_name);
    int dst_folder = src_folder < 0 ? -1 : folder_of(mount, dst, &dst_name);
    int res = dst_folder < 0 ? -1 : linkat(src_folder, src_name, dst_folder, dst_name, 0);
    folder_done(mount, src_folder);
    folder_done(mount, dst_folder);
    if (res < 0)
        return errno_map();
    return res;
}

int realfs_unlink(struct mount *mount, const char *path) {
    const char *name;
    int folder = folder_of(mount, path, &name);
    int res = folder < 0 ? -1 : unlinkat(folder, name, 0);
    folder_done(mount, folder);
    if (res < 0)
        return errno_map();
    fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
    return res;
}

int realfs_rmdir(struct mount *mount, const char *path) {
    const char *name;
    int folder = folder_of(mount, path, &name);
    int err = folder < 0 ? -1 : unlinkat(folder, name, AT_REMOVEDIR);
    folder_done(mount, folder);
    if (err < 0)
        return errno_map();
    fakefs_record_change(path, FAKEFS_CHANGE_OP_UNLINK);
    return 0;
}

int realfs_rename(struct mount *mount, const char *src, const char *dst) {
    const char *src_name, *dst_name;
    int src_folder = folder_of(mount, src, &src_name);
    int dst_folder = src_folder < 0 ? -1 : folder_of(mount, dst, &dst_name);
    int err = dst_folder < 0 ? -1 : renameat(src_folder, src_name, dst_folder, dst_name);
    folder_done(mount, src_folder);
    folder_done(mount, dst_folder);
    if (err < 0)
        return errno_map();
    /* Source is gone, destination appeared. Emit two events; the Swift
     * consumer filters paths it doesn't care about. */
    fakefs_record_change(src, FAKEFS_CHANGE_OP_UNLINK);
    fakefs_record_change(dst, FAKEFS_CHANGE_OP_RENAME);
    return err;
}

int realfs_symlink(struct mount *mount, const char *target, const char *link) {
    const char *name;
    int folder = folder_of(mount, link, &name);
    int err = folder < 0 ? -1 : symlinkat(target, folder, name);
    folder_done(mount, folder);
    if (err < 0)
        return errno_map();
    return err;
}

#ifndef _WIN32
// A socket node, which a guest AF_UNIX bind() makes at its path (the socket
// itself is a host one under sock_tmp_prefix). Darwin lets only root mknod a
// socket, so every such bind on a real-directory rootfs was EPERM (Chromium's
// ProcessSingleton, Python's forkserver). A host socket bound there and
// closed leaves the same node. It is bound from inside the parent directory,
// so only the last component has to fit in sun_path.
static int realfs_mknod_socket(struct mount *mount, const char *path, mode_t_ mode) {
    const char *name;
    int dir_fd = folder_of(mount, path, &name);
    if (dir_fd < 0)
        return errno_map();
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(name) >= sizeof(addr.sun_path)) {
        folder_done(mount, dir_fd);
        return _ENAMETOOLONG;
    }
    strcpy(addr.sun_path, name);

    int sock = host_socket(AF_UNIX, SOCK_STREAM, 0);
    int err = 0;
    if (sock < 0) {
        err = errno_map();
    } else {
        lock_fchdir(dir_fd);
        if (bind(sock, (struct sockaddr *) &addr, sizeof(addr)) < 0)
            err = errno_map();
        unlock_fchdir();
        close(sock);
    }
    if (err == 0)
        host_chmod(mount, dir_fd, name, mode & 07777 & ~S_IFMT);
    folder_done(mount, dir_fd);
    return err;
}
#endif

int realfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ UNUSED(dev)) {
    int err;
#ifndef _WIN32
    if (S_ISSOCK(mode))
        return realfs_mknod_socket(mount, path, mode);
#endif
    if (S_ISFIFO(mode)) {
        const char *name;
        int folder = folder_of(mount, path, &name);
        if (folder < 0)
            return errno_map();
        lock_fchdir(folder);
        err = mkfifo(name, mode & ~S_IFMT);
        unlock_fchdir();
        folder_done(mount, folder);
    } else if (S_ISREG(mode)) {
        err = host_open(mount, path, O_CREAT|O_EXCL|O_RDONLY|O_CLOEXEC, mode & ~S_IFMT);
        if (err >= 0)
            err = close(err);
    } else {
        return _EPERM;
    }
    if (err < 0)
        return errno_map();
    return err;
}

int realfs_truncate(struct mount *mount, const char *path, off_t_ size) {
    int fd = host_open(mount, path, O_RDWR | O_CLOEXEC, 0);
    if (fd < 0)
        return errno_map();
    int err = 0;
    if (ftruncate(fd, size) < 0)
        err = errno_map();
    close(fd);
    if (err == 0)
        fakefs_record_change(path, FAKEFS_CHANGE_OP_TRUNCATE);
    return err;
}

int realfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (attr.type == attr_size)
        return realfs_truncate(mount, path, attr.size);
    const char *name;
    int folder = folder_of(mount, path, &name);
    if (folder < 0)
        return errno_map();
    int err = -1;
    switch (attr.type) {
        case attr_uid:
            err = fchownat(folder, name, attr.uid, -1, LINK_ITSELF(mount));
            break;
        case attr_gid:
            err = fchownat(folder, name, attr.gid, -1, LINK_ITSELF(mount));
            break;
        case attr_mode:
            err = host_chmod(mount, folder, name, attr.mode);
            break;
        default:
            TODO("other attrs");
    }
    folder_done(mount, folder);
    if (err < 0 && errno == EPERM && attr.type != attr_mode)
        return 0;   // silently ignore, we're not root on host
    if (err < 0)
        return errno_map();
    return err;
}

int realfs_fsetattr(struct fd *fd, struct attr attr) {
    int real_fd = fd->real_fd;
    int err;
    switch (attr.type) {
        case attr_uid:
            err = fchown(real_fd, attr.uid, -1);
            if (err < 0 && errno == EPERM)
                return 0;
            break;
        case attr_gid:
            err = fchown(real_fd, attr.gid, -1);
            if (err < 0 && errno == EPERM)
                return 0;
            break;
        case attr_mode:
            err = fchmod(real_fd, attr.mode);
            break;
        case attr_size:
            err = ftruncate(real_fd, attr.size);
            break;
        default: abort();
    }
    if (err < 0)
        return errno_map();
    return err;
}

int realfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct timespec times[2] = {atime, mtime};
    // (the path is resolved: a symlink there is meant itself)
    const char *name;
    int folder = folder_of(mount, path, &name);
    int err = folder < 0 ? -1 : utimensat(folder, name, times, AT_SYMLINK_NOFOLLOW);
    folder_done(mount, folder);
    if (err < 0)
        return errno_map();
    return 0;
}
int realfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct timespec times[2] = {atime, mtime};
    if (futimens(fd->real_fd, times) < 0)
        return errno == EBADF ? _EOPNOTSUPP : errno_map();
    return 0;
}

int realfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    const char *name;
    int folder = folder_of(mount, path, &name);
    int err = folder < 0 ? -1 : mkdirat(folder, name, mode);
    folder_done(mount, folder);
    if (err < 0)
        return errno_map();
    return 0;
}

// [T-ish-flock-proxy] A guest flock() must not lock the real file: on iOS
// the rootfs lives in the App Group container, and runningboard kills a
// suspended app that still holds a lock outside its own data container
// (0xdead10cc "locked files not in allowed directories"). codex holds a flock
// on ~/.codex/tmp/arg0/*/.lock for its whole run, so iSH died every time it
// went to the background during `codex login`. Lock a stand-in file in the
// app's private temp directory instead, one per real (dev, inode), opened once
// per open file description: host flock() semantics between descriptions,
// processes, fork and close stay exactly the same.
static char flock_dir[PATH_MAX];
// Set when no directory for the proxy files could be made usable. flock() then
// locks the real file for the whole process (see realfs_flock).
static _Atomic int flock_proxy_dir_broken;

// Try `base` as the directory holding the proxy files. Returns 1 and records it
// in flock_dir when it exists or was created and is really a directory.
static int flock_proxy_dir_use(const char *base) {
    if (base == NULL || *base == '\0')
        return 0;
    char buf[PATH_MAX];
    if (snprintf(buf, sizeof(buf), "%s/ish-flock", base) >= (int) sizeof(buf))
        return 0;
    if (mkdir(buf, 0700) < 0 && errno != EEXIST)
        return 0;   // ENOENT (missing parent), EACCES, EROFS, ENOSPC, ...
    struct stat st;
    if (stat(buf, &st) < 0 || !S_ISDIR(st.st_mode))
        return 0;
    memcpy(flock_dir, buf, sizeof(flock_dir));
    return 1;
}

static char temporary[PATH_MAX];
void realfs_set_temp_dir(const char *base) {
    snprintf(temporary, sizeof(temporary), "%s", base);
}
// The first of the host's temporary folders that `suits` is content with.
static int with_temporary(int (*suits)(const char *base)) {
    if (temporary[0] != '\0' && suits(temporary))
        return 1;
#if defined(_WIN32) || defined(PLATFORM_NT)
    // Windows line: TMPDIR, when there is one, is usually an MSYS path the
    // host can't use, so TEMP and TMP are the candidates here (each verified).
    if (suits(getenv("TEMP")) || suits(getenv("TMP")))
        return 1;
#else
    // Every candidate is verified: TMPDIR may be unset (a process started from a
    // background context gets no environment at all) or may name a directory the
    // sandbox does not let us write, and blindly falling back to /tmp puts
    // ish-flock somewhere iOS refuses to create it. That left every flock()
    // failing with ENOENT, which apk reports as
    // "Unable to lock database: No such file or directory".
    if (suits(getenv("TMPDIR")))
        return 1;
#endif
#if defined(__APPLE__)
    char buf[PATH_MAX];
    if (confstr(_CS_DARWIN_USER_TEMP_DIR, buf, sizeof(buf)) > 0
            && suits(buf))
        return 1;
#endif
    if (suits("/tmp"))
        return 1;
    return 0;
}

static void flock_proxy_dir_init(void) {
    if (!with_temporary(flock_proxy_dir_use))
        flock_dir[0] = '\0';
}

static __thread char *temporary_buf;
static __thread size_t temporary_size;
static int temporary_use(const char *base) {
    if (base == NULL || *base == '\0' || strlen(base) >= temporary_size || access(base, W_OK | X_OK) < 0)
        return 0;
    strcpy(temporary_buf, base);
    size_t len = strlen(base);
    while (len > 1 && temporary_buf[len - 1] == '/')
        temporary_buf[--len] = '\0';
    return 1;
}
bool realfs_temporary(const char *wanted, char *buf, size_t size) {
    temporary_buf = buf;
    temporary_size = size;
    return temporary_use(wanted) || with_temporary(temporary_use);
}

// iOS purges an app's temporary directory while the app is running, taking
// ish-flock with it. pthread_once would keep handing out a path that no longer
// exists, so put the directory back when a proxy file cannot be opened.
static void flock_proxy_dir_recreate(void) {
    if (flock_dir[0] != '\0')
        mkdir(flock_dir, 0700);
}

static const char *flock_proxy_dir(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, flock_proxy_dir_init);
    return flock_dir;
}

static int flock_proxy_fd(struct fd *fd, uint64_t dev, uint64_t ino) {
    int have = atomic_load(&fd->flock_proxy);
    if (have != 0)
        return have - 1;
    const char *dir = flock_proxy_dir();
    if (dir[0] == '\0') {
        atomic_store(&flock_proxy_dir_broken, 1);
        errno = ENOENT;
        return -1;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%llx-%llx", dir,
             (unsigned long long) dev, (unsigned long long) ino);
    int pfd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (pfd < 0 && errno == ENOENT) {
        flock_proxy_dir_recreate();
        pfd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (pfd < 0 && errno == ENOENT)
            atomic_store(&flock_proxy_dir_broken, 1);
    }
    if (pfd < 0)
        return -1;
    int expected = 0;
    if (!atomic_compare_exchange_strong(&fd->flock_proxy, &expected, pfd + 1)) {
        close(pfd);   // another thread of this description got there first
        return expected - 1;
    }
    return pfd;
}

int realfs_flock(struct fd *fd, int operation) {
    struct stat st;
    if (fstat(fd->real_fd, &st) < 0)
        return errno_map();
    return realfs_flock_as(fd, st.st_dev, st.st_ino, operation);
}

int realfs_flock_as(struct fd *fd, uint64_t dev, uint64_t ino, int operation) {
    int real_op = 0;
    if (operation & LOCK_SH_) real_op |= LOCK_SH;
    if (operation & LOCK_EX_) real_op |= LOCK_EX;
    if (operation & LOCK_UN_) real_op |= LOCK_UN;
    if (operation & LOCK_NB_) real_op |= LOCK_NB;
    int pfd = flock_proxy_fd(fd, dev, ino);
    if (pfd < 0 && atomic_load(&flock_proxy_dir_broken)) {
        // No usable directory for the proxies. Locking the real file risks the
        // 0xdead10cc kill this proxy exists to avoid, but a process where every
        // flock() fails breaks apk and anything else that locks, so fall back to
        // upstream behaviour (consistently, for the whole process).
        pfd = fd->real_fd;
    }
    if (pfd < 0)
        return errno_map();
    // A blocking LOCK_EX/LOCK_SH waits in the host: the SIGUSR1 that
    // delivers a guest signal ends it with EINTR, which the guest gets only
    // if a signal is really pending.
    int res;
    do {
        res = flock(pfd, real_op);
    } while (res < 0 && errno == EINTR && realfs_eintr_retry());
    if (res < 0)
        return errno_map();
    return 0;
}

// [FIX-261212-18] flock for a file system with no host file to lock (netfs:
// the phone's folders over WebDAV). The proxy file is named by a hash of
// `key`, which the caller makes unique per mount and path, so every
// description of that file in this process - and in other ish processes on
// this host sharing the proxy directory - locks the same proxy. Same
// semantics and lifetime as realfs_flock's proxy: one per description,
// released by realfs_flock_proxy_close().
int realfs_flock_keyed(struct fd *fd, const char *key, int operation) {
    int real_op = 0;
    if (operation & LOCK_SH_) real_op |= LOCK_SH;
    if (operation & LOCK_EX_) real_op |= LOCK_EX;
    if (operation & LOCK_UN_) real_op |= LOCK_UN;
    if (operation & LOCK_NB_) real_op |= LOCK_NB;
    int pfd;
    int have = atomic_load(&fd->flock_proxy);
    if (have != 0) {
        pfd = have - 1;
    } else {
        const char *dir = flock_proxy_dir();
        if (dir[0] == '\0')
            return _ENOLCK;
        uint64_t h = 0xcbf29ce484222325ULL;
        for (const unsigned char *p = (const unsigned char *) key; *p; p++) {
            h ^= *p;
            h *= 0x100000001b3ULL;
        }
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/k-%016llx", dir, (unsigned long long) h);
        pfd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (pfd < 0 && errno == ENOENT) {
            flock_proxy_dir_recreate();
            pfd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        }
        if (pfd < 0)
            return errno_map();
        int expected = 0;
        if (!atomic_compare_exchange_strong(&fd->flock_proxy, &expected, pfd + 1)) {
            close(pfd);
            pfd = expected - 1;
        }
    }
    int res;
    do {
        res = flock(pfd, real_op);
    } while (res < 0 && errno == EINTR && realfs_eintr_retry());
    if (res < 0)
        return errno_map();
    return 0;
}

void realfs_flock_proxy_close(struct fd *fd) {
    int proxy = atomic_exchange(&fd->flock_proxy, 0);
    if (proxy != 0)
        close(proxy - 1);
}

int realfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct statvfs vfs = {};
    fstatvfs(mount->root_fd, &vfs);
    // [T-ish-statfs-bsize] POSIX counts f_blocks in f_frsize units; Linux's
    // statfs counts them in f_bsize and keeps the two equal, so programs
    // multiply blocks by f_bsize. macOS gives its I/O size (1 MiB on APFS)
    // as f_bsize, which made a 465 GB disk read as 128 TB. Report the
    // fragment size for both.
    stat->bsize = vfs.f_frsize != 0 ? vfs.f_frsize : vfs.f_bsize;
    stat->blocks = vfs.f_blocks;
    stat->bfree = vfs.f_bfree;
    stat->bavail = vfs.f_bavail;
    stat->files = vfs.f_files;
    stat->ffree = vfs.f_ffree;
    stat->namelen = vfs.f_namemax;
    stat->frsize = vfs.f_frsize;
    return 0;
}

int realfs_mount_folder(int folder, const char *name, const char *point, const char *info, int flags) {
    fcntl(folder, F_SETFD, FD_CLOEXEC);
    struct mount *mount = mount_make_of(&realfs, folder, name, point, info, flags);
    if (IS_ERR(mount)) {
        close(folder);
        return PTR_ERR(mount);
    }
    lock(&mounts_lock);
    int err = mount_add(mount);
    unlock(&mounts_lock);
    return err;
}

int realfs_mount(struct mount *mount) {
    if (mount->by_folder) {
        struct stat stat;
        if (fstat(mount->root_fd, &stat) < 0)
            return errno_map();
        return S_ISDIR(stat.st_mode) ? 0 : _ENOTDIR;
    }
    char *source_realpath = realpath(mount->source, NULL);
    if (source_realpath == NULL)
        return errno_map();
    free((void *) mount->source);
    mount->source = source_realpath;

    mount->root_fd = open(mount->source, O_DIRECTORY | O_CLOEXEC);
    if (mount->root_fd < 0)
        return errno_map();
    return 0;
}

// (fakefs, which mounts by realfs_mount(), too, keeps its folder to the end.)
static int realfs_umount(struct mount *mount) {
    close(mount->root_fd);
    return 0;
}

int realfs_fsync(struct fd *fd) {
    int err = fsync(fd->real_fd);
    if (err < 0)
        return errno_map();
    return 0;
}

int realfs_getflags(struct fd *fd) {
    int flags = fcntl(fd->real_fd, F_GETFL);
    if (flags < 0)
        return errno_map();
    if (fd->host_nonblock_extra)
        flags &= ~O_NONBLOCK;   // realfs_open's, not the guest's
    return open_flags_fake_from_real(flags);
}

int realfs_setflags(struct fd *fd, dword_t flags) {
    int real_flags = open_flags_real_from_fake(flags);
    int ret = fcntl(fd->real_fd, F_SETFL, real_flags);
    if (ret < 0)
        return errno_map();
    fd->host_nonblock_cache = (real_flags & O_NONBLOCK) ? 1 : 0;
    fd->host_nonblock_extra = false;
    return 0;
}

ssize_t realfs_ioctl_size(int cmd) {
    if (cmd == FIONREAD_)
        return sizeof(dword_t);
    if (cmd == TCGETS_)
        return sizeof(struct termios_);
    if (cmd == TCSETS_ || cmd == TCSETSW_ || cmd == TCSETSF_)
        return sizeof(struct termios_);
    if (cmd == TIOCGWINSZ_)
        return sizeof(struct winsize_);
    return -1;
}

int realfs_ioctl(struct fd *fd, int cmd, void *arg) {
    int err;
    size_t nread;
    switch (cmd) {
        case FIONREAD_:
            err = ioctl(fd->real_fd, FIONREAD, &nread);
            if (err < 0)
                return errno_map();
            *(dword_t *) arg = nread;
            return 0;
        case TCGETS_:
            // For piped stdio fds backed by a real host TTY, return a
            // plausible termios so that musl isatty() succeeds.
            if (isatty(fd->real_fd)) {
                struct termios host_termios;
                if (tcgetattr(fd->real_fd, &host_termios) == 0) {
                    struct termios_ *guest = (struct termios_ *)arg;
                    memset(guest, 0, sizeof(*guest));
                    guest->iflags = host_termios.c_iflag;
                    guest->oflags = host_termios.c_oflag;
                    guest->cflags = host_termios.c_cflag;
                    guest->lflags = host_termios.c_lflag;
                    return 0;
                }
            }
            return _ENOTTY;
        case TIOCGWINSZ_: {
            // libuv calls TIOCGWINSZ during uv_tty_init to get terminal size.
            if (isatty(fd->real_fd)) {
                struct winsize host_ws;
                if (ioctl(fd->real_fd, TIOCGWINSZ, &host_ws) == 0) {
                    struct winsize_ *guest_ws = (struct winsize_ *)arg;
                    guest_ws->row = host_ws.ws_row;
                    guest_ws->col = host_ws.ws_col;
                    guest_ws->xpixel = host_ws.ws_xpixel;
                    guest_ws->ypixel = host_ws.ws_ypixel;
                    return 0;
                }
            }
            return _ENOTTY;
        }
        case TCSETS_:
        case TCSETSW_:
        case TCSETSF_:
            if (ish_exec_trace())
                fprintf(stderr, "TCSETS_DBG: fd=%d cmd=0x%x real_fd=%d isatty=%d\n",
                        fd->real_fd, cmd, fd->real_fd, isatty(fd->real_fd));
            // Node 22's ResetStdio() calls tcsetattr() on any fd it
            // previously saw as a TTY (via uv_guess_handle → TCGETS).
            // For piped stdio backed by a host TTY, apply the termios to
            // the host fd so terminal mode restoration actually takes
            // effect. For anything else, succeed silently — Node will
            // CHECK() on errors other than 0 / -EPERM.
            if (isatty(fd->real_fd)) {
                struct termios_ *guest = (struct termios_ *)arg;
                struct termios host_termios = {0};
                if (tcgetattr(fd->real_fd, &host_termios) == 0) {
                    host_termios.c_iflag = guest->iflags;
                    host_termios.c_oflag = guest->oflags;
                    host_termios.c_cflag = guest->cflags;
                    host_termios.c_lflag = guest->lflags;
                    int how = (cmd == TCSETSW_) ? TCSADRAIN
                            : (cmd == TCSETSF_) ? TCSAFLUSH
                            : TCSANOW;
                    (void)tcsetattr(fd->real_fd, how, &host_termios);
                }
                return 0;
            }
            return 0;
    }
    return _ENOTTY;
}

const struct fs_ops realfs = {
    .name = "real", .magic = 0x7265616c,
    .mount = realfs_mount,
    .umount = realfs_umount,
    .statfs = realfs_statfs,

    .open = realfs_open,
    .readlink = realfs_readlink,
    .link = realfs_link,
    .unlink = realfs_unlink,
    .rmdir = realfs_rmdir,
    .rename = realfs_rename,
    .symlink = realfs_symlink,
    .mknod = realfs_mknod,

    .close = realfs_close,
    .stat = realfs_stat,
    .fstat = realfs_fstat,
    .setattr = realfs_setattr,
    .fsetattr = realfs_fsetattr,
    .utime = realfs_utime,
    .futime = realfs_futime,
    .getpath = realfs_getpath,
    .flock = realfs_flock,

    .mkdir = realfs_mkdir,
};

const struct fd_ops realfs_fdops = {
    .read = realfs_read,
    .write = realfs_write,
    .pread = realfs_pread,
    .pwrite = realfs_pwrite,
    .readdir = realfs_readdir,
    .telldir = realfs_telldir,
    .seekdir = realfs_seekdir,
    .lseek = realfs_lseek,
    .mmap = realfs_mmap,
    .poll = realfs_poll,
    .ioctl_size = realfs_ioctl_size,
    .ioctl = realfs_ioctl,
    .fsync = realfs_fsync,
    .close = realfs_close,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
};
