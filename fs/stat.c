#include <string.h>
#include <sys/stat.h>
#include <limits.h>

#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "kernel/ns.h"

struct newstat64 stat_convert_newstat64(struct statbuf stat) {
    struct newstat64 newstat;
    newstat.dev = stat.dev;
    newstat.fucked_ino = stat.inode;
    newstat.ino = stat.inode;
    newstat.mode = stat.mode;
    newstat.nlink = stat.nlink;
    newstat.uid = uid_nr(stat.uid);
    newstat.gid = gid_nr(stat.gid);
    newstat.rdev = stat.rdev;
    newstat.size = stat.size;
    newstat.blksize = stat.blksize;
    newstat.blocks = stat.blocks;
    newstat.atime = stat.atime;
    newstat.atime_nsec = stat.atime_nsec;
    newstat.mtime = stat.mtime;
    newstat.mtime_nsec = stat.mtime_nsec;
    newstat.ctime = stat.ctime;
    newstat.ctime_nsec = stat.ctime_nsec;
    return newstat;
}

// ARM64 stat conversion (128 bytes struct)
struct stat_arm64 stat_convert_arm64(struct statbuf stat) {
    struct stat_arm64 arm64stat = {};
    arm64stat.dev = stat.dev;
    arm64stat.ino = stat.inode;
    arm64stat.mode = stat.mode;
    arm64stat.nlink = stat.nlink;
    arm64stat.uid = uid_nr(stat.uid);
    arm64stat.gid = gid_nr(stat.gid);
    arm64stat.rdev = stat.rdev;
    arm64stat.__pad1 = 0;
    arm64stat.size = stat.size;
    arm64stat.blksize = stat.blksize;
    arm64stat.__pad2 = 0;
    arm64stat.blocks = stat.blocks;
    arm64stat.atime_ = stat.atime;
    arm64stat.atime_nsec = stat.atime_nsec;
    arm64stat.mtime_ = stat.mtime;
    arm64stat.mtime_nsec = stat.mtime_nsec;
    arm64stat.ctime_ = stat.ctime;
    arm64stat.ctime_nsec = stat.ctime_nsec;
    arm64stat.__unused4 = 0;
    arm64stat.__unused5 = 0;
    return arm64stat;
}

struct stat_x86_64 stat_convert_x86_64(struct statbuf stat) {
    struct stat_x86_64 out = {};
    out.dev = stat.dev;
    out.ino = stat.inode;
    out.nlink = stat.nlink;
    out.mode = stat.mode;
    out.uid = uid_nr(stat.uid);
    out.gid = gid_nr(stat.gid);
    out.rdev = stat.rdev;
    out.size = stat.size;
    out.blksize = stat.blksize;
    out.blocks = stat.blocks;
    out.atime_ = stat.atime;
    out.atime_nsec = stat.atime_nsec;
    out.mtime_ = stat.mtime;
    out.mtime_nsec = stat.mtime_nsec;
    out.ctime_ = stat.ctime;
    out.ctime_nsec = stat.ctime_nsec;
    return out;
}

int generic_statat(struct fd *at, const char *path_raw, struct statbuf *stat, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    struct mount *mount = NULL;
    if (err >= 0) {
        mount = find_mount_and_trim_path(path);
        memset(stat, 0, sizeof(*stat));
        err = mount->fs->stat(mount, path, stat);
    }
    // a /proc/self/fd/N link to a pipe or socket (see generic_openat)
    if (err == _ENOENT && follow_links && (mount == NULL || mount->fs == &procfs)) {
        extern struct fd *proc_magic_fd(struct fd *at, const char *path_raw);
        struct fd *fd = proc_magic_fd(at, path_raw);
        if (fd != NULL) {
            memset(stat, 0, sizeof(*stat));
            err = fd->mount->fs->fstat(fd, stat);
            fd_close(fd);
        }
    }
    if (mount != NULL)
        mount_release(mount);
    return err;
}

// TODO get rid of this and maybe everything else in the file
// Held: another thread may close it meanwhile.
static struct fd *at_fd(fd_t f, const char *path) {
    if (f == AT_FDCWD_ || path[0] == '/')   // the fd is not looked at for an absolute path (Linux)
        return AT_PWD;
    return f_get_retained(f);
}

static dword_t sys_stat_at(fd_t at_f, const char *path, addr_t statbuf_addr, bool follow_links) {
    int err;
    STRACE("stat(at=%d, path=\"%s\", statbuf=0x%x, follow_links=%d)", at_f, path, statbuf_addr, follow_links);
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;
    struct statbuf stat = {};
    if ((err = generic_statat(at, path, &stat, follow_links)) < 0)
        return err;
#if defined(GUEST_ARM64)
    struct stat_arm64 arm64stat = stat_convert_arm64(stat);
    if (user_put(statbuf_addr, arm64stat))
        return _EFAULT;
#elif defined(GUEST_X86_64)
    struct stat_x86_64 x64stat = stat_convert_x86_64(stat);
    if (user_put(statbuf_addr, x64stat))
        return _EFAULT;
#else
    struct newstat64 newstat = stat_convert_newstat64(stat);
    if (user_put(statbuf_addr, newstat))
        return _EFAULT;
#endif
    return 0;
}

static dword_t sys_stat_path(fd_t at_f, addr_t path_addr, addr_t statbuf_addr, bool follow_links) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    return sys_stat_at(at_f, path, statbuf_addr, follow_links);
}

dword_t sys_stat64(addr_t path_addr, addr_t statbuf_addr) {
    return sys_stat_path(AT_FDCWD_, path_addr, statbuf_addr, true);
}

dword_t sys_lstat64(addr_t path_addr, addr_t statbuf_addr) {
    return sys_stat_path(AT_FDCWD_, path_addr, statbuf_addr, false);
}

dword_t sys_fstat64(fd_t fd_no, addr_t statbuf_addr);

dword_t sys_fstatat64(fd_t at, addr_t path_addr, addr_t statbuf_addr, dword_t flags) {
    // [T-ish-fstatat-empty-path] glibc's ld.so stats each library it opens
    // with newfstatat(fd, "", buf, AT_EMPTY_PATH); without this every glibc
    // binary dies with "cannot stat shared object".
    if (flags & AT_EMPTY_PATH_) {
        char first;
        if (user_get(path_addr, first))
            return _EFAULT;
        if (first == '\0' && at != AT_FDCWD_)
            return sys_fstat64(at, statbuf_addr);
        if (first == '\0')
            return sys_stat_at(at, ".", statbuf_addr, true);
    }
    return sys_stat_path(at, path_addr, statbuf_addr, !(flags & AT_SYMLINK_NOFOLLOW_));
}

dword_t sys_fstat64(fd_t fd_no, addr_t statbuf_addr) {
    STRACE("fstat64(%d, 0x%x)", fd_no, statbuf_addr);
    FD_HELD fd = f_get_retained(fd_no);
    if (fd == NULL)
        return _EBADF;
    struct statbuf stat = {};
    int err = fd->mount->fs->fstat(fd, &stat);
    if (err < 0)
        return err;
#if defined(GUEST_ARM64)
    struct stat_arm64 arm64stat = stat_convert_arm64(stat);
    if (user_put(statbuf_addr, arm64stat))
        return _EFAULT;
#elif defined(GUEST_X86_64)
    struct stat_x86_64 x64stat = stat_convert_x86_64(stat);
    if (user_put(statbuf_addr, x64stat))
        return _EFAULT;
#else
    struct newstat64 newstat = stat_convert_newstat64(stat);
    if (user_put(statbuf_addr, newstat))
        return _EFAULT;
#endif
    return 0;
}

dword_t sys_statx(fd_t at_f, addr_t path_addr, int_t flags, uint_t mask, addr_t statx_addr) {
    char path[MAX_PATH];
    if (user_read_string(path_addr, path, sizeof(path)))
        return _EFAULT;
    FD_HELD at = at_fd(at_f, path);
    if (at == NULL)
        return _EBADF;

    STRACE("statx(at=%d, path=\"%s\", flags=%d, mask=%d, statx=0x%x)", at_f, path, flags, mask, statx_addr);

    struct statbuf stat = {};

    // (AT_FDCWD is no fd to look into: the path "." says the same)
    if ((flags & AT_EMPTY_PATH_) && strcmp(path, "") == 0 && at == AT_PWD)
        strcpy(path, ".");
    if ((flags & AT_EMPTY_PATH_) && strcmp(path, "") == 0) {
        struct fd *fd = at;
        int err = fd->mount->fs->fstat(fd, &stat);
        if (err < 0)
            return err;
    } else {
        bool follow_links = !(flags & AT_SYMLINK_NOFOLLOW_);
        int err = generic_statat(at, path, &stat, follow_links);
        if (err < 0)
            return err;
    }

    // for now, ignore the requested mask and just fill in the same fields as stat returns
    struct statx_ statx = {};
    statx.mask = STATX_BASIC_STATS_;
    statx.blksize = stat.blksize;
    statx.nlink = stat.nlink;
    statx.uid = uid_nr(stat.uid);
    statx.gid = gid_nr(stat.gid);
    statx.mode = stat.mode;
    statx.ino = stat.inode;
    statx.size = stat.size;
    statx.blocks = stat.blocks;
    statx.atime.sec = stat.atime;
    statx.atime.nsec = stat.atime_nsec;
    statx.mtime.sec = stat.mtime;
    statx.mtime.nsec = stat.mtime_nsec;
    statx.ctime.sec = stat.ctime;
    statx.ctime.nsec = stat.ctime_nsec;
    statx.rdev_major = dev_major(stat.rdev);
    statx.rdev_minor = dev_minor(stat.rdev);
    statx.dev_major = dev_major(stat.dev);
    statx.dev_minor = dev_minor(stat.dev);

    if (user_put(statx_addr, statx))
        return _EFAULT;
    return 0;
}
