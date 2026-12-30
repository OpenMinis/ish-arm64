#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/fifo.h"
#include "fs/pipenode.h"
#include "fs/real.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/dev.h"
#include "fs/notify.h"
#include "fs/xattr.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/errno.h"
#include "kernel/ns.h"

// What an inotify event says about a file that is about to change. Looked up
// only while something is being watched.
static bool notify_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    memset(stat, 0, sizeof(*stat));
    return mount->fs->stat(mount, path, stat) >= 0;
}

// ==== What the caller may do to a directory ====
// `path` is one in its mount, as the filesystems get it. For root all of these
// cost nothing.

static int folder_check(struct mount *mount, const char *path, struct statbuf *folder) {
    char name[MAX_PATH];
    strcpy(name, path);
    char *slash = strrchr(name, '/');
    if (slash == NULL)
        return 0;       // where it is mounted
    *slash = '\0';
    int err = mount->fs->stat(mount, name, folder);
    return err < 0 ? err : access_check(folder, AC_W | AC_X);
}

static int may_create(struct mount *mount, const char *path) {
    struct statbuf stat;
    // If it is there, that is the answer, which the filesystem gives.
    if (!fs_checks_owners(mount) || mount->fs->stat(mount, path, &stat) >= 0)
        return 0;
    return folder_check(mount, path, &stat);
}

// A file system without the call, which is /proc, /sys and /dev/pts: who makes a
// name hears that it is there, or cannot be; who takes one away, that there is
// none, or that it stays. ("mkdir -p /proc" asks for EEXIST.)
static int without(struct mount *mount, const char *path, bool makes) {
    struct statbuf stat = {};
    int err = mount->fs->stat(mount, path, &stat);
    if (makes)
        return err >= 0 ? _EEXIST : mount->fs == &procfs ? _ENOENT : _EPERM;
    return err < 0 ? err : _EPERM;
}

static int may_remove(struct mount *mount, const char *path, struct statbuf *stat) {
    struct statbuf folder = {0};
    int err = mount->fs->stat(mount, path, stat);
    if (err >= 0)
        err = folder_check(mount, path, &folder);
    if (err >= 0 && folder.mode & S_ISVTX && current->euid != stat->uid && current->euid != folder.uid && !root_over(stat))
        err = _EPERM;
    return err;
}

static int may_rename(struct mount *mount, const char *src, const char *dst) {
    if (!fs_checks_owners(mount))
        return 0;
    struct statbuf stat, over;
    int err = may_remove(mount, src, &stat);
    if (err < 0)
        return err;
    err = may_remove(mount, dst, &over);
    if (err == _ENOENT)
        err = may_create(mount, dst);
    const char *a = strrchr(src, '/'), *b = strrchr(dst, '/');
    // a directory that gets another one above it is written to
    if (err >= 0 && S_ISDIR(stat.mode) && a != NULL && b != NULL && (a - src != b - dst || memcmp(src, dst, a - src) != 0))
        err = access_check(&stat, AC_W);
    return err;
}

// What every file has that was opened by a path: its place, its inode and what
// it was at that moment. Takes over nothing; an error leaves it to be closed.
static int opened_at(struct fd *fd, struct mount *mount, struct vfsmount *place, struct statbuf *stat_out) {
    int err;
    fd->mount = mount;
    fd->place = place;
    struct statbuf stat;
    if (fd->inode != NULL) {
        // [T-ish-openat-inode-early-ref] The filesystem already took the
        // inode reference inside open() (fakefs does), so no concurrent
        // path removal can orphan the row under us and fstat needs no lock.
        // This is the hot path of a fork+exec storm: holding inodes_lock
        // across fakefs_fstat's SQLite read was the convoy that parked 26
        // threads here and 6 in inode_release (bt all, 2026-09-19) and
        // 1484 in the 2026-09-18 IPS.
        err = fd->mount->fs->fstat(fd, &stat);
        if (err < 0)
            return err;
    } else {
        // Filesystems that do not pre-acquire keep d57b6d26's guarantee:
        // "read the stat row" and "take the inode ref" are atomic against
        // inode_release / inode_check_orphaned under inodes_lock.
        lock(&inodes_lock); // TODO: don't do this
        err = fd->mount->fs->fstat(fd, &stat);
        if (err < 0) {
            unlock(&inodes_lock);
            return err;
        }
        fd->inode = inode_get_unlocked(mount, stat.inode);
        if (fd->inode == NULL) {
            unlock(&inodes_lock);
            err = _ENOMEM;
            return err;
        }
        unlock(&inodes_lock);
    }
    *stat_out = stat;
    return 0;
}

struct fd *place_open(struct vfsmount *place, const char *path, int flags) {
    struct mount *mount = place->mount;
    struct fd *fd = mount->fs->open(mount, path, flags, 0);
    if (IS_ERR(fd))
        return fd;
    mount_retain(mount);
    struct statbuf stat;
    int err = opened_at(fd, mount, vfsmount_retain(place), &stat);
    if (err < 0) {
        fd_close(fd);
        return ERR_PTR(err);
    }
    fd->fake_open_stat.valid = false;
    fd->open_stat = stat;
    fd->type = stat.mode & S_IFMT;
    fd->flags = flags;
    return fd;
}

// Where nothing can be written: what a call says that would make a name, or
// change the file that has it.
static int refused(struct mount *mount, const char *path, bool makes) {
    struct statbuf stat = {};
    int err = mount->fs->stat(mount, path, &stat);
    return makes ? (err >= 0 ? _EEXIST : _EROFS) : (err < 0 ? err : _EROFS);
}

struct fd *generic_openat(struct fd *at, const char *path_raw, int flags, int mode) {
    // O_PATH: a name for the file, not an open file. Linux looks at no other
    // flag with it, asks for no permission on the file, and opens anything:
    // a symlink itself with O_NOFOLLOW, a socket, a device nobody drives.
    bool path_only = flags & O_PATH_, to_run = flags & O_EXEC_;
    flags &= ~O_EXEC_;
    if (path_only)
        flags &= O_PATH_ | O_NOFOLLOW_ | O_DIRECTORY_ | O_CLOEXEC_;
    if (flags & O_RDWR_ && flags & O_WRONLY_)
        return ERR_PTR(_EINVAL);

    // TODO really, really, seriously reconsider what I'm doing with the strings
    char path[MAX_PATH];
    // O_NOFOLLOW has to be honored here rather than by handing the flag to the
    // host open(): path_normalize resolves the final component itself, so by
    // the time the fs open() runs the symlink is already gone. Leaving it
    // unresolved makes the S_ISLNK check below return ELOOP, as Linux does.
    // A file that must be new is not made where a link leads, either.
    bool stays = flags & O_NOFOLLOW_ || (flags & O_CREAT_ && flags & O_EXCL_);
    int err = path_normalize(at, path_raw, path,
            (stays ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW) |
            (flags & O_CREAT_ ? N_PARENT_DIR_WRITE : 0));
    // /proc/self/fd/N of a pipe or socket: the open file itself (sharing
    // its description, where Linux would make a new one on the same pipe).
    // Its link reads pipe:[N], which the walk takes for a name in the fd
    // directory: only a walk or an open in /proc that finds nothing asks
    // (asking first cost every open a readlink).
    extern struct fd *proc_magic_fd(struct fd *at, const char *path_raw);
    bool may_be_magic = !(flags & O_NOFOLLOW_);
    if (err == _ENOENT && may_be_magic) {
        struct fd *fd = proc_magic_fd(at, path_raw);
        if (fd != NULL)
            return fd;
    }
    if (err < 0)
        return ERR_PTR(err);
    // "name/" is a directory, and O_CREAT makes files
    if (flags & O_CREAT_ && path_raw[0] != '\0' && path_raw[strlen(path_raw) - 1] == '/')
        return ERR_PTR(_EISDIR);
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    struct vfsmount *place;
    struct mount *mount = find_mount_and_place(path, &place);
    struct statbuf before;
    bool existed = true;
    // To make a file where nothing can be written: one that is there is opened.
    if (!path_only && vfsmount_readonly(place)) {
        bool is_there = mount->fs->stat(mount, path, &before) >= 0;
        if (flags & O_CREAT_ && is_there && !(flags & O_EXCL_))
            flags &= ~O_CREAT_;
        if ((flags & O_CREAT_ && !is_there) || (is_there && (S_ISREG(before.mode) || S_ISDIR(before.mode)) &&
                (flags & (O_WRONLY_ | O_RDWR_) || (flags & O_TRUNC_)))) {
            vfsmount_release(place);
            mount_release(mount);
            return ERR_PTR(_EROFS);
        }
    }
    if (watched && flags & (O_CREAT_ | O_TRUNC_))
        existed = notify_stat(mount, path, &before);
    // Before the host cuts it or makes a new one.
    bool made = false;
    if (flags & (O_CREAT_ | O_TRUNC_) && !path_only && fs_checks_owners(mount)) {
        struct statbuf there;
        if (mount->fs->stat(mount, path, &there) < 0) {
            made = flags & O_CREAT_;
            err = made ? may_create(mount, path) : 0;
        } else if (S_ISREG(there.mode) && !(flags & O_CREAT_ && flags & O_EXCL_)) {
            err = access_check(&there, (flags & O_WRONLY_ ? 0 : AC_R) | (flags & (O_WRONLY_ | O_RDWR_ | O_TRUNC_) ? AC_W : 0));
        }
        if (err < 0) {
            vfsmount_release(place);
            mount_release(mount);
            return ERR_PTR(err);
        }
    }
    struct fd *fd = mount->fs->open(mount, path, flags, mode);
    if (IS_ERR(fd)) {
        // if an error happens after this point, fd_close will release the
        // mount, but right now we need to do it manually
        bool ask = PTR_ERR(fd) == _ENOENT && may_be_magic && mount->fs == &procfs;
        if (PTR_ERR(fd) == _ENOENT && flags & O_CREAT_ && mount->fs->mknod == NULL && mount->fs != &procfs)
            fd = ERR_PTR(_EACCES);
        vfsmount_release(place);
        mount_release(mount);
        if (ask) {
            struct fd *magic = proc_magic_fd(at, path_raw);
            if (magic != NULL)
                return magic;
        }
        return fd;
    }

    struct statbuf stat;
    err = opened_at(fd, mount, place, &stat);
    if (err < 0)
        goto error;
    // [T-ish-exec-fewer-meta-txns] Whatever the fs did with its open-time
    // stat cache, it must not outlive this open: a later fstat has to see
    // current metadata. Keep the stat itself for exec.
    fd->fake_open_stat.valid = false;
    fd->open_stat = stat;
    fd->type = stat.mode & S_IFMT;
    fd->flags = flags;

    int accmode;
    if (to_run) accmode = AC_X;
    else if (flags & O_RDWR_) accmode = AC_R | AC_W;
    else if (flags & O_WRONLY_) accmode = AC_W;
    else accmode = AC_R;
    // who made it has it open, whatever its mode says from then on
    err = path_only || (made && stat.uid == current->euid) ? 0 : access_check(&stat, accmode);
    if (err < 0)
        goto error;

    if (S_ISLNK(fd->type) && !(path_only && flags & O_NOFOLLOW_)) {
        // path_normalize should have resolved symlinks, but if it didn't,
        // return an error instead of crashing the whole app.
        err = _ELOOP;
        goto error;
    }
    // The host open of a FIFO did not wait for the other side, this does.
    // (fakefs's fd ops are realfs's with its own readdir: the poll op tells
    // a host-backed descriptor, as fs/poll.c does)
    // Where it is a name only, and no FIFO of the host's, the pipe is here.
    err = _ENOTDIR;
    if (S_ISFIFO(fd->type) && flags & O_DIRECTORY_)
        goto error;
    if (S_ISFIFO(fd->type) && !path_only) {
        struct stat host;
        bool is_hosts = fd->ops->poll == realfs_poll && fstat(fd->real_fd, &host) == 0 && S_ISFIFO(host.st_mode);
        err = is_hosts ? fifo_open(fd, flags) : pipe_node_open(fd, flags);
        if (err < 0)
            goto error;
    }
    if ((S_ISBLK(fd->type) || S_ISCHR(fd->type)) && !path_only) {
        int type;
        err = _EACCES;
        if (place->flags & MS_NODEV_)
            goto error;
        if (S_ISBLK(fd->type))
            type = DEV_BLOCK;
        else
            type = DEV_CHAR;
        err = dev_open(dev_major(stat.rdev), dev_minor(stat.rdev), type, fd);
        if (err < 0)
            goto error;
    }
    err = _ENXIO;
    if (S_ISSOCK(fd->type) && !path_only)
        goto error;
    err = _EISDIR;
    if (S_ISDIR(fd->type) && flags & (O_RDWR_ | O_WRONLY_))
        goto error;
    err = _ENOTDIR;
    if (!S_ISDIR(fd->type) && flags & O_DIRECTORY_)
        goto error;
    if (watched && (S_ISREG(fd->type) || S_ISDIR(fd->type))) {
        if (!existed)
            inotify_path_event(full_path, IN_CREATE_);
        else if (flags & O_TRUNC_ && before.size != 0)
            inotify_path_event(full_path, IN_MODIFY_);
        inotify_path_event(full_path, IN_OPEN_ | (S_ISDIR(fd->type) ? IN_ISDIR_ : 0));
    }
    return fd;

error:
    fd_close(fd);
    return ERR_PTR(err);
}

struct fd *generic_open(const char *path, int flags, int mode) {
    return generic_openat(AT_PWD, path, flags, mode);
}

int generic_getpath(struct fd *fd, char *buf) {
    int err = fd->mount->fs->getpath(fd, buf);
    if (err < 0)
        return err;
    if (fd->place != NULL && (err = vfsmount_getpath(fd->place, buf)) < 0)
        return err;
    if (buf[0] == '\0')
        strcpy(buf, "/");
    return 0;
}

int generic_accessat(struct fd *dirfd, const char *path_raw, int mode) {
    char path[MAX_PATH];
    int err = path_normalize(dirfd, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    mount_release(mount);
    if (err < 0)
        return err;
    if (readonly && mode & AC_W && (S_ISREG(stat.mode) || S_ISDIR(stat.mode) || S_ISLNK(stat.mode)))
        return _EROFS;
    return access_check(&stat, mode);
}

int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow_links) {
    char src[MAX_PATH];
    int err = path_normalize(src_at, src_raw, src, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    char full_path[MAX_PATH];
    bool watched = inotify_active();
    if (watched)
        strcpy(full_path, dst);
    struct vfsmount *place, *dst_place;
    struct mount *mount = find_mount_and_place(src, &place);
    struct mount *dst_mount = find_mount_and_place(dst, &dst_place);
    bool one = place == dst_place, readonly = vfsmount_readonly(dst_place);
    vfsmount_release(place);
    vfsmount_release(dst_place);
    if (!one)
        err = _EXDEV;
    else if (readonly)
        err = refused(mount, dst, true);
    else if (mount->fs->link == NULL)
        err = _EPERM;
    else if ((err = may_create(mount, dst)) >= 0)
        err = mount->fs->link(mount, src, dst);
    path_cache_invalidate();
    if (watched && err == 0)
        inotify_path_event(full_path, IN_CREATE_);
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

// [xattr] The file at `path` loses its last name if it is removed: its
// extended attributes must go with it (fs/xattr.h). Looked up only while any
// attribute is set anywhere, so unlink and rename cost nothing otherwise. A
// file still open keeps its attributes until then on Linux; here they go
// with the last name.
static bool xattr_victim(struct mount *mount, const char *path, struct statbuf *stat) {
    if (!xattr_store_in_use())
        return false;
    memset(stat, 0, sizeof(*stat));
    if (mount->fs->stat(mount, path, stat) < 0)
        return false;
    return S_ISDIR(stat->mode) || stat->nlink <= 1;
}

int generic_unlinkat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    /* Include N_PARENT_DIR_WRITE so path_normalize checks write permission
     * on the parent directory. This makes read-only bind mounts (whose
     * top-level directory is mode 0555 in meta.db) reject `rm` with EACCES
     * without needing any special case in fakefs. */
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (contains_mount_point(path))
        return _EBUSY;      // or the file that is mounted there would go
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    struct statbuf removed;
    bool have_removed = watched && notify_stat(mount, path, &removed);
    struct statbuf victim;
    bool forget = xattr_victim(mount, path, &victim);
    struct statbuf stat;
    err = readonly ? _EROFS : fs_checks_owners(mount) ? may_remove(mount, path, &stat) : 0;
    const bool may = err >= 0;
    if (may)
        err = mount->fs->unlink ? mount->fs->unlink(mount, path) : without(mount, path, false);
    if (forget && err == 0)
        xattr_store_forget(mount, victim.inode);
    // Linux answers unlink() on a directory with EISDIR; the macOS host says
    // EPERM. musl's remove() falls back to rmdir only on EISDIR, so with EPERM
    // remove() - and Java's File.delete() - never deletes a directory (AGP's
    // mergeDebugJavaResource failed with "Failed to delete /tmp/tempdir_...").
    // Checked only on failure, so a successful unlink costs nothing extra.
    if (err == _EPERM && may) {
        stat = (struct statbuf) {};
        if (mount->fs->stat(mount, path, &stat) == 0 && S_ISDIR(stat.mode))
            err = _EISDIR;
    }
    path_cache_invalidate();
    if (have_removed && err == 0)
        inotify_removed(full_path, false, removed.nlink <= 1);
    mount_release(mount);
    return err;
}

// [renameat2] RENAME_NOREPLACE: no filesystem here offers an atomic
// no-replace rename to build on, so the destination is checked and then
// renamed to. No-replace renames take this lock, so two of them cannot both
// see a free name and race for it. A plain rename, a create or the host
// writing that name in between can still be overwritten; plain renames stay
// off the lock because one on a network folder can take seconds.
static lock_t noreplace_lock = LOCK_INITIALIZER;

int generic_renameat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw) {
    return generic_renameat2(src_at, src_raw, dst_at, dst_raw, false);
}

int generic_renameat2(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool noreplace) {
    char src[MAX_PATH];
    /* Rename removes the src from its parent directory, so we also need
     * write permission on src's parent — not just dst's. */
    int err = path_normalize(src_at, src_raw, src, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    char dst[MAX_PATH];
    err = path_normalize(dst_at, dst_raw, dst, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (contains_mount_point(src) || contains_mount_point(dst))
        return _EBUSY;
    bool watched = inotify_active();
    char full_src[MAX_PATH], full_dst[MAX_PATH];
    if (watched) {
        strcpy(full_src, src);
        strcpy(full_dst, dst);
    }
    struct vfsmount *place, *dst_place;
    struct mount *mount = find_mount_and_place(src, &place);
    struct mount *dst_mount = find_mount_and_place(dst, &dst_place);
    bool one = place == dst_place, readonly = vfsmount_readonly(dst_place);
    vfsmount_release(place);
    vfsmount_release(dst_place);
    if (noreplace)
        lock(&noreplace_lock);
    struct statbuf victim;
    bool forget = one && !readonly && xattr_victim(dst_mount, dst, &victim);
    struct statbuf existing;
    if (!one)
        err = _EXDEV;
    else if (readonly)
        err = _EROFS;
    else if (mount->fs->rename == NULL)
        err = mount->fs == &procfs ? _ENOENT : without(mount, src, false);
    else if (noreplace && mount->fs->stat(mount, dst, &existing) == 0)
        err = _EEXIST;
    else if ((err = may_rename(mount, src, dst)) >= 0)
        err = mount->fs->rename(mount, src, dst);
    if (noreplace)
        unlock(&noreplace_lock);
    // The file renamed over is gone, unless src was another link to it.
    if (forget && err == 0) {
        struct statbuf now;
        if (mount->fs->stat(mount, dst, &now) < 0 || now.inode != victim.inode)
            xattr_store_forget(mount, victim.inode);
    }
    path_cache_invalidate();
    struct statbuf renamed;
    if (watched && err == 0 && strcmp(full_src, full_dst) != 0 && notify_stat(dst_mount, dst, &renamed))
        inotify_renamed(full_src, full_dst, S_ISDIR(renamed.mode));
    mount_release(mount);
    mount_release(dst_mount);
    return err;
}

int generic_symlinkat(const char *target, struct fd *at, const char *link_raw) {
    char link[MAX_PATH];
    int err = path_normalize(at, link_raw, link, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, link);
    bool readonly;
    struct mount *mount = find_mount_to_write(link, &readonly);
    err = readonly ? refused(mount, link, true) : may_create(mount, link);
    if (err >= 0)
        err = mount->fs->symlink ? mount->fs->symlink(mount, target, link) : without(mount, link, true);
    path_cache_invalidate();
    if (watched && err == 0)
        inotify_path_event(full_path, IN_CREATE_);
    mount_release(mount);
    return err;
}

int generic_mknodat(struct fd *at, const char *path_raw, mode_t_ mode, dev_t_ dev) {
    if (S_ISDIR(mode) || S_ISLNK(mode))
        return _EINVAL;
    if (!superuser() && (S_ISBLK(mode) || S_ISCHR(mode)))
        return _EPERM;

    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    err = readonly ? refused(mount, path, true) : may_create(mount, path);
    if (err >= 0)
        err = mount->fs->mknod ? mount->fs->mknod(mount, path, mode, dev) : without(mount, path, true);
    if (err == _EPERM && mount->fs->mknod == NULL && S_ISREG(mode))
        err = _EACCES;
    path_cache_invalidate();
    if (watched && err == 0)
        inotify_path_event(full_path, IN_CREATE_);
    mount_release(mount);
    return err;
}

int generic_setattrat(struct fd *at, const char *path_raw, struct attr attr, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    err = readonly ? refused(mount, path, false) : 0;
    if (err >= 0 && fs_checks_owners(mount)) {
        struct statbuf stat;
        err = mount->fs->stat(mount, path, &stat);
        if (err >= 0)
            err = attr_check(&stat, attr);
        if (err >= 0 && attr.type == attr_mode && !in_group(stat.gid) && !root_over(&stat))
            attr.mode &= ~S_ISGID;
    }
    if (err >= 0)
        err = mount->fs->setattr ? mount->fs->setattr(mount, path, attr) : _EPERM;
    struct statbuf changed;
    if (watched && err >= 0 && notify_stat(mount, path, &changed))
        inotify_path_event(full_path, (attr.type == attr_size ? IN_MODIFY_ : IN_ATTRIB_) | (S_ISDIR(changed.mode) ? IN_ISDIR_ : 0));
    mount_release(mount);
    // a directory's mode and owner decide who may walk through it
    if (err >= 0 && attr.type != attr_size)
        path_cache_invalidate();
    return err;
}

// Its owner may set them to anything, who may write to it only to now.
static int times_check(struct statbuf *stat, struct timespec atime, struct timespec mtime) {
    if (current->euid == stat->uid || root_over(stat))
        return 0;
    if (atime.tv_nsec != UTIME_NOW || mtime.tv_nsec != UTIME_NOW)
        return _EPERM;
    return access_check(stat, AC_W);
}

int generic_utime(struct fd *at, const char *path_raw, struct timespec atime, struct timespec mtime, bool follow_links) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, follow_links ? N_SYMLINK_FOLLOW : N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    struct statbuf stat;
    err = readonly ? refused(mount, path, false) : fs_checks_owners(mount) ? mount->fs->stat(mount, path, &stat) : 0;
    if (err >= 0 && fs_checks_owners(mount))
        err = times_check(&stat, atime, mtime);
    if (err >= 0)
        err = mount->fs->utime ? mount->fs->utime(mount, path, atime, mtime) : _EPERM;
    struct statbuf changed;
    if (watched && err >= 0 && notify_stat(mount, path, &changed))
        inotify_path_event(full_path, IN_ATTRIB_ | (S_ISDIR(changed.mode) ? IN_ISDIR_ : 0));
    mount_release(mount);
    return err;
}

int generic_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    if (fd->mount == NULL || fd->mount->fs->futime == NULL)
        return _EOPNOTSUPP;
    if (vfsmount_readonly(fd->place))
        return _EROFS;
    int err = 0;
    if (fs_checks_owners(fd->mount)) {
        struct statbuf stat;
        err = fd->mount->fs->fstat(fd, &stat);
        if (err >= 0)
            err = times_check(&stat, atime, mtime);
        if (err < 0)
            return err;
    }
    err = fd->mount->fs->futime(fd, atime, mtime);
    if (err >= 0 && inotify_active())
        inotify_fd_event(fd, IN_ATTRIB_);
    return err;
}

ssize_t generic_readlinkat(struct fd *at, const char *path_raw, char *buf, size_t bufsize) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    err = _EINVAL;
    if (mount->fs == &procfs && procfs.readlink != NULL) {
        // cwd, exe, fd/N: the reader's root is where the path begins
        char target[MAX_PATH];
        err = procfs.readlink(mount, path, target, sizeof(target) - 1);
        if (err >= 0) {
            target[err] = '\0';
            if (target[0] == '/')
                path_from_root(target);
            err = strlen(target);
            if ((size_t) err > bufsize)
                err = bufsize;
            memcpy(buf, target, err);
        }
    } else if (mount->fs->readlink) {
        err = mount->fs->readlink(mount, path, buf, bufsize);
    }
    mount_release(mount);
    return err;
}

int generic_mkdirat(struct fd *at, const char *path_raw, mode_t_ mode) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    err = readonly ? refused(mount, path, true) : may_create(mount, path);
    if (err >= 0)
        err = mount->fs->mkdir ? mount->fs->mkdir(mount, path, mode) : without(mount, path, true);
    path_cache_invalidate();
    if (watched && err == 0)
        inotify_path_event(full_path, IN_CREATE_ | IN_ISDIR_);
    mount_release(mount);
    return err;
}

int generic_rmdirat(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    int err = path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    if (contains_mount_point(path))
        return _EBUSY;
    bool watched = inotify_active();
    char full_path[MAX_PATH];
    if (watched)
        strcpy(full_path, path);
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    struct statbuf victim;
    bool forget = xattr_victim(mount, path, &victim);
    struct statbuf stat;
    err = readonly ? _EROFS : fs_checks_owners(mount) ? may_remove(mount, path, &stat) : 0;
    if (err >= 0)
        err = mount->fs->rmdir ? mount->fs->rmdir(mount, path) : without(mount, path, false);
    if (err == _EPERM && mount->fs->rmdir == NULL && mount->fs->stat(mount, path, &stat) >= 0 && !S_ISDIR(stat.mode))
        err = _ENOTDIR;
    if (forget && err == 0)
        xattr_store_forget(mount, victim.inode);
    path_cache_invalidate();
    if (watched && err == 0)
        inotify_removed(full_path, true, true);
    mount_release(mount);
    return err;
}

int generic_seek(struct fd *fd, off_t_ off, int whence, size_t size) {
    off_t_ new_off = fd->offset;
    if (whence == LSEEK_SET) {
        fd->offset = off;
    } else if (whence == LSEEK_CUR) {
        if (__builtin_add_overflow(new_off, off, &new_off) || new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else if (whence == LSEEK_END) {
        new_off = size + off;
        if (new_off < 0)
            return _EINVAL;
        fd->offset = new_off;
    } else {
        return _EINVAL;
    }
    return 0;
}
