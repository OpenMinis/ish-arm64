#if defined(__linux__)
#define _GNU_SOURCE   // memmem
#endif
#include "debug.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/path.h"
#include "fs/dev.h"
#include "fs/notify.h"
#include "fs/real.h"
#include "fs/xattr.h"

// The directory an *at call is relative to. As on Linux the fd is not
// looked at when the path is absolute: MariaDB's bootstrap passed -1 with
// an absolute path and got EBADF here, then crashed in its error path.
// Held: another thread may close it meanwhile.
static struct fd *at_fd(fd_t f, const char *path) {
    if (f == AT_FDCWD_ || (path != NULL && path[0] == '/'))
        return AT_PWD;
    return f_get_retained(f);
}

static void apply_umask(mode_t_ *mode) {
    struct fs_info *fs = current->fs;
    lock(&fs->lock);
    *mode &= ~fs->umask;
    unlock(&fs->lock);
}

int access_check(struct statbuf *stat, int check) {
    if (check == 0) return 0;
    if (root_over(stat)) {
        // root may read and write anything, but execute only what somebody may
        if (check & AC_X && !S_ISDIR(stat->mode) && !(stat->mode & 0111))
            return _EACCES;
        return 0;
    }
    // Align check with the correct bits in mode
    if (current->euid == stat->uid) {
        check <<= 6;
    } else if (in_group(stat->gid)) {
        check <<= 3;
    }
    if ((stat->mode & check) != (mode_t_) check)
        return _EACCES;
    return 0;
}

bool in_group(uid_t_ gid) {
    if (current->egid == gid)
        return true;
    for (unsigned i = 0; i < current->ngroups; i++)
        if (current->groups[i] == gid)
            return true;
    return false;
}

bool fs_checks_owners(struct mount *mount) {
    return !superuser() && mount->fs != &realfs;
}

int attr_check(struct statbuf *stat, struct attr attr) {
    if (attr.type == attr_size)
        return access_check(stat, AC_W);
    if (root_over(stat))
        return 0;
    bool ours = current->euid == stat->uid;
    if (attr.type == attr_uid)
        ours = ours && attr.uid == stat->uid;
    if (attr.type == attr_gid)
        ours = ours && (attr.gid == stat->gid || in_group(attr.gid));
    return ours ? 0 : _EPERM;
}

// TODO ENAMETOOLONG

#define AT_EACCESS_ 0x200
dword_t sys_access(addr_t path_addr, dword_t mode) {
    return sys_faccessat(AT_FDCWD_, path_addr, mode, 0);
}

// [T-ish-empty-path] AT_EMPTY_PATH: an empty path means the fd itself (the
// current directory for AT_FDCWD). "." says the same to the path functions,
// which resolve it to the fd's own path, be it a file or a directory.
static void empty_path_is_fd(char *path, dword_t flags) {
    if (flags & AT_EMPTY_PATH_ && path[0] == '\0')
        strcpy(path, ".");
}

dword_t sys_faccessat(fd_t at_f, addr_t path_addr, mode_t_ mode, dword_t flags) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    empty_path_is_fd(path, flags);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    STRACE("faccessat(%d, \"%s\", 0x%x, %d)", at_f, path, mode, flags);

    if (flags & AT_EACCESS_)
        return generic_accessat(at, path, mode);

    uid_t_ uid_tmp = current->euid;
    uid_t_ gid_tmp = current->egid;
    current->euid = current->uid;
    current->egid = current->gid;
    int err = generic_accessat(at, path, mode);
    current->euid = uid_tmp;
    current->egid = gid_tmp;
    return err;
}

// The older call has no flags: what is in the fourth register means nothing.
dword_t sys_faccessat_noflags(fd_t at_f, addr_t path_addr, mode_t_ mode) {
    return sys_faccessat(at_f, path_addr, mode, 0);
}

fd_t sys_openat(fd_t at_f, addr_t path_addr, dword_t flags, mode_t_ mode) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("openat(%d, \"%s\", 0x%x, 0x%x)", at_f, path, flags, mode);

    if (flags & O_CREAT_)
        apply_umask(&mode);

    FD_HELD at = at_fd(at_f, path);
    if (at == NULL) {
        return _EBADF;
    }
    struct fd *fd = generic_openat(at, path, flags, mode);
    if (IS_ERR(fd)) {
        return PTR_ERR(fd);
    }
    return f_install(fd, flags);
}

fd_t sys_open(addr_t path_addr, dword_t flags, mode_t_ mode) {
    return sys_openat(AT_FDCWD_, path_addr, flags, mode);
}

dword_t sys_readlinkat(fd_t at_f, addr_t path_addr, addr_t buf_addr, dword_t bufsize) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("readlinkat(%d, \"%s\", %#x, %#x)", at_f, path, buf_addr, bufsize);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    // An empty path reads the symlink an O_PATH | O_NOFOLLOW fd is
    if (path[0] == '\0' && at != AT_PWD) {
        if (!S_ISLNK(at->type))
            return _ENOENT;
        int err = generic_getpath(at, path);
        if (err < 0)
            return err;
    }
    if ((int_t) bufsize <= 0)
        return _EINVAL;
    char buf[MAX_PATH];
    if (bufsize > sizeof(buf))
        bufsize = sizeof(buf);
    ssize_t size = generic_readlinkat(at, path, buf, bufsize);
    if (size >= 0) {
        STRACE(" \"%.*s\"", size, buf);
        if (user_write(buf_addr, buf, size))
            return _EFAULT;
    }
    return size;
}

dword_t sys_readlink(addr_t path_addr, addr_t buf_addr, dword_t bufsize) {
    return sys_readlinkat(AT_FDCWD_, path_addr, buf_addr, bufsize);
}

dword_t sys_linkat(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr, dword_t flags) {
    if (flags & ~(AT_SYMLINK_FOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    char src[MAX_PATH];
    if (user_read_string(src_addr, src, sizeof(src)))
        return _EFAULT;
    empty_path_is_fd(src, flags);
    char dst[MAX_PATH];
    if (user_read_string(dst_addr, dst, sizeof(dst)))
        return _EFAULT;
    STRACE("linkat(%d, \"%s\", %d, \"%s\", %#x)", src_at_f, src, dst_at_f, dst, flags);
    FD_HELD src_at = at_fd(src_at_f, src);
    if (src_at == NULL)
        return _EBADF;
    FD_HELD dst_at = at_fd(dst_at_f, dst);
    if (dst_at == NULL)
        return _EBADF;
    return generic_linkat(src_at, src, dst_at, dst, flags & AT_SYMLINK_FOLLOW_);
}

dword_t sys_link(addr_t src_addr, addr_t dst_addr) {
    return sys_linkat(AT_FDCWD_, src_addr, AT_FDCWD_, dst_addr, 0);
}

#define AT_REMOVEDIR_ 0x200
dword_t sys_unlinkat(fd_t at_f, addr_t path_addr, int_t flags) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("unlinkat(%d, \"%s\", %d)", at_f, path, flags);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    if (flags & AT_REMOVEDIR_)
        return generic_rmdirat(at, path);
    else
        return generic_unlinkat(at, path);
}

dword_t sys_unlink(addr_t path_addr) {
    return sys_unlinkat(AT_FDCWD_, path_addr, 0);
}

#define RENAME_NOREPLACE_ 1
dword_t sys_renameat2(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr, int_t flags) {
    // RENAME_NOREPLACE is kept; RENAME_EXCHANGE and RENAME_WHITEOUT are not
    // (EINVAL, which callers such as Go's x/sys users take as "unsupported"
    // and fall back from).
    if (flags & ~RENAME_NOREPLACE_)
        return _EINVAL;
    char src[MAX_PATH];
    if (user_read_string(src_addr, src, sizeof(src)))
        return _EFAULT;
    char dst[MAX_PATH];
    if (user_read_string(dst_addr, dst, sizeof(dst)))
        return _EFAULT;
    STRACE("renameat(%d, \"%s\", %d, \"%s\")", src_at_f, src, dst_at_f, dst);
    FD_HELD src_at = at_fd(src_at_f, src);
    if (src_at == NULL)
        return _EBADF;
    FD_HELD dst_at = at_fd(dst_at_f, dst);
    if (dst_at == NULL)
        return _EBADF;
    return generic_renameat2(src_at, src, dst_at, dst, flags & RENAME_NOREPLACE_);
}

dword_t sys_renameat(fd_t src_at_f, addr_t src_addr, fd_t dst_at_f, addr_t dst_addr) {
    return sys_renameat2(src_at_f, src_addr, dst_at_f, dst_addr, 0);
}

dword_t sys_rename(addr_t src_addr, addr_t dst_addr) {
    return sys_renameat2(AT_FDCWD_, src_addr, AT_FDCWD_, dst_addr, 0);
}

dword_t sys_symlinkat(addr_t target_addr, fd_t at_f, addr_t link_addr) {
    char target[MAX_PATH];
    if (user_read_string(target_addr, target, sizeof(target)))
        return _EFAULT;
    char link[MAX_PATH];
    if (user_read_string(link_addr, link, sizeof(link)))
        return _EFAULT;
    STRACE("symlinkat(\"%s\", %d, \"%s\")", target, at_f, link);
    FD_HELD at = at_fd(at_f, link);
    if (at == NULL)
        return _EBADF;
    return generic_symlinkat(target, at, link);
}

dword_t sys_symlink(addr_t target_addr, addr_t link_addr) {
    return sys_symlinkat(target_addr, AT_FDCWD_, link_addr);
}

dword_t sys_mknodat(fd_t at_f, addr_t path_addr, mode_t_ mode, dev_t_ dev) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("mknodat(%d, \"%s\", %#x, %#x)", at_f, path, mode, dev);
    apply_umask(&mode);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    return generic_mknodat(at, path, mode, dev);
}

dword_t sys_mknod(addr_t path_addr, mode_t_ mode, dev_t_ dev) {
    return sys_mknodat(AT_FDCWD_, path_addr, mode, dev);
}

// The bytes of a read or write on their way between the guest and the host:
// a buffer each thread keeps (up to IO_BUF_KEEP), instead of one allocated
// and freed each time. Windows gives a large allocation fresh pages each time,
// and touching them first cost a 142KB read 0.2ms (a nested VM); Python reads
// each module's .pyc whole.
#ifdef _WIN32
#define IO_BUF_KEEP ((1 << 20) + 64)   // (pread's asks for a byte more)
static pthread_key_t io_buf_key;
static pthread_once_t io_buf_once = PTHREAD_ONCE_INIT;
static void io_buf_key_init(void) {
    pthread_key_create(&io_buf_key, free);
}
static void *io_buf_get(size_t size) {
    if (size > IO_BUF_KEEP)
        return malloc(size);
    pthread_once(&io_buf_once, io_buf_key_init);
    void *buf = pthread_getspecific(io_buf_key);
    if (buf == NULL) {
        if ((buf = malloc(IO_BUF_KEEP)) == NULL)
            return malloc(size);
        pthread_setspecific(io_buf_key, buf);
    }
    return buf;
}
static void io_buf_put(void *buf) {
    pthread_once(&io_buf_once, io_buf_key_init);
    if (buf != pthread_getspecific(io_buf_key))
        free(buf);
}
#else
#define io_buf_get malloc
#define io_buf_put free
#endif

static ssize_t sys_read_buf(fd_t fd_no, void *buf, size_t size) {
    FD_HELD fd = f_get_io_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    if (S_ISDIR(fd->type))
        return _EISDIR;

    ssize_t res;
    if (fd->ops->read) {
        res = fd->ops->read(fd, buf, size);
    } else if (fd->ops->pread) {
        res = fd->ops->pread(fd, buf, size, fd->offset);
        if (res > 0) {
            fd->ops->lseek(fd, res, LSEEK_CUR);
        }
    } else {
        return _EBADF;
    }

    if (res >= 0) {
        size_t print_size = res;
        if (print_size > 100) print_size = 100;
        STRACE(" \"%.*s\"", print_size, buf);
    }
    return res;
}

// /proc/<pid>/io: every read-like or write-like call counts, bytes when any moved
static inline void io_count(bool write, ssize_t res) {
    if (write) {
        current->io_syscw++;
        if (res > 0)
            current->io_wchar += res;
    } else {
        current->io_syscr++;
        if (res > 0)
            current->io_rchar += res;
    }
}

// No call moves more than this, as on Linux.
#define MAX_RW_COUNT_ 0x7ffff000
static dword_t rw_count(addr_t addr, dword_t size) {
    return user_span(addr, size > MAX_RW_COUNT_ ? MAX_RW_COUNT_ : size);
}

dword_t sys_read(fd_t fd_no, addr_t buf_addr, dword_t size) {
    STRACE("read(%d, 0x%x, %d)", fd_no, buf_addr, size);
    size = rw_count(buf_addr, size);
    char *buf = io_buf_get(size);
    if (buf == NULL)
        return _ENOMEM;
    int_t res = sys_read_buf(fd_no, buf, size);
    if (res >= 0) {
        if (user_write(buf_addr, buf, res))
            res = _EFAULT;
    }
    io_buf_put(buf);
    io_count(false, res);
    return res;
}

static ssize_t sys_write_buf(fd_t fd_no, void *buf, size_t size) {
    FD_HELD fd = f_get_io_retained(fd_no);
    if (fd == NULL)
        return _EBADF;

    ssize_t res;
    if (fd->ops->write) {
        res = fd->ops->write(fd, buf, size);
    } else if (fd->ops->pwrite) {
        res = fd->ops->pwrite(fd, buf, size, fd->offset);
        if (res > 0) {
            fd->ops->lseek(fd, res, LSEEK_CUR);
        }
    } else {
        return _EBADF;
    }
    inotify_note_write(fd, res);
    return res;
}

dword_t sys_write(fd_t fd_no, addr_t buf_addr, dword_t size) {
    // FIXME this is a DOS vector, should ideally use vectorized I/O
    size = rw_count(buf_addr, size);
    char *buf = io_buf_get(size);
    if (buf == NULL)
        return _ENOMEM;
    dword_t res = _EFAULT;
    if (user_read(buf_addr, buf, size))
        goto out;

    size_t print_size = size;
    if (print_size > 100) print_size = 100;
    STRACE("write(%d, \"%.*s\", %d)", fd_no, print_size, buf, size);

    res = sys_write_buf(fd_no, buf, size);

out:
    io_buf_put(buf);
    io_count(true, res);
    return res;
}

// The vector operations work by flattening the vector into a malloc buffer.
// This at least isn't much worse than what it was before, which copied each
// element of the vector into a malloc buffer. The perfect solution would be to
// construct a vector with an entry for each page of the buffer. I haven't done
// that yet because it's more work and the efficiency gain from that is dwarfed
// by the inefficiency of the emulator.

#define UIO_MAXIOV_ 1024

// What is beyond the most a call moves is cut off, as on Linux.
static void iovec_limit(struct iovec_ *iovec, unsigned iovec_count) {
    size_t left = MAX_RW_COUNT_;
    for (unsigned i = 0; i < iovec_count; i++) {
        if (iovec[i].len > left)
            iovec[i].len = left;
        // what comes after a piece that is not all there is not reached
        uint_t there = user_span(iovec[i].base, iovec[i].len);
        left = there < iovec[i].len ? 0 : left - there;
        iovec[i].len = there;
    }
}

static struct iovec_ *read_iovec(addr_t iovec_addr, unsigned iovec_count) {
    if (iovec_count > UIO_MAXIOV_)
        return ERR_PTR(_EINVAL);
#ifdef GUEST_64BIT
    // ARM64 uses 64-bit iovec structure (16 bytes per entry)
    // We read the 64-bit version and convert to 32-bit for internal use
    size_t iovec64_size = sizeof(struct iovec64_) * iovec_count;
    struct iovec64_ *iovec64 = malloc(iovec64_size);
    if (iovec64 == NULL)
        return ERR_PTR(_ENOMEM);
    if (user_read(iovec_addr, iovec64, iovec64_size)) {
        free(iovec64);
        return ERR_PTR(_EFAULT);
    }

    // Convert to 32-bit iovec for internal processing
    struct iovec_ *iovec = malloc(sizeof(struct iovec_) * iovec_count);
    if (iovec == NULL) {
        free(iovec64);
        return ERR_PTR(_ENOMEM);
    }
    for (unsigned i = 0; i < iovec_count; i++) {
        iovec[i].base = (addr_t)iovec64[i].base;
        iovec[i].len = (uint_t)iovec64[i].len;
    }
    free(iovec64);
    iovec_limit(iovec, iovec_count);
    return iovec;
#else
    dword_t iovec_size = sizeof(struct iovec_) * iovec_count;
    struct iovec_ *iovec = malloc(iovec_size);
    if (iovec == NULL)
        return ERR_PTR(_ENOMEM);
    if (user_read(iovec_addr, iovec, iovec_size)) {
        free(iovec);
        return ERR_PTR(_EFAULT);
    }
    iovec_limit(iovec, iovec_count);
    return iovec;
#endif
}

static ssize_t iovec_size(struct iovec_ *iovec, unsigned iovec_count) {
    size_t size = 0;
    for (unsigned i = 0; i < iovec_count; i++)
        size += iovec[i].len;
    return size;
}

dword_t sys_readv(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count) {
    STRACE("readv(%d, %#x, %d)", fd_no, iovec_addr, iovec_count);
    struct iovec_ *iovec = read_iovec(iovec_addr, iovec_count);
    if (IS_ERR(iovec))
        return PTR_ERR(iovec);
    size_t io_size = iovec_size(iovec, iovec_count);
    char *buf = io_buf_get(io_size);
    if (buf == NULL) {
        free(iovec);
        return _ENOMEM;
    }
    ssize_t res = sys_read_buf(fd_no, buf, io_size);
    if (res < 0)
        goto error;

    // what was read, and no more (as preadv)
    size_t offset = 0;
    size_t remaining = res;
    for (unsigned i = 0; i < iovec_count && remaining > 0; i++) {
        size_t chunk = iovec[i].len < remaining ? iovec[i].len : remaining;
        size_t print_size = chunk;
        if (print_size > 100) print_size = 100;
        STRACE(" {\"%.*s\", %u}", print_size, buf + offset, iovec[i].len);

        if (user_write(iovec[i].base, buf + offset, chunk)) {
            res = _EFAULT;
            goto error;
        }
        offset += chunk;
        remaining -= chunk;
    }

error:
    io_buf_put(buf);
    free(iovec);
    io_count(false, res);
    return res;
}

dword_t sys_writev(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count) {
    STRACE("writev(%d, %#x, %d)", fd_no, iovec_addr, iovec_count);
    struct iovec_ *iovec = read_iovec(iovec_addr, iovec_count);
    if (IS_ERR(iovec))
        return PTR_ERR(iovec);
    size_t io_size = iovec_size(iovec, iovec_count);
    char *buf = io_buf_get(io_size);
    if (buf == NULL) {
        free(iovec);
        return _ENOMEM;
    }

    ssize_t res = 0;
    size_t offset = 0;
    for (unsigned i = 0; i < iovec_count; i++) {
        if (user_read(iovec[i].base, buf + offset, iovec[i].len)) {
            res = _EFAULT;
            goto error;
        }

        size_t print_size = iovec[i].len;
        if (print_size > 100) print_size = 100;
        STRACE(" {\"%.*s\", %u}", print_size, buf + offset, iovec[i].len);
        offset += iovec[i].len;
    }
    res = sys_write_buf(fd_no, buf, io_size);

error:
    io_buf_put(buf);
    free(iovec);
    io_count(true, res);
    return res;
}

dword_t sys__llseek(fd_t f, dword_t off_high, dword_t off_low, addr_t res_addr, dword_t whence) {
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (!fd->ops->lseek)
        return _ESPIPE;
    lock(&fd->lock);
    off_t_ off = ((qword_t) off_high << 32) | off_low;
    STRACE("llseek(%d, %lu, %#x, %d)", f, off, res_addr, whence);
    off_t_ res = fd->ops->lseek(fd, off, whence);
    STRACE(" -> %lu", res);
    unlock(&fd->lock);
    if (res < 0)
        return res;
    if (user_put(res_addr, res))
        return _EFAULT;
    return 0;
}

dword_t sys_lseek(fd_t f, dword_t off, dword_t whence) {
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (!fd->ops->lseek)
        return _ESPIPE;
    lock(&fd->lock);
    off_t res = fd->ops->lseek(fd, off, whence);
    unlock(&fd->lock);
    if ((dword_t) res != res)
        return _EOVERFLOW;
    return res;
}

// 64-bit lseek for ARM64
// Returns the new file position directly (not via pointer like _llseek)
qword_t sys_lseek64(fd_t f, sqword_t off, dword_t whence) {
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (!fd->ops->lseek)
        return _ESPIPE;
    lock(&fd->lock);
    STRACE("lseek64(%d, %lld, %d)", f, (long long)off, whence);
    off_t_ res = fd->ops->lseek(fd, off, whence);
    STRACE(" -> %lld", (long long)res);
    unlock(&fd->lock);
    return res;
}

dword_t sys_pread(fd_t f, addr_t buf_addr, dword_t size, off_t_ off) {
    STRACE("pread(%d, 0x%x, %d, %d)", f, buf_addr, size, off);
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    size = rw_count(buf_addr, size);
    char *buf = io_buf_get((size_t) size + 1);
    if (buf == NULL)
        return _ENOMEM;
    lock(&fd->lock);
    ssize_t res;
    if (fd->ops->pread) {
        res = fd->ops->pread(fd, buf, size, off);
    } else if (!fd->ops->lseek || !fd->ops->read) {
        // an eventfd, pipe or socket: as sys_preadv (this used to call a
        // NULL lseek and take the whole emulator down)
        res = _ESPIPE;
        goto out;
    } else {
        off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) < 0) {
            goto out;
        }
        res = fd->ops->read(fd, buf, size);
        // This really shouldn't fail. The lseek man page lists these reasons:
        // EBADF, ESPIPE: can't happen because the last lseek wouldn't have succeeded.
        // EOVERFLOW: can't happen for LSEEK_SET.
        // EINVAL: can't happen other than typoing LSEEK_SET, because we know saved_off is not negative.
        off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
        assert(lseek_res >= 0);
    }
    if (res >= 0) {
        buf[res] = '\0';
        STRACE(" \"%.99s\"", buf);
        if (user_write(buf_addr, buf, res))
            res = _EFAULT;
    }
out:
    unlock(&fd->lock);
    io_buf_put(buf);
    io_count(false, res);
    return res;
}

dword_t sys_pwrite(fd_t f, addr_t buf_addr, dword_t size, off_t_ off) {
    STRACE("pwrite(%d, 0x%x, %d, %d)", f, buf_addr, size, off);
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    size = rw_count(buf_addr, size);
    char *buf = io_buf_get((size_t) size + 1);
    if (buf == NULL)
        return _ENOMEM;
    if (user_read(buf_addr, buf, size)) {
        io_buf_put(buf);
        return _EFAULT;
    }
    lock(&fd->lock);
    ssize_t res;
    if (fd->ops->pwrite) {
        res = fd->ops->pwrite(fd, buf, size, off);
    } else if (!fd->ops->lseek || !fd->ops->write) {
        res = _ESPIPE;
    } else {
        off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) >= 0) {
            res = fd->ops->write(fd, buf, size);
            // This really shouldn't fail. The lseek man page lists these reasons:
            // EBADF, ESPIPE: can't happen because the last lseek wouldn't have succeeded.
            // EOVERFLOW: can't happen for LSEEK_SET.
            // EINVAL: can't happen other than typoing LSEEK_SET, because we know saved_off is not negative.
            off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
            assert(lseek_res >= 0);
        }
    }
    unlock(&fd->lock);
    inotify_note_write(fd, res);
    io_buf_put(buf);
    io_count(true, res);
    return res;
}

// preadv/pwritev — ARM64 Linux ABI splits the loff_t offset into pos_l/pos_h
// registers (5-argument syscall form), consistent with what musl's
// src/unistd/pwritev.c emits. Combine them back into a 64-bit offset before
// doing the pread/pwrite loop under fd->lock (like readv/writev).
// The offset of preadv/pwritev(2), as Linux's pos_from_hilo builds it: on a
// 64-bit guest pos_l is the whole offset in one register and pos_h is unused;
// on a 32-bit one it is the two halves. Taking pos_l as 32 bits made
// pwritev2(fd, iov, n, -1, 0) - "at the current position", which Bun writes
// stdout with - an offset of 0xffffffff on arm64: ESPIPE on a pipe, and
// `claude -p ... | cat` printed nothing.
static off_t_ pos_from_hilo(addr_t pos_l, dword_t pos_h) {
#ifdef GUEST_64BIT
    (void) pos_h;
    return (off_t_) pos_l;
#else
    return ((qword_t) pos_h << 32) | (dword_t) pos_l;
#endif
}

dword_t sys_preadv(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count,
                   addr_t pos_l, dword_t pos_h) {
    off_t_ off = pos_from_hilo(pos_l, pos_h);
    STRACE("preadv(%d, %#x, %d, %lld)", fd_no, iovec_addr, iovec_count, (long long)off);
    FD_HELD fd = f_get_io_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    struct iovec_ *iovec = read_iovec(iovec_addr, iovec_count);
    if (IS_ERR(iovec))
        return PTR_ERR(iovec);
    size_t io_size = iovec_size(iovec, iovec_count);
    char *buf = io_buf_get(io_size);
    if (buf == NULL) {
        free(iovec);
        return _ENOMEM;
    }

    lock(&fd->lock);
    ssize_t res;
    if (fd->ops->pread) {
        res = fd->ops->pread(fd, buf, io_size, off);
    } else if (fd->ops->lseek && fd->ops->read) {
        off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) >= 0) {
            res = fd->ops->read(fd, buf, io_size);
            off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
            assert(lseek_res >= 0);
        }
    } else {
        res = _ESPIPE;
    }
    unlock(&fd->lock);
    if (res < 0)
        goto error;

    size_t offset = 0;
    size_t remaining = res;
    for (unsigned i = 0; i < iovec_count && remaining > 0; i++) {
        size_t chunk = iovec[i].len < remaining ? iovec[i].len : remaining;
        if (user_write(iovec[i].base, buf + offset, chunk)) {
            res = _EFAULT;
            goto error;
        }
        offset += chunk;
        remaining -= chunk;
    }

error:
    io_buf_put(buf);
    free(iovec);
    io_count(false, res);
    return res;
}

dword_t sys_pwritev(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count,
                    addr_t pos_l, dword_t pos_h) {
    off_t_ off = pos_from_hilo(pos_l, pos_h);
    STRACE("pwritev(%d, %#x, %d, %lld)", fd_no, iovec_addr, iovec_count, (long long)off);
    FD_HELD fd = f_get_io_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    struct iovec_ *iovec = read_iovec(iovec_addr, iovec_count);
    if (IS_ERR(iovec))
        return PTR_ERR(iovec);
    size_t io_size = iovec_size(iovec, iovec_count);
    char *buf = io_buf_get(io_size);
    if (buf == NULL) {
        free(iovec);
        return _ENOMEM;
    }

    ssize_t res = 0;
    size_t offset = 0;
    for (unsigned i = 0; i < iovec_count; i++) {
        if (user_read(iovec[i].base, buf + offset, iovec[i].len)) {
            res = _EFAULT;
            goto error;
        }
        offset += iovec[i].len;
    }

    lock(&fd->lock);
    if (fd->ops->pwrite) {
        res = fd->ops->pwrite(fd, buf, io_size, off);
    } else if (fd->ops->lseek && fd->ops->write) {
        off_t_ saved_off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        if ((res = fd->ops->lseek(fd, off, LSEEK_SET)) >= 0) {
            res = fd->ops->write(fd, buf, io_size);
            off_t_ lseek_res = fd->ops->lseek(fd, saved_off, LSEEK_SET);
            assert(lseek_res >= 0);
        }
    } else {
        res = _ESPIPE;
    }
    unlock(&fd->lock);
    inotify_note_write(fd, res);

error:
    io_buf_put(buf);
    free(iovec);
    io_count(true, res);
    return res;
}

// preadv2/pwritev2 — preadv/pwritev plus a per-call flags word. pos == -1
// means "use the current file position" (stream form: same as readv/writev).
// Bun reads tty/pipe stdin through preadv2(fd, iov, n, -1, 0) and treats a
// raw ENOSYS as a dead stream — it tears down stdin and Claude Code's UI
// stops seeing keys — so these must exist even though the flags they add are
// mostly hints for us.
#define RWF_HIPRI_  0x1
#define RWF_DSYNC_  0x2
#define RWF_SYNC_   0x4
#define RWF_NOWAIT_ 0x8
#define RWF_APPEND_ 0x10

dword_t sys_preadv2(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count,
                    addr_t pos_l, dword_t pos_h, dword_t flags) {
    off_t_ off = pos_from_hilo(pos_l, pos_h);
    STRACE("preadv2(%d, %#x, %d, %lld, %#x)", fd_no, iovec_addr, iovec_count, (long long)off, flags);
    if (flags & ~(RWF_HIPRI_|RWF_NOWAIT_))
        return _EOPNOTSUPP;
    if (flags & RWF_NOWAIT_) {
        // Don't block: if no data is ready right now, fail with EAGAIN the
        // way Linux does for a NOWAIT read that would sleep.
        FD_HELD fd = f_get_io_retained(fd_no);
        if (fd == NULL)
            return _EBADF;
        if (fd->ops->poll && !(fd->ops->poll(fd) & POLL_READ))
            return _EAGAIN;
    }
    if (off == -1)
        return sys_readv(fd_no, iovec_addr, iovec_count);
    return sys_preadv(fd_no, iovec_addr, iovec_count, pos_l, pos_h);
}

dword_t sys_pwritev2(fd_t fd_no, addr_t iovec_addr, dword_t iovec_count,
                     addr_t pos_l, dword_t pos_h, dword_t flags) {
    off_t_ off = pos_from_hilo(pos_l, pos_h);
    STRACE("pwritev2(%d, %#x, %d, %lld, %#x)", fd_no, iovec_addr, iovec_count, (long long)off, flags);
    // DSYNC/SYNC are stronger durability than we provide anywhere else and
    // HIPRI is a hint; treat them all as best-effort. APPEND with an explicit
    // offset changes semantics, so refuse it rather than silently mis-write.
    if ((flags & RWF_APPEND_) && off != -1)
        return _EOPNOTSUPP;
    if (off == -1)
        return sys_writev(fd_no, iovec_addr, iovec_count);
    return sys_pwritev(fd_no, iovec_addr, iovec_count, pos_l, pos_h);
}

static int fd_ioctl(struct fd *fd, dword_t cmd, addr_t arg) {
    ssize_t size = -1;
    if (fd->ops->ioctl_size)
        size = fd->ops->ioctl_size(cmd);
    if (size < 0)
        return _ENOTTY;
    if (size == 0)
        return fd->ops->ioctl(fd, cmd, (void *) (uintptr_t) arg);

    // praying that this won't break
    char buf[size];
    if (user_read(arg, buf, size))
        return _EFAULT;
    int res = fd->ops->ioctl(fd, cmd, buf);
    if (res < 0)
        return res;
    if (user_write(arg, buf, size))
        return _EFAULT;
    return res;
}

static int set_nonblock(struct fd *fd, addr_t nb_addr) {
    dword_t nonblock;
    if (user_get(nb_addr, nonblock))
        return _EFAULT;
    int flags = fd_getflags(fd);
    if (nonblock)
        flags |= O_NONBLOCK_;
    else
        flags &= ~O_NONBLOCK_;
    return fd_setflags(fd, flags);
}

dword_t sys_ioctl(fd_t f, dword_t cmd, addr_t arg) {
    STRACE("ioctl(%d, 0x%x, 0x%llx)", f, cmd, (unsigned long long)arg);
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;

    switch (cmd) {
        case FIONBIO_:
            return set_nonblock(fd, arg);
        case FIOCLEX_:
            bit_set(f, current->files->cloexec);
            return 0;
        case FIONCLEX_:
            bit_clear(f, current->files->cloexec);
            return 0;
        case FIOASYNC_: {
            // O_ASYNC by ioctl (nginx, on its worker channels): remembered
            // in the flags; no SIGIO is ever sent (struct fd.owner).
            dword_t on;
            if (user_get(arg, on))
                return _EFAULT;
            if (on)
                fd->flags |= O_ASYNC_;
            else
                fd->flags &= ~O_ASYNC_;
            return 0;
        }
    }
    return fd_ioctl(fd, cmd, arg);
}

dword_t sys_getcwd(addr_t buf_addr, dword_t size) {
    STRACE("getcwd(%#x, %#x)", buf_addr, size);
    lock(&current->fs->lock);
    struct fd *wd = fd_retain(current->fs->pwd);
    unlock(&current->fs->lock);
    char pwd[MAX_PATH + 1];
    int err = generic_getpath(wd, pwd);
    fd_close(wd);
    if (err < 0)
        return err;
    path_from_root(pwd);

    if (strlen(pwd) + 1 > size)
        return _ERANGE;
    size = strlen(pwd) + 1;
    char *buf = malloc(size);
    if (buf == NULL)
        return _ENOMEM;
    strcpy(buf, pwd);
    STRACE(" \"%.*s\"", size, buf);
    dword_t res = size;
    if (user_write(buf_addr, buf, size))
        res = _EFAULT;
    free(buf);
    return res;
}

static struct fd *open_dir(const char *path) {
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, true);
    if (err < 0)
        return ERR_PTR(err);
    if (!S_ISDIR(stat.mode))
        return ERR_PTR(_ENOTDIR);
    // to go there, not to list it
    err = access_check(&stat, AC_X);
    if (err < 0)
        return ERR_PTR(err);
    return generic_open(path, O_PATH_ | O_DIRECTORY_, 0);
}

void fs_chdir(struct fs_info *fs, struct fd *fd) {
    lock(&fs->lock);
    struct fd *old = fs->pwd;
    fs->pwd = fd;
    unlock(&fs->lock);
    fd_close(old);
}

dword_t sys_chdir(addr_t path_addr) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("chdir(\"%s\")", path);

    struct fd *dir = open_dir(path);
    if (IS_ERR(dir))
        return PTR_ERR(dir);
    fs_chdir(current->fs, dir);
    return 0;
}

static int may_enter(struct fd *dir) {
    struct statbuf stat;
    if (dir->mount == NULL || dir->mount->fs->fstat(dir, &stat) < 0 || !S_ISDIR(stat.mode))
        return _ENOTDIR;
    return access_check(&stat, AC_X);
}

dword_t sys_fchdir(fd_t f) {
    STRACE("fchdir(%d)", f);
    FD_HELD dir = f_get_retained(f);
    if (dir == NULL)
        return _EBADF;
    if (!S_ISDIR(dir->type))
        return _ENOTDIR;
    dir->refcount++;
    int err = may_enter(dir);
    if (err < 0) {
        fd_close(dir);
        return err;
    }
    fs_chdir(current->fs, dir);
    return 0;
}

dword_t sys_chroot(addr_t path_addr) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("chroot(\"%s\")", path);

    struct fd *dir = open_dir(path);
    if (IS_ERR(dir))
        return PTR_ERR(dir);
    if (!is_root_here()) {
        fd_close(dir);
        return _EPERM;
    }
    lock(&current->fs->lock);
    struct fd *old = current->fs->root;
    current->fs->root = dir;
    current->fs->chrooted = true;
    unlock(&current->fs->lock);
    fd_close(old);
    return 0;
}

dword_t sys_umask(dword_t mask) {
    STRACE("umask(0%o)", mask);
    struct fs_info *fs = current->fs;
    lock(&fs->lock);
    mode_t_ old_umask = fs->umask;
    fs->umask = ((mode_t_) mask) & 0777;
    unlock(&fs->lock);
    return old_umask;
}

static int mount_statfs(struct mount *mount, struct statfsbuf *stat) {
    int err = 0;
    if (mount->fs->statfs)
        err = mount->fs->statfs(mount, stat);
    if (stat->type == 0)
        stat->type = mount->fs->magic;
    return err;
}

static int_t statfs_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = buf.fsid,
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

static int_t statfs64_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs64_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = buf.fsid,
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

dword_t sys_statfs(addr_t path_addr, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    if (user_read_string(path_addr, path_raw, sizeof(path_raw)))
        return _EFAULT;
    STRACE("statfs(\"%s\", %#x)", path_raw, buf_addr);
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_statfs64(addr_t path_addr, dword_t buf_size, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    if (user_read_string(path_addr, path_raw, sizeof(path_raw)))
        return _EFAULT;
    STRACE("statfs64(\"%s\", %d, %#x)", path_raw, buf_size, buf_addr);
    if (buf_size != sizeof(struct statfs64_))
        return _EINVAL;
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs64_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_fstatfs(fd_t f, addr_t buf_addr) {
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs_mount(fd->mount, buf_addr);
}

dword_t sys_fstatfs64(fd_t f, addr_t buf_addr) {
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs64_mount(fd->mount, buf_addr);
}

#if defined(GUEST_64BIT)
// ARM64 uses statfs (not statfs64) with a different structure layout
// The structure uses 64-bit fields throughout (LP64 ABI)
static int_t statfs_arm64_mount(struct mount *mount, addr_t buf_addr) {
    struct statfsbuf buf = {};
    int err = mount_statfs(mount, &buf);
    if (err < 0)
        return err;
    struct statfs_arm64_ out_buf = {
        .type = buf.type,
        .bsize = buf.bsize,
        .blocks = buf.blocks,
        .bfree = buf.bfree,
        .bavail = buf.bavail,
        .files = buf.files,
        .ffree = buf.ffree,
        .fsid = {buf.fsid & 0xFFFFFFFF, buf.fsid >> 32},
        .namelen = buf.namelen,
        .frsize = buf.frsize,
        .flags = buf.flags,
    };
    if (user_put(buf_addr, out_buf))
        return _EFAULT;
    return 0;
}

dword_t sys_statfs_arm64(addr_t path_addr, addr_t buf_addr) {
    char path_raw[MAX_PATH];
    if (user_read_string(path_addr, path_raw, sizeof(path_raw)))
        return _EFAULT;
    STRACE("statfs(\"%s\", %#llx)", path_raw, (unsigned long long)buf_addr);
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = mount_find(path);
    err = statfs_arm64_mount(mount, buf_addr);
    mount_release(mount);
    return err;
}

dword_t sys_fstatfs_arm64(fd_t f, addr_t buf_addr) {
    STRACE("fstatfs(%d, %#llx)", f, (unsigned long long)buf_addr);
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    return statfs_arm64_mount(fd->mount, buf_addr);
}
#endif

dword_t sys_flock(fd_t f, dword_t operation) {
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    // shared, exclusive or none, each with or without waiting; not two, nor nothing
    dword_t which = operation & ~4;
    if (which != 1 && which != 2 && which != 8)
        return _EINVAL;
    // TODO: POSIX doesn't allow flock to fail in this way. The check is here
    // because a segfault is worse.
    if (fd->mount->fs->flock == NULL)
        return _EBADF;
    return fd->mount->fs->flock(fd, operation);
}

static dword_t sys_utime_common(fd_t at_f, addr_t path_addr, struct timespec atime, struct timespec mtime, dword_t flags) {
    char path[MAX_PATH];
    if (path_addr != 0)
        if (user_read_string(path_addr, path, sizeof(path)))
            return _EFAULT;
    bool by_fd = path_addr != 0 && flags & AT_EMPTY_PATH_ && path[0] == '\0';
    if (path_addr != 0)
        empty_path_is_fd(path, flags);
    STRACE("utimensat(%d, %s, {{%lld, %lld}, {%lld, %lld}}, %d)", at_f, path,
            (long long)atime.tv_sec, (long long)atime.tv_nsec,
            (long long)mtime.tv_sec, (long long)mtime.tv_nsec, flags);
    FD_HELD at = at_fd(at_f, path_addr != 0 ? path : NULL);
    if (at == NULL)
        return _EBADF;

    // futimens: the file itself, whatever its path names by now (it may be
    // removed, renamed or replaced)
    if ((path_addr == 0 || by_fd) && at != AT_PWD) {
        int err = generic_futime(at, atime, mtime);
        if (err != _EOPNOTSUPP)
            return err;
    }

    bool follow_links = flags & AT_SYMLINK_NOFOLLOW_ ? false : true;
    return generic_utime(at, path_addr != 0 ? path : ".", atime, mtime, follow_links);
}

// "now" and "leave it" have other values on the host
#define UTIME_NOW_ 0x3fffffff
#define UTIME_OMIT_ 0x3ffffffe
static int convert_utime(struct timespec_ t, struct timespec *ts) {
    *ts = convert_timespec(t);
    if (t.nsec == UTIME_NOW_)
        *ts = (struct timespec) {.tv_nsec = UTIME_NOW};
    else if (t.nsec == UTIME_OMIT_)
        *ts = (struct timespec) {.tv_nsec = UTIME_OMIT};
    else if (ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000)
        return _EINVAL;
    return 0;
}

dword_t sys_utimensat(fd_t at_f, addr_t path_addr, addr_t times_addr, dword_t flags) {
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = (struct timespec) {.tv_nsec = UTIME_NOW};
    } else {
        struct timespec_ times[2];
        if (user_get(times_addr, times))
            return _EFAULT;
        int err = convert_utime(times[0], &atime);
        if (err >= 0)
            err = convert_utime(times[1], &mtime);
        if (err < 0)
            return err;
        if (times[0].nsec == UTIME_OMIT_ && times[1].nsec == UTIME_OMIT_)
            return 0;
    }
    return sys_utime_common(at_f, path_addr, atime, mtime, flags);
}

dword_t sys_utimes(addr_t path_addr, addr_t times_addr) {
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = (struct timespec) {.tv_nsec = UTIME_NOW};
    } else {
        struct timeval_ times[2];
        if (user_get(times_addr, times))
            return _EFAULT;
        atime = convert_timeval(times[0]);
        mtime = convert_timeval(times[1]);
    }
    return sys_utime_common(AT_FDCWD_, path_addr, atime, mtime, 0);
}

dword_t sys_utime(addr_t path_addr, addr_t times_addr) {
    struct timespec atime;
    struct timespec mtime;
    if (times_addr == 0) {
        atime = mtime = timespec_now(CLOCK_REALTIME);
    } else {
        struct utimbuf_ {
            time_t_ actime;
            time_t_ modtime;
        } times;
        if (user_get(times_addr, times))
            return _EFAULT;
        atime.tv_sec = times.actime;
        atime.tv_nsec = 0;
        mtime.tv_sec = times.modtime;
        mtime.tv_nsec = 0;
    }
    return sys_utime_common(AT_FDCWD_, path_addr, atime, mtime, 0);
}

static int generic_fsetattr(struct fd *fd, struct attr attr) {
    if (attr.type != attr_size && vfsmount_readonly(fd->place))
        return _EROFS;
    if (fd->mount->fs->fsetattr == NULL)
        return _EPERM;
    int err = 0;
    // (cutting it takes a descriptor that writes, which its callers look at)
    if (attr.type != attr_size && fs_checks_owners(fd->mount)) {
        struct statbuf stat;
        err = fd->mount->fs->fstat(fd, &stat);
        if (err >= 0)
            err = attr_check(&stat, attr);
        if (err < 0)
            return err;
        if (attr.type == attr_mode && !in_group(stat.gid) && !root_over(&stat))
            attr.mode &= ~S_ISGID;
    }
    err = fd->mount->fs->fsetattr(fd, attr);
    if (err >= 0 && inotify_active())
        inotify_fd_event(fd, attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_);
    // as generic_setattrat: what path walks know of a directory
    if (err >= 0 && attr.type != attr_size)
        path_cache_invalidate();
    return err;
}

dword_t sys_fchmod(fd_t f, dword_t mode) {
    STRACE("fchmod(%d, %o)", f, mode);
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    mode &= ~S_IFMT;
    return generic_fsetattr(fd, make_attr(mode, mode));
}

dword_t sys_fchmodat(fd_t at_f, addr_t path_addr, dword_t mode) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("fchmodat(%d, \"%s\", %o)", at_f, path, mode);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    mode &= ~S_IFMT;
    return generic_setattrat(at, path, make_attr(mode, mode), true);
}

// fchmodat() of glibc and musl with AT_SYMLINK_NOFOLLOW. Without it glibc 2.39+
// opens the file with O_PATH instead, which fails on a symlink with ELOOP:
// GNU tar as root then gave up on every archive with a symlink in it.
dword_t sys_fchmodat2(fd_t at_f, addr_t path_addr, dword_t mode, dword_t flags) {
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    if (flags & AT_EMPTY_PATH_ && path[0] == '\0' && at_f != AT_FDCWD_)
        return sys_fchmod(at_f, mode);
    if (!(flags & AT_SYMLINK_NOFOLLOW_) && path[0] != '\0')
        return sys_fchmodat(at_f, path_addr, mode);
    empty_path_is_fd(path, flags);
    STRACE("fchmodat2(%d, \"%s\", %o, %#x)", at_f, path, mode, flags);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    struct statbuf stat;
    int err = generic_statat(at, path, &stat, false);
    if (err < 0)
        return err;
    if (S_ISLNK(stat.mode))
        return _EOPNOTSUPP;   // a symlink has no mode of its own
    mode &= ~S_IFMT;
    return generic_setattrat(at, path, make_attr(mode, mode), false);
}

dword_t sys_chmod(addr_t path_addr, dword_t mode) {
    return sys_fchmodat(AT_FDCWD_, path_addr, mode);
}

// A program that changes hands is no longer one that runs as its owner.
static bool loses_setid(struct statbuf *stat) {
    return S_ISREG(stat->mode) && (stat->mode & S_ISUID || (stat->mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP));
}
static mode_t_ without_setid(mode_t_ mode) {
    return mode & 07777 & ~(S_ISUID | (mode & S_IXGRP ? S_ISGID : 0));
}

// A guest's numbers to the kernel's, -1 (leave it) as it is.
static bool owners_from(uid_t_ *owner, uid_t_ *group) {
    uid_t_ from[] = {uid_from(*owner), gid_from(*group)};
    if ((*owner != (uid_t_) -1 && from[0] == (uid_t_) -1) || (*group != (uid_t_) -1 && from[1] == (uid_t_) -1))
        return false;
    *owner = from[0];
    *group = from[1];
    return true;
}

dword_t sys_fchown32(fd_t f, uid_t_ owner, uid_t_ group) {
    STRACE("fchown(%d, %d, %d)", f, owner, group);
    if (!owners_from(&owner, &group))
        return _EINVAL;
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    // realfs can't change ownership on host, silently succeed
    if (fd->mount->fs == &realfs)
        return 0;
    int err;
    if (owner != (uid_t) -1) {
        err = generic_fsetattr(fd, make_attr(uid, owner));
        if (err < 0)
            return err;
    }
    if (group != (uid_t) -1) {
        err = generic_fsetattr(fd, make_attr(gid, group));
        if (err < 0)
            return err;
    }
    struct statbuf stat;
    if (fd->mount->fs->fstat(fd, &stat) >= 0 && loses_setid(&stat) && fd->mount->fs->fsetattr != NULL)
        return fd->mount->fs->fsetattr(fd, make_attr(mode, without_setid(stat.mode)));
    return 0;
}

dword_t sys_fchownat(fd_t at_f, addr_t path_addr, dword_t owner, dword_t group, int flags) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("fchownat(%d, \"%s\", %d, %d, %d)", at_f, path, owner, group, flags);
    if (flags & ~(AT_SYMLINK_NOFOLLOW_ | AT_EMPTY_PATH_))
        return _EINVAL;
    // the fd rather than its path: the file may have none any more
    if (flags & AT_EMPTY_PATH_ && path[0] == '\0' && at_f != AT_FDCWD_)
        return sys_fchown32(at_f, owner, group);
    empty_path_is_fd(path, flags);
    if (!owners_from(&owner, &group))
        return _EINVAL;
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    // realfs can't change ownership on host, silently succeed
    if (at != AT_PWD && at->mount->fs == &realfs)
        return 0;
    int err;
    bool follow_links = flags & AT_SYMLINK_NOFOLLOW_ ? false : true;
    // nothing to change, but it has to be there
    if (owner == (uid_t) -1 && group == (uid_t) -1) {
        struct statbuf stat;
        return generic_statat(at, path, &stat, follow_links);
    }
    if (owner != (uid_t) -1) {
        err = generic_setattrat(at, path, make_attr(uid, owner), follow_links);
        if (err < 0)
            return err;
    }
    if (group != (uid_t) -1) {
        err = generic_setattrat(at, path, make_attr(gid, group), follow_links);
        if (err < 0)
            return err;
    }
    struct statbuf stat;
    if (generic_statat(at, path, &stat, follow_links) >= 0 && loses_setid(&stat))
        return generic_setattrat(at, path, make_attr(mode, without_setid(stat.mode)), follow_links);
    return 0;
}

dword_t sys_chown32(addr_t path_addr, uid_t_ owner, uid_t_ group) {
    return sys_fchownat(AT_FDCWD_, path_addr, owner, group, 0);
}

dword_t sys_lchown(addr_t path_addr, uid_t_ owner, uid_t_ group) {
    return sys_fchownat(AT_FDCWD_, path_addr, owner, group, AT_SYMLINK_NOFOLLOW_);
}

#ifdef GUEST_64BIT
// ARM64: 64-bit values passed in single registers
dword_t sys_truncate64(addr_t path_addr, off_t_ size) {
    STRACE("truncate64(%#x, %lld [0x%llx])", path_addr, (long long)size, (unsigned long long)size);
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    return generic_setattrat(AT_PWD, path, make_attr(size, size), true);
}

dword_t sys_ftruncate64(fd_t f, off_t_ size) {
    STRACE("ftruncate64(%d, %lld [0x%llx])", f, (long long)size, (unsigned long long)size);
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    return generic_fsetattr(fd, make_attr(size, size));
}

dword_t sys_fallocate(fd_t f, dword_t UNUSED(mode), off_t_ offset, off_t_ len) {
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    struct statbuf statbuf;
    int err = fd->mount->fs->fstat(fd, &statbuf);
    if (err < 0)
        return err;
    if ((uint64_t) offset + (uint64_t) len > statbuf.size)
        return generic_fsetattr(fd, make_attr(size, offset + len));
    return 0;
}
#else
// x86: 64-bit values split across two 32-bit registers
dword_t sys_truncate64(addr_t path_addr, dword_t size_low, dword_t size_high) {
    off_t_ size = ((qword_t) size_high << 32) | size_low;
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    return generic_setattrat(AT_PWD, path, make_attr(size, size), true);
}

dword_t sys_ftruncate64(fd_t f, dword_t size_low, dword_t size_high) {
    off_t_ size = ((qword_t) size_high << 32) | size_low;
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    return generic_fsetattr(fd, make_attr(size, size));
}

dword_t sys_fallocate(fd_t f, dword_t UNUSED(mode), dword_t offset_low, dword_t offset_high, dword_t len_low, dword_t len_high) {
    off_t_ offset = ((qword_t) offset_high << 32) | offset_low;
    off_t_ len = ((qword_t) len_high << 32) | len_low;
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    struct statbuf statbuf;
    int err = fd->mount->fs->fstat(fd, &statbuf);
    if (err < 0)
        return err;
    if ((uint64_t) offset + (uint64_t) len > statbuf.size)
        return generic_fsetattr(fd, make_attr(size, offset + len));
    return 0;
}
#endif

dword_t sys_mkdirat(fd_t at_f, addr_t path_addr, mode_t_ mode) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("mkdirat(%d, %s, 0%o)", at_f, path, mode);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    apply_umask(&mode);
    mode &= 0777;
    return generic_mkdirat(at, path, mode);
}

dword_t sys_mkdir(addr_t path_addr, mode_t_ mode) {
    return sys_mkdirat(AT_FDCWD_, path_addr, mode);
}

dword_t sys_rmdir(addr_t path_addr) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    STRACE("rmdir(%s)", path);
    return generic_rmdirat(AT_PWD, path);
}

dword_t sys_fsync(fd_t f) {
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL)
        return _EBADF;
    int err = 0;
    if (fd->ops->fsync)
        err = fd->ops->fsync(fd);
    return err;
}

// a few stubs
// sendfile, copy_file_range and splice: through a buffer, from *in_off (or
// where the file stands) to *out_off (likewise). What `out` does not take,
// like a non-blocking socket that is full, counts as not read: without that
// it was lost, and a server sending a file left holes in it. So `in` has to
// be a file that can go back, or `out` one that takes everything.
#define TRANSFER_MAX 0x7ffff000   // as Linux; a count over 4 GB must not wrap to 0
#define TRANSFER_BUF (64 * 1024)
static int_t transfer(struct fd *in, off_t_ *in_off, struct fd *out, off_t_ *out_off, addr_t count, bool once) {
    if (in_off != NULL ? in->ops->pread == NULL : in->ops->read == NULL && in->ops->pread == NULL)
        return _EINVAL;
    if (out_off != NULL ? out->ops->pwrite == NULL : out->ops->write == NULL && out->ops->pwrite == NULL)
        return _EINVAL;
    if (count > TRANSFER_MAX)
        count = TRANSFER_MAX;
    size_t size = count < TRANSFER_BUF ? count : TRANSFER_BUF;
    if (size == 0)
        return 0;
    char *buf = malloc(size);
    if (buf == NULL)
        return _ENOMEM;

    size_t total = 0;
    ssize_t err = 0;
    while (total < count) {
        size_t chunk = count - total < size ? count - total : size;
        bool by_read = in_off == NULL && in->ops->read != NULL;
        // An _EINTR is retried only when no guest signal is behind it: retrying
        // a pending one forever kept a SIGKILLed copy from ever returning.
        ssize_t nread;
        do {
            nread = by_read ? in->ops->read(in, buf, chunk) :
                in->ops->pread(in, buf, chunk, in_off != NULL ? *in_off : (off_t_) in->offset);
        } while (nread == _EINTR && realfs_eintr_retry());
        if (nread <= 0) {
            err = nread;
            break;
        }

        bool by_write = out_off == NULL && out->ops->write != NULL;
        ssize_t nwritten;
        do {
            nwritten = by_write ? out->ops->write(out, buf, nread) :
                out->ops->pwrite(out, buf, nread, out_off != NULL ? *out_off : (off_t_) out->offset);
        } while (nwritten == _EINTR && realfs_eintr_retry());
        ssize_t taken = nwritten > 0 ? nwritten : 0;
        if (in_off != NULL)
            *in_off += taken;
        else if (!by_read)
            in->offset += taken;
        else if (taken < nread && in->ops->lseek != NULL)
            in->ops->lseek(in, taken - nread, LSEEK_CUR);
        if (out_off != NULL)
            *out_off += taken;
        else if (!by_write)
            out->offset += taken;
        total += taken;
        if (nwritten < nread) {
            err = nwritten < 0 ? nwritten : 0;
            break;
        }
        if (once || !realfs_eintr_retry())
            break;
    }
    free(buf);
    inotify_note_write(out, total);
    return total > 0 ? (int_t) total : (int_t) err;
}

dword_t sys_sendfile(fd_t out_fd, fd_t in_fd, addr_t offset_addr, addr_t count) {
    return sys_sendfile64(out_fd, in_fd, offset_addr, count);
}
dword_t sys_sendfile64(fd_t out_fd, fd_t in_fd, addr_t offset_addr, addr_t count) {
    STRACE("sendfile64(%d, %d, 0x%x, %lld)", out_fd, in_fd, offset_addr, (long long) count);
    FD_HELD in = f_get_io_retained(in_fd);
    if (in == NULL)
        return _EBADF;
    FD_HELD out = f_get_io_retained(out_fd);
    if (out == NULL)
        return _EBADF;
    if (!S_ISREG(in->type) && !S_ISBLK(in->type))
        return _EINVAL;

    off_t_ offset;
    if (offset_addr != 0 && user_get(offset_addr, offset))
        return _EFAULT;
    int_t res = transfer(in, offset_addr != 0 ? &offset : NULL, out, NULL, count, false);
    if (res >= 0 && offset_addr != 0 && user_put(offset_addr, offset))
        return _EFAULT;
    io_count(false, res);
    io_count(true, res);
    return res;
}

// Between a pipe and a file. Sockets stay _EINVAL, for which everyone has a
// fallback: bytes taken out of a pipe cannot go back in if the socket is full.
#define SPLICE_F_NONBLOCK_ 2
#define SPLICE_PIPE_MAX 16384   // what an empty pipe takes at once on Darwin
static bool fd_is_pipe(struct fd *fd) {
    return S_ISFIFO(fd->type) || S_ISFIFO(fd->stat.mode);
}
dword_t sys_splice(fd_t in_fd, addr_t in_off_addr, fd_t out_fd, addr_t out_off_addr, addr_t count, dword_t flags) {
    STRACE("splice(%d, 0x%x, %d, 0x%x, %lld, %d)", in_fd, in_off_addr, out_fd, out_off_addr, (long long) count, flags);
    FD_HELD in = f_get_io_retained(in_fd);
    FD_HELD out = f_get_io_retained(out_fd);
    if (in == NULL || out == NULL)
        return _EBADF;
    bool from_pipe = fd_is_pipe(in), to_pipe = fd_is_pipe(out);
    if ((from_pipe && in_off_addr != 0) || (to_pipe && out_off_addr != 0))
        return _ESPIPE;
    if (from_pipe == to_pipe || !S_ISREG(from_pipe ? out->type : in->type))
        return _EINVAL;
    if (flags & SPLICE_F_NONBLOCK_ && count > 0) {
        struct fd *pipe = from_pipe ? in : out;
        if (pipe->ops->poll != NULL && !(pipe->ops->poll(pipe) & (from_pipe ? POLL_READ | POLL_HUP : POLL_WRITE | POLL_ERR)))
            return _EAGAIN;
    }

    off_t_ in_off, out_off;
    if ((in_off_addr != 0 && user_get(in_off_addr, in_off)) ||
            (out_off_addr != 0 && user_get(out_off_addr, out_off)))
        return _EFAULT;
    if (to_pipe && count > SPLICE_PIPE_MAX)
        count = SPLICE_PIPE_MAX;
    int_t res = transfer(in, in_off_addr != 0 ? &in_off : NULL, out, out_off_addr != 0 ? &out_off : NULL, count, true);
    if (res >= 0 && ((in_off_addr != 0 && user_put(in_off_addr, in_off)) ||
            (out_off_addr != 0 && user_put(out_off_addr, out_off))))
        return _EFAULT;
    io_count(false, res);
    io_count(true, res);
    return res;
}

dword_t sys_copy_file_range(fd_t in_fd, addr_t in_off_addr, fd_t out_fd,
        addr_t out_off_addr, addr_t len, uint_t flags) {
    STRACE("copy_file_range(%d, 0x%x, %d, 0x%x, %lld, %d)", in_fd, in_off_addr, out_fd, out_off_addr, (long long) len, flags);
    if (flags != 0)
        return _EINVAL;
    FD_HELD in = f_get_io_retained(in_fd);
    FD_HELD out = f_get_io_retained(out_fd);
    if (in == NULL || out == NULL)
        return _EBADF;
    if (S_ISDIR(in->type) || S_ISDIR(out->type))
        return _EISDIR;
    if (!S_ISREG(in->type) || !S_ISREG(out->type))
        return _EINVAL;

    off_t_ in_off, out_off;
    if ((in_off_addr != 0 && user_get(in_off_addr, in_off)) ||
            (out_off_addr != 0 && user_get(out_off_addr, out_off)))
        return _EFAULT;
    int_t res = transfer(in, in_off_addr != 0 ? &in_off : NULL, out, out_off_addr != 0 ? &out_off : NULL, len, false);
    if (res >= 0 && ((in_off_addr != 0 && user_put(in_off_addr, in_off)) ||
            (out_off_addr != 0 && user_put(out_off_addr, out_off))))
        return _EFAULT;
    io_count(false, res);
    io_count(true, res);
    return res;
}

// [xattr] Extended attribute syscalls (setxattr ... fremovexattr), backed by
// the kernel's own store (fs/xattr.c). They used to answer EOPNOTSUPP, and
// programs that clear a secret file's POSIX ACL and then require getxattr to
// say ENODATA (asc's web session cache) failed closed.
//
// Namespaces as on Linux: user.* (regular files and directories, read/write
// permission on the file), trusted.* (root only; hidden from others'
// listxattr), security.*, and of system.* only the two POSIX ACL names; any
// other name is EOPNOTSUPP. A POSIX ACL is checked for its format; setting an
// access ACL updates the file's mode bits as Linux does, and an ACL of the
// three base entries only is not kept (it is the mode). The named entries of
// an ACL are stored but not enforced on access.
struct xattr_target {
    struct mount *mount;
    char path[MAX_PATH];
    struct fd *fd;
    bool release_mount;
    bool close_fd, readonly;
    struct statbuf stat;
};

static void xattr_target_release(struct xattr_target *t) {
    if (t->release_mount)
        mount_release(t->mount);
    if (t->close_fd)
        fd_close(t->fd);
}

static int xattr_target_path(addr_t path_addr, bool follow, struct xattr_target *t) {
    char raw[MAX_PATH];
    if (user_read_string(path_addr, raw, sizeof(raw)))
        return _EFAULT;
    int err = path_normalize(AT_PWD, raw, t->path, follow ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    bool in_proc = false;
    if (err >= 0) {
        t->mount = find_mount_to_write(t->path, &t->readonly);
        t->release_mount = true;
        in_proc = t->mount->fs == &procfs;
        err = t->mount->fs->stat(t->mount, t->path, &t->stat);
    }
    if (err == _ENOENT && follow && (!t->release_mount || in_proc)) {
        // a /proc/self/fd/N link to a pipe or socket (see generic_openat)
        extern struct fd *proc_magic_fd(struct fd *at, const char *path_raw);
        struct fd *fd = proc_magic_fd(AT_PWD, raw);
        if (fd != NULL) {
            xattr_target_release(t);
            *t = (struct xattr_target) {0};
            t->fd = fd;
            t->close_fd = true;
            t->mount = fd->mount;
            err = fd->mount->fs->fstat(fd, &t->stat);
        }
    }
    if (err < 0)
        xattr_target_release(t);
    return err;
}

static int xattr_target_fd(fd_t f, struct xattr_target *t) {
    struct fd *fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->mount == NULL || fd->mount->fs->fstat == NULL) {
        fd_close(fd);
        return _ENOTSUP;
    }
    t->fd = fd;
    t->close_fd = true;
    t->mount = fd->mount;
    t->readonly = vfsmount_readonly(fd->place);
    int err = fd->mount->fs->fstat(fd, &t->stat);
    if (err < 0)
        xattr_target_release(t);
    return err;
}

#define XATTR_ACL_ACCESS "system.posix_acl_access"
#define XATTR_ACL_DEFAULT "system.posix_acl_default"

enum xattr_ns { XATTR_NS_USER, XATTR_NS_TRUSTED, XATTR_NS_SECURITY, XATTR_NS_ACL };

// Reads and classifies the name. Too long or empty: ERANGE; a bare prefix:
// EINVAL; an unknown namespace: EOPNOTSUPP.
static int xattr_read_name(addr_t name_addr, char *name, enum xattr_ns *ns) {
    if (user_read_string(name_addr, name, XATTR_NAME_MAX_ + 1))
        return _EFAULT;
    if (memchr(name, '\0', XATTR_NAME_MAX_ + 1) == NULL || name[0] == '\0')
        return _ERANGE;
    static const struct { const char *prefix; enum xattr_ns ns; } spaces[] = {
        {"user.", XATTR_NS_USER}, {"trusted.", XATTR_NS_TRUSTED}, {"security.", XATTR_NS_SECURITY},
    };
    for (size_t i = 0; i < sizeof(spaces) / sizeof(spaces[0]); i++) {
        size_t n = strlen(spaces[i].prefix);
        if (strncmp(name, spaces[i].prefix, n) == 0) {
            if (name[n] == '\0')
                return _EINVAL;
            *ns = spaces[i].ns;
            return 0;
        }
    }
    if (strcmp(name, XATTR_ACL_ACCESS) == 0 || strcmp(name, XATTR_ACL_DEFAULT) == 0) {
        *ns = XATTR_NS_ACL;
        return 0;
    }
    return _ENOTSUP;
}

// want: 4 read, 2 write, as in the mode bits.
static bool xattr_may(const struct statbuf *st, unsigned want) {
    if (root_over(st))
        return true;
    unsigned bits = st->mode;
    if (current->euid == st->uid)
        bits >>= 6;
    else if (in_group(st->gid))
        bits >>= 3;
    return (bits & want) == want;
}

// Linux's xattr_permission. Reading a name the file cannot carry is ENODATA,
// writing it EPERM.
static int xattr_permission(const struct xattr_target *t, enum xattr_ns ns, const char *name, bool write) {
    if (write && t->readonly)
        return _EROFS;
    switch (ns) {
        case XATTR_NS_TRUSTED:
            if (!superuser())
                return write ? _EPERM : _ENODATA;
            return 0;
        case XATTR_NS_USER:
            if (!S_ISREG(t->stat.mode) && !S_ISDIR(t->stat.mode))
                return write ? _EPERM : _ENODATA;
            if (!xattr_may(&t->stat, write ? 2 : 4))
                return _EACCES;
            return 0;
        case XATTR_NS_ACL:
            if (strcmp(name, XATTR_ACL_DEFAULT) == 0 && !S_ISDIR(t->stat.mode))
                return write ? _EACCES : _ENODATA;
            if (write && !root_over(&t->stat) && current->euid != t->stat.uid)
                return _EPERM;
            return 0;
        case XATTR_NS_SECURITY:
            if (write && !root_over(&t->stat) && current->euid != t->stat.uid)
                return _EPERM;
            return 0;
    }
    return 0;
}

// POSIX ACL xattr format (linux/posix_acl_xattr.h): a 4-byte version 2
// header, then 8-byte entries {u16 tag, u16 perm, u32 id}.
#define ACL_USER_OBJ_ 0x01
#define ACL_USER_ 0x02
#define ACL_GROUP_OBJ_ 0x04
#define ACL_GROUP_ 0x08
#define ACL_MASK_ 0x10
#define ACL_OTHER_ 0x20

// Checks the ACL; for an access ACL, *mode_out gets the mode bits it implies
// and *extended whether it says more than the mode does.
static int xattr_acl_parse(const char *value, size_t size, bool access, mode_t_ mode, mode_t_ *mode_out, bool *extended) {
    if (size < 4 || (size - 4) % 8 != 0)
        return _EINVAL;
    uint32_t version;
    memcpy(&version, value, 4);
    if (version != 2)
        return _EINVAL;
    size_t count = (size - 4) / 8;
    int user_obj = -1, group_obj = -1, mask = -1, other = -1;
    bool named = false;
    for (size_t i = 0; i < count; i++) {
        uint16_t tag, perm;
        memcpy(&tag, value + 4 + i * 8, 2);
        memcpy(&perm, value + 4 + i * 8 + 2, 2);
        if (perm & ~7)
            return _EINVAL;
        switch (tag) {
            case ACL_USER_OBJ_: if (user_obj >= 0) return _EINVAL; user_obj = perm; break;
            case ACL_GROUP_OBJ_: if (group_obj >= 0) return _EINVAL; group_obj = perm; break;
            case ACL_MASK_: if (mask >= 0) return _EINVAL; mask = perm; break;
            case ACL_OTHER_: if (other >= 0) return _EINVAL; other = perm; break;
            case ACL_USER_: case ACL_GROUP_: named = true; break;
            default: return _EINVAL;
        }
    }
    // An empty default ACL is allowed (it removes it); anything else needs
    // the three base entries, and named entries need a mask.
    if (count == 0 && !access)
        return 0;
    if (user_obj < 0 || group_obj < 0 || other < 0 || (named && mask < 0))
        return _EINVAL;
    *extended = named || mask >= 0;
    if (access) {
        int group_bits = mask >= 0 ? mask : group_obj;
        *mode_out = (mode & ~0777) | (user_obj << 6) | (group_bits << 3) | other;
    }
    return 0;
}

static int xattr_set_mode(struct xattr_target *t, mode_t_ mode) {
    struct attr attr = make_attr(mode, mode & ~S_IFMT);
    if (t->fd != NULL)
        return generic_fsetattr(t->fd, attr);
    if (t->mount->fs->setattr == NULL)
        return _EPERM;
    int err = t->mount->fs->setattr(t->mount, t->path, attr);
    if (err >= 0)
        path_cache_invalidate();
    return err;
}

static dword_t xattr_set(struct xattr_target *t, addr_t name_addr, addr_t value_addr, dword_t size, dword_t flags) {
    char name[XATTR_NAME_MAX_ + 1];
    enum xattr_ns ns;
    int err;
    if (flags & ~(XATTR_CREATE_ | XATTR_REPLACE_))
        return _EINVAL;
    if ((err = xattr_read_name(name_addr, name, &ns)) < 0)
        return err;
    if (size > XATTR_SIZE_MAX_)
        return _E2BIG;
    if ((err = xattr_permission(t, ns, name, true)) < 0)
        return err;
    char *value = NULL;
    if (size > 0) {
        value = malloc(size);
        if (value == NULL)
            return _ENOMEM;
        if (user_read(value_addr, value, size)) {
            free(value);
            return _EFAULT;
        }
    }
    if (ns == XATTR_NS_ACL) {
        bool access = strcmp(name, XATTR_ACL_ACCESS) == 0;
        mode_t_ mode = t->stat.mode;
        bool extended = false;
        err = xattr_acl_parse(value, size, access, t->stat.mode, &mode, &extended);
        if (err == 0 && access && (mode & 0777) != (t->stat.mode & 0777))
            err = xattr_set_mode(t, mode);
        // A base-only ACL is the mode itself; an empty default ACL removes it.
        if (err == 0 && ((access && !extended) || (!access && size == 4))) {
            if (flags & XATTR_CREATE_ && xattr_store_get(t->mount, t->stat.inode, name, NULL, 0) >= 0)
                err = _EEXIST;
            else
                xattr_store_remove(t->mount, t->stat.inode, name);
            free(value);
            return err;
        }
        if (err < 0) {
            free(value);
            return err;
        }
    }
    err = xattr_store_set(t->mount, t->stat.inode, name, value, size, flags);
    free(value);
    return err;
}

static dword_t xattr_get(struct xattr_target *t, addr_t name_addr, addr_t value_addr, dword_t size) {
    char name[XATTR_NAME_MAX_ + 1];
    enum xattr_ns ns;
    int err;
    if ((err = xattr_read_name(name_addr, name, &ns)) < 0)
        return err;
    if ((err = xattr_permission(t, ns, name, false)) < 0)
        return err;
    if (size > XATTR_SIZE_MAX_)
        size = XATTR_SIZE_MAX_;
    if (size == 0)
        return xattr_store_get(t->mount, t->stat.inode, name, NULL, 0);
    char *value = malloc(size);
    if (value == NULL)
        return _ENOMEM;
    ssize_t res = xattr_store_get(t->mount, t->stat.inode, name, value, size);
    if (res > 0 && user_write(value_addr, value, res))
        res = _EFAULT;
    free(value);
    return res;
}

static bool xattr_visible_to_current(const char *name) {
    return superuser() || strncmp(name, "trusted.", 8) != 0;
}

static dword_t xattr_list(struct xattr_target *t, addr_t list_addr, dword_t size) {
    if (size > XATTR_LIST_MAX_)
        size = XATTR_LIST_MAX_;
    if (size == 0)
        return xattr_store_list(t->mount, t->stat.inode, NULL, 0, xattr_visible_to_current);
    char *list = malloc(size);
    if (list == NULL)
        return _ENOMEM;
    ssize_t res = xattr_store_list(t->mount, t->stat.inode, list, size, xattr_visible_to_current);
    if (res > 0 && user_write(list_addr, list, res))
        res = _EFAULT;
    free(list);
    return res;
}

static dword_t xattr_remove(struct xattr_target *t, addr_t name_addr) {
    char name[XATTR_NAME_MAX_ + 1];
    enum xattr_ns ns;
    int err;
    if ((err = xattr_read_name(name_addr, name, &ns)) < 0)
        return err;
    if ((err = xattr_permission(t, ns, name, true)) < 0)
        return err;
    return xattr_store_remove(t->mount, t->stat.inode, name);
}

#define XATTR_PATH_CALL(follow, call) \
    struct xattr_target t = {}; \
    int err = xattr_target_path(path_addr, follow, &t); \
    if (err < 0) \
        return err; \
    dword_t res = call; \
    xattr_target_release(&t); \
    return res
#define XATTR_FD_CALL(call) \
    struct xattr_target t = {}; \
    int err = xattr_target_fd(f, &t); \
    if (err < 0) \
        return err; \
    dword_t res = call; \
    xattr_target_release(&t); \
    return res

dword_t sys_setxattr(addr_t path_addr, addr_t name_addr, addr_t value_addr, dword_t size, dword_t flags) {
    STRACE("setxattr(0x%x, 0x%x, 0x%x, %u, %u)", path_addr, name_addr, value_addr, size, flags);
    XATTR_PATH_CALL(true, xattr_set(&t, name_addr, value_addr, size, flags));
}
dword_t sys_lsetxattr(addr_t path_addr, addr_t name_addr, addr_t value_addr, dword_t size, dword_t flags) {
    STRACE("lsetxattr(0x%x, 0x%x, 0x%x, %u, %u)", path_addr, name_addr, value_addr, size, flags);
    XATTR_PATH_CALL(false, xattr_set(&t, name_addr, value_addr, size, flags));
}
dword_t sys_fsetxattr(fd_t f, addr_t name_addr, addr_t value_addr, dword_t size, dword_t flags) {
    STRACE("fsetxattr(%d, 0x%x, 0x%x, %u, %u)", f, name_addr, value_addr, size, flags);
    XATTR_FD_CALL(xattr_set(&t, name_addr, value_addr, size, flags));
}
dword_t sys_getxattr(addr_t path_addr, addr_t name_addr, addr_t value_addr, dword_t size) {
    STRACE("getxattr(0x%x, 0x%x, 0x%x, %u)", path_addr, name_addr, value_addr, size);
    XATTR_PATH_CALL(true, xattr_get(&t, name_addr, value_addr, size));
}
dword_t sys_lgetxattr(addr_t path_addr, addr_t name_addr, addr_t value_addr, dword_t size) {
    STRACE("lgetxattr(0x%x, 0x%x, 0x%x, %u)", path_addr, name_addr, value_addr, size);
    XATTR_PATH_CALL(false, xattr_get(&t, name_addr, value_addr, size));
}
dword_t sys_fgetxattr(fd_t f, addr_t name_addr, addr_t value_addr, dword_t size) {
    STRACE("fgetxattr(%d, 0x%x, 0x%x, %u)", f, name_addr, value_addr, size);
    XATTR_FD_CALL(xattr_get(&t, name_addr, value_addr, size));
}
dword_t sys_listxattr(addr_t path_addr, addr_t list_addr, dword_t size) {
    STRACE("listxattr(0x%x, 0x%x, %u)", path_addr, list_addr, size);
    XATTR_PATH_CALL(true, xattr_list(&t, list_addr, size));
}
dword_t sys_llistxattr(addr_t path_addr, addr_t list_addr, dword_t size) {
    STRACE("llistxattr(0x%x, 0x%x, %u)", path_addr, list_addr, size);
    XATTR_PATH_CALL(false, xattr_list(&t, list_addr, size));
}
dword_t sys_flistxattr(fd_t f, addr_t list_addr, dword_t size) {
    STRACE("flistxattr(%d, 0x%x, %u)", f, list_addr, size);
    XATTR_FD_CALL(xattr_list(&t, list_addr, size));
}
dword_t sys_removexattr(addr_t path_addr, addr_t name_addr) {
    STRACE("removexattr(0x%x, 0x%x)", path_addr, name_addr);
    XATTR_PATH_CALL(true, xattr_remove(&t, name_addr));
}
dword_t sys_lremovexattr(addr_t path_addr, addr_t name_addr) {
    STRACE("lremovexattr(0x%x, 0x%x)", path_addr, name_addr);
    XATTR_PATH_CALL(false, xattr_remove(&t, name_addr));
}
dword_t sys_fremovexattr(fd_t f, addr_t name_addr) {
    STRACE("fremovexattr(%d, 0x%x)", f, name_addr);
    XATTR_FD_CALL(xattr_remove(&t, name_addr));
}

#ifdef GUEST_64BIT
// ARM64: posix_fadvise64 (syscall 223)
// Advises the kernel about file access patterns.
// Since we don't do kernel I/O optimization, we can safely ignore these hints.
dword_t sys_fadvise64(fd_t f, uint64_t offset, uint64_t len, dword_t advice) {
    STRACE("fadvise64(%d, %llu, %llu, %d)", f, offset, len, advice);

    // Validate file descriptor
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;

    // All advice values are valid hints that we simply ignore
    // POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL, POSIX_FADV_RANDOM,
    // POSIX_FADV_NOREUSE, POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED

    return 0;  // Success - hint acknowledged (and ignored)
}

#else
// x86: fadvise64 has different signature/calling convention
dword_t sys_fadvise64(fd_t f, dword_t offset_low, dword_t offset_high,
                      dword_t len_low, dword_t len_high, dword_t advice) {
    uint64_t offset = ((uint64_t)offset_high << 32) | offset_low;
    uint64_t len = ((uint64_t)len_high << 32) | len_low;

    STRACE("fadvise64(%d, %llu, %llu, %d)", f, offset, len, advice);

    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;

    return 0;  // Success
}
#endif

// mincore (arm64 232, i386 218)
// Which pages of a mapping are in RAM: all of them, as far as the guest can
// tell. What is not mapped is ENOMEM: libunwind and others ask to find out
// whether an address can be read.
dword_t sys_mincore(addr_t addr, addr_t length, addr_t vec_addr) {
    STRACE("mincore(%#llx, %llu, %#llx)", (unsigned long long) addr,
           (unsigned long long) length, (unsigned long long) vec_addr);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    page_t start = PAGE(addr);
    pages_t pages = PAGE(length) + (PGOFFSET(length) != 0);
    if (start >= MEM_PAGES || pages > MEM_PAGES - start)
        return _ENOMEM;

    static const unsigned char ones[256] = { [0 ... 255] = 1 };
    for (pages_t done = 0; done < pages; ) {
        pages_t n = pages - done < sizeof(ones) ? pages - done : sizeof(ones);
        struct mem *mem = current->mem;
        read_wrlock(&mem->lock);
        for (pages_t i = 0; i < n; i++) {
            page_t page = start + done + i;
            if (mem_pt(mem, page) == NULL && mem_find_reservation(mem, page) == NULL) {
                read_wrunlock(&mem->lock);
                return _ENOMEM;
            }
        }
        read_wrunlock(&mem->lock);
        if (user_write(vec_addr + done, ones, n))
            return _EFAULT;
        done += n;
    }
    return 0;
}
