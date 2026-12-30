#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include "debug.h"
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "kernel/errno.h"

static struct mount adhoc_mount;

// An inode number a descriptor: what fstat() and the /proc/<pid>/fd link
// show, the same for every process that holds it, distinct from every
// other's, as on Linux, where lsof, ss -p and fuser pair /proc/net/* rows
// with descriptors by it. Pipes give both ends one (fs/pipe.c).
static _Atomic unsigned long adhoc_inodes = 1 << 16;
unsigned long adhoc_inode_next(void) {
    return atomic_fetch_add(&adhoc_inodes, 1);
}

// The devices such files are on. An inode number says nothing without one:
// diff, cmp, cp and tar take two files with the same pair for one file and do
// not read them, and with no device set these shared device 0 with procfs,
// whose /proc/1 files are numbered from 1 << 16 too. The minors are what Linux
// commonly gives sockfs, pipefs and anon_inodefs.
static qword_t adhoc_dev(mode_t_ mode) {
    if (S_ISSOCK(mode))
        return dev_make(0, 8);
    if (S_ISFIFO(mode))
        return dev_make(0, 14);
    return dev_make(0, 15);
}

struct fd *adhoc_fd_create(const struct fd_ops *ops) {
    struct fd *fd = fd_create(ops);
    if (fd == NULL)
        return NULL;
    mount_retain(&adhoc_mount);
    fd->mount = &adhoc_mount;
    fd->stat = (struct statbuf) {.inode = adhoc_inode_next()};
    return fd;
}

static int adhoc_fstat(struct fd *fd, struct statbuf *stat) {
    *stat = fd->stat;
    // A host descriptor its embedder wrapped without filling in fd->stat
    // (Minis's ish-cli: a command's stdin, stdout and stderr). With no file
    // type node takes stdout for an unknown kind and drops what is written.
    struct stat host;
    if (stat->mode == 0 && fd->ops == &realfs_fdops && fstat(fd->real_fd, &host) == 0)
        stat->mode = host.st_mode;
    if (stat->dev == 0)
        stat->dev = adhoc_dev(stat->mode);
    return 0;
}

static int adhoc_fsetattr(struct fd *fd, struct attr attr) {
    switch (attr.type) {
        case attr_uid:
            fd->stat.uid = attr.uid;
            break;
        case attr_gid:
            fd->stat.gid = attr.gid;
            break;
        case attr_mode:
            fd->stat.mode = (fd->stat.mode & S_IFMT) | (attr.mode & ~S_IFMT);
            break;
        case attr_size:
            return _EINVAL;
    }
    return 0;
}

static int adhoc_getpath(struct fd *fd, char *buf) {
    if (S_ISSOCK(fd->stat.mode))
        sprintf(buf, "socket:[%llu]", (unsigned long long) fd->stat.inode);
    else if (S_ISFIFO(fd->stat.mode))
        sprintf(buf, "pipe:[%llu]", (unsigned long long) fd->stat.inode);
    else if (fd->ops->kind != NULL && strcmp(fd->ops->kind, "inotify") == 0)
        strcpy(buf, "anon_inode:inotify");   // Linux spells this one without brackets
    else
        sprintf(buf, "anon_inode:[%s]", fd->ops->kind != NULL ? fd->ops->kind : "unknown");
    return 0;
}

bool is_adhoc_fd(struct fd *fd) {
    return fd->mount == &adhoc_mount;
}

static const struct fs_ops adhoc_fs = {
    .magic = 0x09041934, // FIXME wrong for pipes and sockets
    .fstat = adhoc_fstat,
    .fsetattr = adhoc_fsetattr,
    .getpath = adhoc_getpath,
};

static struct mount adhoc_mount = {
    .fs = &adhoc_fs,
    .point = "",
};
