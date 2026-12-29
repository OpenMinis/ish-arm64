#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "debug.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "kernel/task.h"

const struct ns_type *const ns_types[NS_COUNT] = {
    [NS_USER] = &user_ns_type,
    [NS_UTS] = &uts_ns_type,
    [NS_IPC] = &ipc_ns_type,
    [NS_MNT] = &mnt_ns_type,
    [NS_PID] = &pid_ns_type,
    [NS_NET] = &net_ns_type,
    [NS_CGROUP] = &cgroup_ns_type,
};

int ns_type_by_name(const char *name) {
    for (int i = 0; i < NS_COUNT; i++)
        if (strcmp(ns_types[i]->name, name) == 0)
            return i;
    return -1;
}

void ns_init(struct ns *ns, const struct ns_type *type) {
    // Behind the numbers of the first ones, which are always the same on Linux.
    static _Atomic unsigned next = 4026532000u;
    ns->refcount = 1;
    ns->number = next++;
    ns->type = type;
    ns->user = NULL;
}

struct ns *ns_retain(struct ns *ns) {
    ns->refcount++;
    return ns;
}

void ns_release(struct ns *ns) {
    while (ns != NULL && --ns->refcount == 0) {
        struct ns *user = (struct ns *) ns->user;
        ns->type->free(ns);
        ns = user;
    }
}

static struct nsproxy *nsproxy_new(void) {
    struct nsproxy *set = calloc(1, sizeof(*set));
    if (set != NULL)
        set->refcount = 1;
    return set;
}

struct nsproxy *nsproxy_retain(struct nsproxy *set) {
    if (set == NULL) {
        static struct nsproxy first = {.refcount = 1};
        if (first.ns[0] == NULL)
            for (int i = NS_COUNT - 1; i >= 0; i--)
                first.ns[i] = ns_types[i]->first;
        set = &first;
    }
    set->refcount++;
    return set;
}

void nsproxy_release(struct nsproxy *set) {
    if (--set->refcount != 0)
        return;
    for (int i = 0; i < NS_COUNT; i++)
        if (set->ns[i] != NULL)
            ns_release(set->ns[i]);
    free(set);
}

// The same set, but new ones for what is in `flags`, and `other` in place of its
// own kind. NULL: no memory.
static struct nsproxy *nsproxy_with(struct nsproxy *old, dword_t flags, struct ns *other) {
    struct nsproxy *set = nsproxy_new();
    if (set == NULL)
        return NULL;
    for (int i = 0; i < NS_COUNT; i++) {
        if (other != NULL && ns_types[i] == other->type)
            set->ns[i] = ns_retain(other);
        else if (flags & ns_types[i]->flag)
            set->ns[i] = ns_types[i]->copy(old->ns[i]);
        else
            set->ns[i] = ns_retain(old->ns[i]);
        if (set->ns[i] == NULL) {
            nsproxy_release(set);
            return NULL;
        }
        if (i != NS_USER && set->ns[i] != old->ns[i] && set->ns[i] != other) {
            struct ns *user = ns_retain(set->ns[NS_USER]);
            set->ns[i]->user = (struct user_ns *) user;
            if (i == NS_MNT && user != (old->ns[i]->user != NULL ? (struct ns *) old->ns[i]->user : user_ns_type.first))
                mnt_ns_lock((struct mnt_ns *) set->ns[i]);
        }
    }
    return set;
}

struct nsproxy *nsproxy_of(struct task *task) {
    if (task == NULL)
        return nsproxy_retain(NULL);
    lock(&task->general_lock);
    struct nsproxy *set = nsproxy_retain(task->nsproxy);
    unlock(&task->general_lock);
    return set;
}

struct ns *ns_current(int type) {
    struct nsproxy *set = current != NULL ? current->nsproxy : NULL;
    return set != NULL ? set->ns[type] : ns_types[type]->first;
}

struct ns *ns_of(struct task *task, int type) {
    if (type == NS_PID)     // not the one for its children
        return ns_retain(task->pid_ns != NULL ? &task->pid_ns->ns : pid_ns_type.first);
    lock(&task->general_lock);
    struct ns *ns = task->nsproxy != NULL ? ns_retain(task->nsproxy->ns[type]) : NULL;
    unlock(&task->general_lock);
    return ns;
}

static dword_t ns_flags(void) {
    dword_t flags = 0;
    for (int i = 0; i < NS_COUNT; i++)
        flags |= ns_types[i]->flag;
    return flags;
}

// Whether the caller may have the new ones that are in `flags`.
static int ns_check(dword_t flags) {
    if (flags & CLONE_NS_FLAGS & ~ns_flags())
        return _EINVAL;     // as Linux when it is built without them
    if (flags & CLONE_NEWUSER_)
        return user_ns_may_make();      // and is root in there, for the others
    if (flags & CLONE_NS_FLAGS && !is_root_here())
        return _EPERM;
    return 0;
}

// Why there is no new set.
static int why_not(struct nsproxy *old, dword_t flags) {
    bool full = (flags & CLONE_NEWPID_ && ((struct pid_ns *) old->ns[NS_PID])->level + 1 == PID_NS_LEVELS) ||
        (flags & CLONE_NEWUSER_ && user_ns_is_full(old->ns[NS_USER]));
    return full ? _ENOSPC : _ENOMEM;
}

int nsproxy_fork(struct task *task, dword_t flags) {
    if (!(flags & CLONE_NS_FLAGS)) {
        nsproxy_retain(task->nsproxy);
        return 0;
    }
    int err = ns_check(flags);
    if (err == 0 && ((flags & CLONE_NEWIPC_ && flags & CLONE_SYSVSEM_) || (flags & (CLONE_NEWNS_ | CLONE_NEWUSER_) && flags & CLONE_FS_)))
        err = _EINVAL;
    if (err < 0)
        return err;
    struct nsproxy *set = nsproxy_with(task->nsproxy, flags, NULL);
    if (set == NULL)
        return why_not(task->nsproxy, flags);
    task->nsproxy = set;
    if (flags & CLONE_NEWUSER_)
        user_ns_entered(task);
    return 0;
}

static void nsproxy_become(struct nsproxy *set) {
    lock(&current->general_lock);
    struct nsproxy *old = current->nsproxy;
    current->nsproxy = set;
    unlock(&current->general_lock);
    nsproxy_release(old);
}

static bool is_alone(void) {
    lock(&current->group->lock);
    bool alone = list_size(&current->group->threads) == 1;
    unlock(&current->group->lock);
    return alone;
}

dword_t sys_unshare(dword_t flags) {
    STRACE("unshare(%#x)", flags);
    if (flags & ~(CLONE_VM_ | CLONE_FS_ | CLONE_FILES_ | CLONE_SIGHAND_ | CLONE_THREAD_ | CLONE_SYSVSEM_ | CLONE_NS_FLAGS))
        return _EINVAL;
    if (flags & CLONE_NEWNS_)
        flags |= CLONE_FS_;     // its folders are in its own mounts
    if (flags & CLONE_NEWUSER_)
        flags |= CLONE_FS_ | CLONE_THREAD_;     // a process is in one
    // Memory, signal handlers and the process are shared by threads; one that
    // is alone has them for itself already.
    if (flags & (CLONE_VM_ | CLONE_SIGHAND_ | CLONE_THREAD_) && !is_alone())
        return _EINVAL;
    int err = ns_check(flags);
    if (err < 0)
        return err;

    struct nsproxy *set = NULL;
    struct fs_info *fs = NULL;
    struct fdtable *files = NULL;
    if (flags & CLONE_NS_FLAGS && (set = nsproxy_with(current->nsproxy, flags, NULL)) == NULL)
        return why_not(current->nsproxy, flags);
    if (flags & CLONE_FS_ && (fs = fs_info_copy(current->fs)) == NULL)
        goto no_memory;
    if (flags & CLONE_FILES_) {
        files = fdtable_copy(current->files);
        if (IS_ERR(files)) {
            files = NULL;
            goto no_memory;
        }
    }

    if (flags & CLONE_NEWNS_)
        fs_info_follow(fs, (struct mnt_ns *) set->ns[NS_MNT]);
    if (set != NULL)
        nsproxy_become(set);
    if (flags & CLONE_NEWUSER_)
        user_ns_entered(current);
    lock(&current->general_lock);
    if (fs != NULL) {
        struct fs_info *old = current->fs;
        current->fs = fs;
        fs = old;
    }
    if (files != NULL) {
        struct fdtable *old = current->files;
        current->files = files;
        files = old;
    }
    unlock(&current->general_lock);
    if (fs != NULL)
        fs_info_release(fs);
    if (files != NULL)
        fdtable_release(files);
    return 0;

no_memory:
    if (set != NULL)
        nsproxy_release(set);
    if (fs != NULL)
        fs_info_release(fs);
    return _ENOMEM;
}

// ==== The files ====

static const struct fd_ops nsfs_ops;

static int nsfs_fstat(struct fd *fd, struct statbuf *stat) {
    *stat = fd->stat;
    return 0;
}
static int nsfs_getpath(struct fd *fd, char *buf) {
    struct ns *ns = fd->fs_data;
    sprintf(buf, "%s:[%u]", ns->type->name, ns->number);
    return 0;
}
static int nsfs_statfs(struct mount *UNUSED(mount), struct statfsbuf *stat) {
    stat->bsize = 4096;
    return 0;
}
static const struct fs_ops nsfs = {
    .name = "nsfs", .magic = 0x6e736673,    // by which programs tell such a file
    .fstat = nsfs_fstat,
    .getpath = nsfs_getpath,
    .statfs = nsfs_statfs,
};
static struct mount nsfs_mount = {.fs = &nsfs, .point = ""};

struct fd *ns_open(struct ns *ns) {
    struct fd *fd = fd_create(&nsfs_ops);
    if (fd == NULL) {
        ns_release(ns);
        return ERR_PTR(_ENOMEM);
    }
    mount_retain(&nsfs_mount);
    fd->mount = &nsfs_mount;
    fd->fs_data = ns;
    fd->type = S_IFREG;
    fd->stat = (struct statbuf) {.dev = dev_make(0, 4), .inode = ns->number, .mode = S_IFREG | 0444, .nlink = 1, .blksize = 4096};
    return fd;
}

static int nsfs_close(struct fd *fd) {
    ns_release(fd->fs_data);
    return 0;
}

#define NS_GET_USERNS_ 0xb701
#define NS_GET_PARENT_ 0xb702
#define NS_GET_NSTYPE_ 0xb703
#define NS_GET_OWNER_UID_ 0xb704

static ssize_t nsfs_ioctl_size(int cmd) {
    return cmd == NS_GET_OWNER_UID_ ? sizeof(dword_t) : 0;
}
// Another one, as a file; only those that are around what the caller is in are
// not for it to see.
static int ns_give(struct ns *ns, bool visible) {
    if (!visible)
        return _EPERM;
    struct fd *fd = ns_open(ns_retain(ns));
    return IS_ERR(fd) ? PTR_ERR(fd) : f_install(fd, O_CLOEXEC_);
}
static int nsfs_ioctl(struct fd *fd, int cmd, void *arg) {
    struct ns *ns = fd->fs_data;
    struct ns *user = ns->user != NULL ? (struct ns *) ns->user : user_ns_type.first;
    switch (cmd) {
        case NS_GET_PARENT_:
            if (ns->type == &pid_ns_type) {
                struct pid_ns *parent = ((struct pid_ns *) ns)->parent;
                struct pid_ns *mine = current->pid_ns != NULL ? current->pid_ns : (struct pid_ns *) pid_ns_type.first;
                return parent == NULL ? _EPERM : ns_give(&parent->ns, pid_ns_is_in(parent, mine));
            }
            if (ns->type != &user_ns_type)
                return _EINVAL;
            // fallthrough
        case NS_GET_USERNS_:
            return ns_give(user, ns != user_ns_type.first && user_ns_is_in((struct user_ns *) user, (struct user_ns *) ns_current(NS_USER)));
        case NS_GET_OWNER_UID_:
            if (ns->type != &user_ns_type)
                return _EINVAL;
            *(dword_t *) arg = uid_nr(user_ns_maker(ns));
            return 0;
        case NS_GET_NSTYPE_:
            return ns->type->flag;
    }
    return _ENOTTY;
}

static const struct fd_ops nsfs_ops = {
    .close = nsfs_close,
    .ioctl_size = nsfs_ioctl_size,
    .ioctl = nsfs_ioctl,
};

dword_t sys_setns(fd_t f, dword_t flags) {
    STRACE("setns(%d, %#x)", f, flags);
    FD_HELD fd = f_get_retained(f);
    if (fd == NULL)
        return _EBADF;
    if (fd->ops != &nsfs_ops)
        return _EINVAL;
    struct ns *ns = fd->fs_data;
    if (flags != 0 && flags != ns->type->flag)
        return _EINVAL;
    const bool user = ns->type == &user_ns_type;
    if (user && (ns == ns_current(NS_USER) || !is_alone() || current->fs->refcount != 1))
        return _EINVAL;
    if (!root_in(user ? (struct user_ns *) ns : ns->user) || (!user && !is_root_here()))
        return _EPERM;
    // Its children go there: only further in.
    if (ns->type == &pid_ns_type && !pid_ns_is_in((struct pid_ns *) ns, current->pid_ns != NULL ? current->pid_ns : (struct pid_ns *) pid_ns_type.first))
        return _EINVAL;
    struct fs_info *fs = current->fs;
    if (ns->type == &mnt_ns_type && fs->refcount != 1)
        return _EINVAL;     // others would be taken along
    struct nsproxy *set = nsproxy_with(current->nsproxy, 0, ns);
    if (set == NULL)
        return _ENOMEM;
    int err = ns->type == &mnt_ns_type ? fs_info_enter(fs, (struct mnt_ns *) ns) : 0;
    if (err < 0) {
        nsproxy_release(set);
        return err;
    }
    nsproxy_become(set);
    if (user)
        user_ns_entered(current);
    return 0;
}
