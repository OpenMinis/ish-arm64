#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <ctype.h>
#include "kernel/task.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "fs/fd.h"
#include "fs/tty.h"
#include "fs/devices.h"

// Every mount of devpts has terminals of its own, counted from 0, as on Linux since
// 4.7. The first mount shows those that are there without any, which the app that
// ish runs in makes.
struct devpts {
    _Atomic unsigned refs;      // the mount's, and each terminal's
    struct tty_driver master, slave;
    unsigned limit;             // "max="
    dev_t_ dev;                 // st_dev
    bool mounted;               // (the first one)
    uid_t_ uid, gid;            // of new ones: -1: whoever opens /dev/ptmx
    mode_t_ mode, ptmx_mode;
    uid_t_ mount_uid, mount_gid;    // of the folder, and ptmx in it
};
static struct devpts first;

static struct devpts *devpts_retain(struct devpts *pts) {
    pts->refs++;
    return pts;
}
static void devpts_release(struct devpts *pts) {
    if (--pts->refs != 0 || pts == &first)
        return;
    free(pts->master.ttys);
    free(pts->slave.ttys);
    free(pts);
}
static struct devpts *devpts_of(struct tty *tty) {
    return tty->driver->pts != NULL ? tty->driver->pts : &first;
}

// the master holds a reference to the slave, so the slave will always be cleaned up second
// when the master cleans up it hangs up the slave, making any operation that references the master unreachable

static void pty_slave_init_inode(struct tty *tty) {
    struct devpts *pts = devpts_of(tty);
    tty->pty.uid = pts->uid != (uid_t_) -1 ? pts->uid : current->euid;
    tty->pty.gid = pts->gid != (uid_t_) -1 ? pts->gid : current->egid;
    tty->pty.perms = pts->mode;
}

static int pty_master_init(struct tty *tty) {
    tty->termios.iflags = 0;
    tty->termios.oflags = 0;
    tty->termios.lflags = 0;

    struct devpts *pts = devpts_of(tty);
    struct tty *slave = tty_alloc(&pts->slave, TTY_PSEUDO_SLAVE_MAJOR, tty->num);
    if (slave == NULL)
        return _ENOMEM;
    slave->refcount = 1;
    pts->slave.ttys[tty->num] = slave;
    devpts_retain(pts), devpts_retain(pts);     // (pty_gone, for each of the two)
    tty->pty.other = slave;
    slave->pty.other = tty;
    slave->pty.locked = true;
    pty_slave_init_inode(slave);
    return 0;
}


// With ttys_lock, as is all that looks at a slave's `other`. Closing the last descriptor hung it up already (tty_close).
static void pty_master_cleanup(struct tty *tty) {
    struct tty *slave = tty->pty.other;
    slave->pty.other = NULL;
    tty_release(slave);
}

static int pty_slave_open(struct tty *tty) {
    if (tty->pty.other == NULL || tty->hung_up)
        return _EIO;
    if (tty->pty.locked)
        return _EIO;
    return 0;
}

static int pty_master_ioctl(struct tty *tty, int cmd, void *arg) {
    struct tty *slave = tty->pty.other;
    switch (cmd) {
        case TIOCSPTLCK_:
            slave->pty.locked = !!*(dword_t *) arg;
            break;
        case TIOCGPTN_:
            *(dword_t *) arg = slave->num;
            break;
        case TIOCPKT_:
            tty->pty.packet_mode = !!*(dword_t *) arg;
            break;
        case TIOCGPKT_:
            *(dword_t *) arg = tty->pty.packet_mode;
            break;
        default:
            return _ENOTTY;
    }
    return 0;
}

static int pty_return_eio(struct tty *UNUSED(tty)) {
    return _EIO;
}

static void pty_gone(struct tty_driver *driver) {
    devpts_release(driver->pts);
}

#define MAX_PTYS (1 << 12)

const struct tty_driver_ops pty_master_ops = {
    .init = pty_master_init,
    .open = pty_return_eio,
    .write = pty_write,
    .ioctl = pty_master_ioctl,
    .cleanup = pty_master_cleanup,
    .gone = pty_gone,
};

const struct tty_driver_ops pty_slave_ops = {
    .init = pty_return_eio,
    .open = pty_slave_open,
    .write = pty_write,
    .gone = pty_gone,
};

static struct tty *first_masters[MAX_PTYS], *first_slaves[MAX_PTYS];
static struct devpts first = {
    .refs = 1,
    .master = {.ops = &pty_master_ops, .major = TTY_PSEUDO_MASTER_MAJOR, .ttys = first_masters, .limit = MAX_PTYS, .pts = &first},
    .slave = {.ops = &pty_slave_ops, .major = TTY_PSEUDO_SLAVE_MAJOR, .ttys = first_slaves, .limit = MAX_PTYS, .pts = &first},
    .limit = MAX_PTYS,
    .uid = -1, .gid = -1, .mode = 0600,
};

// In the table of slaves: a number that is taken, whose terminal is still being made.
#define RESERVED ((struct tty *) 1)

static int pty_reserve_next(struct devpts *pts) {
    int pty_num;
    lock(&ttys_lock);
    for (pty_num = 0; pty_num < (int) pts->limit; pty_num++) {
        if (pts->slave.ttys[pty_num] == NULL) {
            pts->slave.ttys[pty_num] = RESERVED;
            break;
        }
    }
    unlock(&ttys_lock);
    return pty_num < (int) pts->limit ? pty_num : _ENOSPC;
}

static void pty_give_back(struct devpts *pts, int pty_num) {
    lock(&ttys_lock);
    if (pts->slave.ttys[pty_num] == RESERVED)
        pts->slave.ttys[pty_num] = NULL;
    unlock(&ttys_lock);
}

// The devpts that a device is of: the one it is opened in; for /dev/ptmx the one in
// "pts" beside it, or for want of that, in the first mount namespace, the first.
// Retained.
static struct devpts *devpts_for(struct fd *fd, bool ptmx) {
    if (fd->mount == NULL)
        return devpts_retain(&first);
    if (fd->mount->fs == &devptsfs)
        return devpts_retain(fd->mount->data);
    if (!ptmx)
        return NULL;
    char path[MAX_PATH];
    struct devpts *pts = NULL;
    if (generic_getpath(fd, path) == 0 && strlen(strcpy(strrchr(path, '/'), "/")) + 4 < sizeof(path)) {
        struct mount *mount = find_mount_and_trim_path(strcat(path, "pts"));
        if (mount->fs == &devptsfs && path[0] == '\0')
            pts = devpts_retain(mount->data);
        mount_release(mount);
    }
    if (pts == NULL && ns_current(NS_MNT) == mnt_ns_type.first)
        pts = devpts_retain(&first);
    return pts;
}

int ptmx_open(struct fd *fd) {
    struct devpts *pts = devpts_for(fd, true);
    if (pts == NULL)
        return _ENODEV;
    int res = pty_reserve_next(pts), pty_num = res;
    if (pty_num >= 0) {
        struct tty *master = tty_get(&pts->master, TTY_PSEUDO_MASTER_MAJOR, pty_num);
        res = IS_ERR(master) ? PTR_ERR(master) : tty_open(master, fd);
        if (IS_ERR(master))
            pty_give_back(pts, pty_num);
    }
    devpts_release(pts);
    return res;
}

struct tty *pty_slave_get(struct fd *fd, int num) {
    struct devpts *pts = devpts_for(fd, false);
    if (pts == NULL)
        return ERR_PTR(_EIO);
    struct tty *tty = ERR_PTR(_ENXIO);
    if (num >= 0 && num < MAX_PTYS)
        tty = tty_get(&pts->slave, TTY_PSEUDO_SLAVE_MAJOR, num);
    devpts_release(pts);
    return tty;
}

struct tty *pty_open_fake(struct tty_driver *driver) {
    int pty_num = pty_reserve_next(&first);
    if (pty_num < 0)
        return ERR_PTR(pty_num);
    // TODO this is a bit of a hack
    driver->ttys = first.slave.ttys;
    driver->limit = first.slave.limit;
    driver->major = TTY_PSEUDO_SLAVE_MAJOR;
    struct tty *tty = tty_get(driver, TTY_PSEUDO_SLAVE_MAJOR, pty_num);
    if (IS_ERR(tty)) {
        pty_give_back(&first, pty_num);
        return tty;
    }
    pty_slave_init_inode(tty);
    return tty;
}

static bool isdigits(const char *str) {
    for (int i = 0; str[i] != '\0'; i++)
        if (!isdigit(str[i]))
            return false;
    return true;
}

static const struct fd_ops devpts_fdops;

// What a path in it, or an open file, is, but for the terminals by their numbers.
enum { DEVPTS_ROOT = -1, DEVPTS_PTMX = -3 };     // (-2 is ENOENT)

// With ttys_lock.
static struct tty *devpts_find(struct devpts *pts, int pty_num) {
    if (pty_num < 0 || pty_num >= MAX_PTYS)
        return NULL;
    struct tty *tty = pts->slave.ttys[pty_num];
    return tty == RESERVED ? NULL : tty;
}

static bool devpts_pty_exists(struct devpts *pts, int pty_num) {
    lock(&ttys_lock);
    bool exists = devpts_find(pts, pty_num) != NULL;
    unlock(&ttys_lock);
    return exists;
}

// this has a slightly weird error returning convention
// I'm lucky that ENOENT is -2 and not -1
static int devpts_get_pty_num(struct mount *mount, const char *path) {
    if (strcmp(path, "") == 0)
        return DEVPTS_ROOT;
    if (path[0] != '/' || path[1] == '\0' || strchr(path + 1, '/') != NULL)
        return _ENOENT;

    // there's one path component here, which had better be a pty number
    const char *name = path + 1; // skip the initial /
    if (strcmp(name, "ptmx") == 0)
        return DEVPTS_PTMX;
    if (!isdigits(name) || (name[0] == '0' && name[1] != '\0'))
        return _ENOENT;
    // it's not possible to correctly use atoi
    long pty_long = atol(name);
    if (pty_long > INT_MAX)
        return _ENOENT;
    int pty_num = (int) pty_long;
    if (!devpts_pty_exists(mount->data, pty_num))
        return _ENOENT;
    return pty_num;
}

static int devpts_options(const char *info, struct devpts *pts) {
    char *options = strdup(info != NULL ? info : ""), *rest = options, *option;
    int err = options == NULL ? _ENOMEM : 0;
    while (err == 0 && (option = strsep(&rest, ",")) != NULL) {
        char *value = strchr(option, '='), *end;
        if (value == NULL)
            continue;   // (newinstance: it always is)
        *value++ = '\0';
        bool octal = strcmp(option, "mode") == 0 || strcmp(option, "ptmxmode") == 0;
        unsigned long number = strtoul(value, &end, octal ? 8 : 10);
        if (*value == '\0' || *end != '\0')
            err = _EINVAL;
        else if (strcmp(option, "mode") == 0)
            pts->mode = number & 0777;
        else if (strcmp(option, "ptmxmode") == 0)
            pts->ptmx_mode = number & 0777;
        else if (strcmp(option, "uid") == 0)
            err = (pts->uid = uid_from(number)) == (uid_t_) -1 ? _EINVAL : 0;
        else if (strcmp(option, "gid") == 0)
            err = (pts->gid = gid_from(number)) == (uid_t_) -1 ? _EINVAL : 0;
        else if (strcmp(option, "max") == 0)
            pts->limit = number < MAX_PTYS ? number : MAX_PTYS;
    }
    free(options);
    return err;
}

static int devpts_mount(struct mount *mount) {
    struct devpts *pts = &first;
    lock(&ttys_lock);
    bool taken = first.mounted;
    first.mounted = true;
    unlock(&ttys_lock);
    if (taken) {
        pts = calloc(1, sizeof(*pts));
        if (pts == NULL)
            return _ENOMEM;
        *pts = (struct devpts) {.master = first.master, .slave = first.slave, .limit = MAX_PTYS, .uid = -1, .gid = -1, .mode = 0600};
        pts->master.pts = pts->slave.pts = pts;
        pts->master.ttys = calloc(MAX_PTYS, sizeof(struct tty *));
        pts->slave.ttys = calloc(MAX_PTYS, sizeof(struct tty *));
    }
    devpts_retain(pts);
    pts->mount_uid = current != NULL ? current->euid : 0;
    pts->mount_gid = current != NULL ? current->egid : 0;
    static _Atomic unsigned last;
    pts->dev = dev_make(0, 0x40000 + ++last);
    int err = pts->master.ttys == NULL || pts->slave.ttys == NULL ? _ENOMEM : devpts_options(mount->info, pts);
    mount->data = pts;
    if (err < 0) {
        if (!taken)
            first.mounted = false;
        devpts_release(pts);
    }
    return err;
}

static int devpts_umount(struct mount *mount) {
    struct devpts *pts = mount->data;
    if (pts == &first)
        first.mounted = false;
    devpts_release(pts);
    return 0;
}

static struct fd *devpts_open(struct mount *mount, const char *path, int UNUSED(flags), int UNUSED(mode)) {
    int pty_num = devpts_get_pty_num(mount, path);
    if (pty_num == _ENOENT)
        return ERR_PTR(_ENOENT);
    struct fd *fd = fd_create(&devpts_fdops);
    fd->devpts.num = pty_num;
    return fd;
}

static int devpts_getpath(struct fd *fd, char *buf) {
    if (fd->devpts.num == DEVPTS_ROOT)
        strcpy(buf, "");
    else if (fd->devpts.num == DEVPTS_PTMX)
        strcpy(buf, "/ptmx");
    else
        sprintf(buf, "/%d", fd->devpts.num);
    return 0;
}

// It may be gone since its name was looked up.
static int devpts_stat_num(struct devpts *pts, int pty_num, struct statbuf *stat) {
    stat->dev = pts->dev;
    if (pty_num == DEVPTS_ROOT || pty_num == DEVPTS_PTMX) {
        stat->mode = pty_num == DEVPTS_ROOT ? S_IFDIR | 0755 : S_IFCHR | pts->ptmx_mode;
        stat->inode = pty_num == DEVPTS_ROOT ? 1 : 2;
        stat->nlink = pty_num == DEVPTS_ROOT ? 2 : 1;
        stat->uid = pts->mount_uid;
        stat->gid = pts->mount_gid;
        if (pty_num == DEVPTS_PTMX)
            stat->rdev = dev_make(TTY_ALTERNATE_MAJOR, DEV_PTMX_MINOR);
        return 0;
    }
    lock(&ttys_lock);
    struct tty *tty = devpts_find(pts, pty_num);
    if (tty == NULL) {
        unlock(&ttys_lock);
        return _ENOENT;
    }
    lock(&tty->lock);
    stat->mode = S_IFCHR | tty->pty.perms;
    stat->uid = tty->pty.uid;
    stat->gid = tty->pty.gid;
    stat->nlink = 1;
    stat->inode = pty_num + 3;
    stat->rdev = dev_make(TTY_PSEUDO_SLAVE_MAJOR, pty_num);
    unlock(&tty->lock);
    unlock(&ttys_lock);
    return 0;
}

static int devpts_setattr_num(struct devpts *pts, int pty_num, struct attr attr) {
    if (pty_num == DEVPTS_ROOT)
        return _EROFS;
    if (attr.type == attr_size)
        return _EINVAL;

    lock(&ttys_lock);
    if (pty_num == DEVPTS_PTMX) {
        if (attr.type == attr_mode)
            pts->ptmx_mode = attr.mode & 0777;
        unlock(&ttys_lock);
        return 0;
    }
    struct tty *tty = devpts_find(pts, pty_num);
    if (tty == NULL) {
        unlock(&ttys_lock);
        return _ENOENT;
    }
    lock(&tty->lock);

    switch (attr.type) {
        case attr_uid:
            tty->pty.uid = attr.uid;
            break;
        case attr_gid:
            tty->pty.gid = attr.gid;
            break;
        case attr_mode:
            tty->pty.perms = attr.mode;
            break;
    }

    unlock(&tty->lock);
    unlock(&ttys_lock);
    return 0;
}

static int devpts_fstat(struct fd *fd, struct statbuf *stat) {
    return devpts_stat_num(fd->mount->data, fd->devpts.num, stat);
}

static int devpts_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    int pty_num = devpts_get_pty_num(mount, path);
    if (pty_num == _ENOENT)
        return _ENOENT;
    return devpts_stat_num(mount->data, pty_num, stat);
}

static int devpts_setattr(struct mount *mount, const char *path, struct attr attr) {
    int pty_num = devpts_get_pty_num(mount, path);
    if (pty_num == _ENOENT)
        return _ENOENT;
    return devpts_setattr_num(mount->data, pty_num, attr);
}

static int devpts_fsetattr(struct fd *fd, struct attr attr) {
    return devpts_setattr_num(fd->mount->data, fd->devpts.num, attr);
}

static int devpts_readdir(struct fd *fd, struct dir_entry *entry) {
    if (fd->devpts.num != DEVPTS_ROOT)
        return _ENOTDIR;

    // ".", "..", "ptmx", and the numbers
    static const char *const names[] = {".", "..", "ptmx"};
    if (fd->offset < 3) {
        strcpy(entry->name, names[fd->offset]);
        entry->inode = fd->offset == 2 ? 2 : 1;
        fd->offset++;
        return 1;
    }
    int pty_num = fd->offset - 3;
    while (pty_num < MAX_PTYS && !devpts_pty_exists(fd->mount->data, pty_num))
        pty_num++;
    if (pty_num >= MAX_PTYS)
        return 0;
    fd->offset = pty_num + 1 + 3;
    sprintf(entry->name, "%d", pty_num);
    entry->inode = pty_num + 3;
    return 1;
}

const struct fs_ops devptsfs = {
    .anybody = true,
    .name = "devpts", .magic = 0x1cd1,
    .mount = devpts_mount,
    .umount = devpts_umount,
    .open = devpts_open,
    .getpath = devpts_getpath,
    .stat = devpts_stat,
    .fstat = devpts_fstat,
    .setattr = devpts_setattr,
    .fsetattr = devpts_fsetattr,
};

static const struct fd_ops devpts_fdops = {
    .readdir = devpts_readdir,
};
