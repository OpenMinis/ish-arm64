#ifndef FS_REAL_H
#define FS_REAL_H

#include "kernel/fs.h"

extern const struct fd_ops realfs_fdops;
extern const struct fs_ops realfs;

struct fd *realfs_open(struct mount *mount, const char *path, int flags, int mode);

ssize_t realfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize);
int realfs_link(struct mount *mount, const char *src, const char *dst);
int realfs_unlink(struct mount *mount, const char *path);
int realfs_rmdir(struct mount *mount, const char *path);
int realfs_rename(struct mount *mount, const char *src, const char *dst);
int realfs_symlink(struct mount *mount, const char *target, const char *link);
int realfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ UNUSED(dev));

int realfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat);
int realfs_statfs(struct mount *mount, struct statfsbuf *stat);
int realfs_fstat(struct fd *fd, struct statbuf *fake_stat);
int realfs_setattr(struct mount *mount, const char *path, struct attr attr);
int realfs_fsetattr(struct fd *fd, struct attr attr);

int realfs_mkdir(struct mount *mount, const char *path, mode_t_ mode);

int realfs_truncate(struct mount *mount, const char *path, off_t_ size);
int realfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime);
int realfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime);

int realfs_statfs(struct mount *mount, struct statfsbuf *stat);
int realfs_flock(struct fd *fd, int operation);
// [FIX-261212-18] flock through a proxy named by key (netfs), and its release.
int realfs_flock_keyed(struct fd *fd, const char *key, int operation);
void realfs_flock_proxy_close(struct fd *fd);
// A folder of the host's for temporary files: `wanted`, if it can be used.
bool realfs_temporary(const char *wanted, char *buf, size_t size);
// The same for a file that is not a host file of its own; `dev` and `ino` say which it is.
int realfs_flock_as(struct fd *fd, uint64_t dev, uint64_t ino, int operation);
int realfs_getpath(struct fd *fd, char *buf);
// Mounts a folder that the host has open, for who has a descriptor and maybe no
// right to the path: a folder that the user picked, one that another process
// passed on, or that sandbox rules let in. `name` is what mounts show as the source.
// Where the folder is may change meanwhile. The descriptor belongs to realfs from
// here on, whatever comes of it.
int realfs_mount_folder(int folder, const char *name, const char *point, const char *info, int flags);
bool realfs_eintr_retry(void);
ssize_t realfs_read_ready(int real_fd, void *buf, size_t bufsize);
ssize_t realfs_read(struct fd *fd, void *buf, size_t bufsize);
ssize_t realfs_write(struct fd *fd, const void *buf, size_t bufsize);

int realfs_readdir(struct fd *fd, struct dir_entry *entry);
unsigned long realfs_telldir(struct fd *fd);
void realfs_seekdir(struct fd *fd, unsigned long ptr);

off_t realfs_lseek(struct fd *fd, off_t offset, int whence);

int realfs_poll(struct fd *fd);
int realfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);
int realfs_fsync(struct fd *fd);
int realfs_getflags(struct fd *fd);
int realfs_setflags(struct fd *fd, dword_t arg);
ssize_t realfs_ioctl_size(int cmd);
int realfs_ioctl(struct fd *fd, int cmd, void *arg);
int realfs_close(struct fd *fd);
// Maps a part of a host file as if it were one: `size` bytes from `base` on.
int realfs_map(int real_fd, off_t base, off_t size, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);

// Where the emulator's own temporary files go, if not to $TMPDIR: an app may have none
// (Android, Windows). Before anything runs.
void realfs_set_temp_dir(const char *base);

#endif
