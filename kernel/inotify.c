// inotify: watches on guest paths, fed by the guest's own file operations.
//
// Watches are kept by normalized path, not by inode, and follow the file when
// it or a directory above it is renamed. Not reported: IN_ACCESS, and changes
// the host makes behind the guest's back in a mounted folder.
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "fs/fd.h"
#include "fs/notify.h"
#include "fs/path.h"
#include "fs/poll.h"

static struct fd_ops inotify_ops;

#define IN_CLOEXEC_ O_CLOEXEC_
#define IN_NONBLOCK_ O_NONBLOCK_

#define IN_ALL_EVENTS_ 0xfff
#define IN_Q_OVERFLOW_ 0x4000
#define IN_IGNORED_ 0x8000
#define IN_ONLYDIR_ 0x01000000
#define IN_DONT_FOLLOW_ 0x02000000
#define IN_MASK_CREATE_ 0x10000000
#define IN_MASK_ADD_ 0x20000000
#define IN_ONESHOT_ 0x80000000u

#define FIONREAD_ 0x541b

// Linux's /proc/sys/fs/inotify/max_queued_events
#define MAX_QUEUED_EVENTS 16384

struct inotify_event_ {
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
};

struct event {
    struct list links;
    struct inotify_event_ header;
    char name[];
};

struct inotify {
    struct fd *fd; // not a reference: the fd owns this
    struct list watches;
    struct list events;
    unsigned num_events;
    int next_wd;
};

struct watch {
    struct inotify *inotify;
    struct list by_inotify;
    struct list by_path;
    int wd;
    uint32_t mask;
    char *path;
    unsigned ns;    // the mount namespace the path is of
};

atomic_uint inotify_watch_count;

// Protects everything above. inotify_poll is called with poll locks held and
// must not take it.
static lock_t inotify_lock = LOCK_INITIALIZER;
#define PATH_BUCKETS 1024
static struct list path_buckets[PATH_BUCKETS];
static uint32_t last_cookie;

static struct list *path_bucket(const char *path, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++)
        h = (h ^ (unsigned char) path[i]) * 16777619u;
    struct list *bucket = &path_buckets[h % PATH_BUCKETS];
    if (list_null(bucket))
        list_init(bucket);
    return bucket;
}

static void queue_event(struct inotify *in, int wd, uint32_t mask, uint32_t cookie, const char *name) {
    // Room for the terminator, padded to a multiple of the header like Linux
    size_t len = name == NULL ? 0 : (strlen(name) + sizeof(struct inotify_event_)) & ~(sizeof(struct inotify_event_) - 1);
    if (in->num_events >= MAX_QUEUED_EVENTS) {
        if (in->num_events > MAX_QUEUED_EVENTS)
            return;
        wd = -1, mask = IN_Q_OVERFLOW_, cookie = 0, len = 0, name = NULL;
    }
    // An event equal to the newest unread one is merged into it
    if (!list_empty(&in->events)) {
        struct event *last = list_entry(in->events.prev, struct event, links);
        if (last->header.wd == wd && last->header.mask == mask && last->header.cookie == cookie &&
                last->header.len == len && (len == 0 || strcmp(last->name, name) == 0))
            return;
    }
    struct event *event = calloc(1, sizeof(*event) + len);
    if (event == NULL)
        return;
    event->header = (struct inotify_event_) {.wd = wd, .mask = mask, .cookie = cookie, .len = len};
    if (len != 0)
        strcpy(event->name, name);
    list_add_tail(&in->events, &event->links);
    __atomic_store_n(&in->num_events, in->num_events + 1, __ATOMIC_RELEASE);
    notify(&in->fd->cond);
    poll_wakeup_later(in->fd, POLL_READ);   // a file can be closed with the mm lock held
}

static void watch_free(struct watch *watch, bool ignored) {
    if (ignored)
        queue_event(watch->inotify, watch->wd, IN_IGNORED_, 0, NULL);
    list_remove(&watch->by_inotify);
    list_remove(&watch->by_path);
    free(watch->path);
    free(watch);
    inotify_watch_count--;
}

// Report `mask` to the watches on the first `len` bytes of `path`.
// The mount namespace the paths are of: the caller's, but for inotify_path_event_in().
static __thread unsigned events_ns;

static void notify_watches(const char *path, size_t len, uint32_t mask, uint32_t cookie, const char *name) {
    const unsigned ns = events_ns != 0 ? events_ns : ns_current(NS_MNT)->number;
    struct watch *watch, *tmp;
    list_for_each_entry_safe(path_bucket(path, len), watch, tmp, by_path) {
        if (strncmp(watch->path, path, len) != 0 || watch->path[len] != '\0' || watch->ns != ns)
            continue;
        if (!(watch->mask & mask & IN_ALL_EVENTS_))
            continue;
        queue_event(watch->inotify, watch->wd, mask, cookie, name);
        if (watch->mask & IN_ONESHOT_)
            watch_free(watch, true);
    }
}

static void notify_parent(const char *path, uint32_t mask, uint32_t cookie) {
    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash[1] != '\0')
        notify_watches(path, slash - path, mask, cookie, slash + 1);
}

static void notify_self(const char *path, uint32_t mask) {
    notify_watches(path, strcmp(path, "/") == 0 ? 0 : strlen(path), mask, 0, NULL);
}

void inotify_path_event(const char *path, uint32_t mask) {
    lock(&inotify_lock);
    notify_parent(path, mask, 0);
    if (!(mask & IN_CREATE_))
        notify_self(path, mask);
    unlock(&inotify_lock);
}

void inotify_path_event_in(unsigned ns, const char *path, uint32_t mask) {
    events_ns = ns;
    inotify_path_event(path, mask);
    events_ns = 0;
}

void inotify_fd_event(struct fd *fd, uint32_t mask) {
    if (fd->mount == NULL || !(S_ISREG(fd->type) || S_ISDIR(fd->type)))
        return;
    char path[MAX_PATH];
    if (fd->mount->fs->getpath == NULL || generic_getpath(fd, path) < 0)
        return;
    inotify_path_event(path, mask | (S_ISDIR(fd->type) ? IN_ISDIR_ : 0));
}

void inotify_removed(const char *path, bool is_dir, bool last_link) {
    lock(&inotify_lock);
    if (last_link) {
        size_t len = strlen(path);
        struct watch *watch, *tmp;
        list_for_each_entry_safe(path_bucket(path, len), watch, tmp, by_path) {
            if (strcmp(watch->path, path) != 0 || watch->ns != ns_current(NS_MNT)->number)
                continue;
            if (watch->mask & IN_DELETE_SELF_)
                queue_event(watch->inotify, watch->wd, IN_DELETE_SELF_, 0, NULL);
            watch_free(watch, true);
        }
    }
    notify_parent(path, IN_DELETE_ | (is_dir ? IN_ISDIR_ : 0), 0);
    unlock(&inotify_lock);
}

void inotify_renamed(const char *src, const char *dst, bool is_dir) {
    uint32_t dir = is_dir ? IN_ISDIR_ : 0;
    lock(&inotify_lock);
    uint32_t cookie = ++last_cookie;
    notify_parent(src, IN_MOVED_FROM_ | dir, cookie);
    notify_parent(dst, IN_MOVED_TO_ | dir, cookie);

    // What was at dst is gone; what was at or below src is now below dst.
    size_t src_len = strlen(src), dst_len = strlen(dst);
    struct list moved;
    list_init(&moved);
    struct watch *watch, *tmp;
    list_for_each_entry_safe(path_bucket(dst, dst_len), watch, tmp, by_path) {
        if (strcmp(watch->path, dst) != 0 || watch->ns != ns_current(NS_MNT)->number)
            continue;
        if (watch->mask & IN_DELETE_SELF_)
            queue_event(watch->inotify, watch->wd, IN_DELETE_SELF_, 0, NULL);
        watch_free(watch, true);
    }
    for (int i = 0; i < PATH_BUCKETS; i++) {
        // A plain file has nothing below it
        struct list *bucket = is_dir ? &path_buckets[i] : path_bucket(src, src_len);
        if (!list_null(bucket)) {
            list_for_each_entry_safe(bucket, watch, tmp, by_path) {
                if (watch->ns != ns_current(NS_MNT)->number || strncmp(watch->path, src, src_len) != 0 ||
                        (watch->path[src_len] != '\0' && watch->path[src_len] != '/'))
                    continue;
                size_t rest = strlen(watch->path + src_len);
                char *path = malloc(dst_len + rest + 1);
                if (path == NULL)
                    continue;
                memcpy(path, dst, dst_len);
                memcpy(path + dst_len, watch->path + src_len, rest + 1);
                free(watch->path);
                watch->path = path;
                list_remove(&watch->by_path);
                list_add_tail(&moved, &watch->by_path);
            }
        }
        if (!is_dir)
            break;
    }
    list_for_each_entry_safe(&moved, watch, tmp, by_path) {
        list_remove(&watch->by_path);
        list_add_tail(path_bucket(watch->path, strlen(watch->path)), &watch->by_path);
    }
    notify_self(dst, IN_MOVE_SELF_ | dir);
    unlock(&inotify_lock);
}

static int inotify_close(struct fd *fd) {
    struct inotify *in = fd->data;
    lock(&inotify_lock);
    struct watch *watch, *tmp;
    list_for_each_entry_safe(&in->watches, watch, tmp, by_inotify)
        watch_free(watch, false);
    unlock(&inotify_lock);
    struct event *event, *tmp_event;
    list_for_each_entry_safe(&in->events, event, tmp_event, links)
        free(event);
    free(in);
    return 0;
}

fd_t sys_inotify_init1(int_t flags) {
    STRACE("inotify_init1(%#x)", flags);
    if (flags & ~(IN_CLOEXEC_|IN_NONBLOCK_))
        return _EINVAL;

    struct inotify *in = calloc(1, sizeof(*in));
    if (in == NULL)
        return _ENOMEM;
    list_init(&in->watches);
    list_init(&in->events);
    in->next_wd = 1;
    struct fd *fd = adhoc_fd_create(&inotify_ops);
    if (fd == NULL) {
        free(in);
        return _ENOMEM;
    }
    in->fd = fd;
    fd->data = in;
    return f_install(fd, flags);
}

fd_t sys_inotify_init(void) {
    return sys_inotify_init1(0);
}

static struct fd *inotify_get(fd_t f, int *err) {
    struct fd *fd = f_get_retained(f);
    *err = _EBADF;
    if (fd != NULL && fd->ops != &inotify_ops) {
        fd_close(fd);
        fd = NULL;
        *err = _EINVAL;
    }
    return fd;
}

int_t sys_inotify_add_watch(fd_t inotify_f, addr_t path_addr, uint_t mask) {
    char path_raw[MAX_PATH];
    if (user_read_string(path_addr, path_raw, sizeof(path_raw)))
        return _EFAULT;
    STRACE("inotify_add_watch(%d, \"%s\", %#x)", inotify_f, path_raw, mask);
    if (!(mask & IN_ALL_EVENTS_) || (mask & IN_MASK_ADD_ && mask & IN_MASK_CREATE_))
        return _EINVAL;

    int err;
    struct fd *fd = inotify_get(inotify_f, &err);
    if (fd == NULL)
        return err;
    struct inotify *in = fd->data;

    char path[MAX_PATH], full[MAX_PATH];
    err = path_normalize(AT_PWD, path_raw, path, mask & IN_DONT_FOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        goto out;
    strcpy(full, path);
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat = {};
    err = mount->fs->stat(mount, path, &stat);
    mount_release(mount);
    if (err < 0)
        goto out;
    err = access_check(&stat, AC_R);
    if (err < 0)
        goto out;
    err = _ENOTDIR;
    if (mask & IN_ONLYDIR_ && !S_ISDIR(stat.mode))
        goto out;

    size_t len = strlen(full);
    lock(&inotify_lock);
    struct watch *watch;
    list_for_each_entry(path_bucket(full, len), watch, by_path) {
        if (watch->inotify != in || strcmp(watch->path, full) != 0 || watch->ns != ns_current(NS_MNT)->number)
            continue;
        err = _EEXIST;
        if (!(mask & IN_MASK_CREATE_)) {
            watch->mask = mask & IN_MASK_ADD_ ? watch->mask | mask : mask;
            err = watch->wd;
        }
        goto out_unlock;
    }
    err = _ENOMEM;
    watch = calloc(1, sizeof(*watch));
    if (watch == NULL)
        goto out_unlock;
    watch->path = strdup(full);
    if (watch->path == NULL) {
        free(watch);
        goto out_unlock;
    }
    watch->inotify = in;
    watch->ns = ns_current(NS_MNT)->number;
    watch->mask = mask;
    err = watch->wd = in->next_wd++;
    list_add_tail(&in->watches, &watch->by_inotify);
    list_add_tail(path_bucket(full, len), &watch->by_path);
    inotify_watch_count++;
out_unlock:
    unlock(&inotify_lock);
out:
    fd_close(fd);
    return err;
}

int_t sys_inotify_rm_watch(fd_t inotify_f, int_t wd) {
    STRACE("inotify_rm_watch(%d, %d)", inotify_f, wd);
    int err;
    struct fd *fd = inotify_get(inotify_f, &err);
    if (fd == NULL)
        return err;
    struct inotify *in = fd->data;
    err = _EINVAL;
    lock(&inotify_lock);
    struct watch *watch, *tmp;
    list_for_each_entry_safe(&in->watches, watch, tmp, by_inotify) {
        if (watch->wd == wd) {
            watch_free(watch, true);
            err = 0;
            break;
        }
    }
    unlock(&inotify_lock);
    fd_close(fd);
    return err;
}

static ssize_t inotify_read(struct fd *fd, void *buf, size_t bufsize) {
    struct inotify *in = fd->data;
    lock(&inotify_lock);
    while (list_empty(&in->events)) {
        if (fd->flags & O_NONBLOCK_) {
            unlock(&inotify_lock);
            return _EAGAIN;
        }
        if (wait_for(&fd->cond, &inotify_lock, NULL)) {
            unlock(&inotify_lock);
            return _EINTR;
        }
    }
    size_t done = 0;
    struct event *event, *tmp;
    list_for_each_entry_safe(&in->events, event, tmp, links) {
        size_t size = sizeof(event->header) + event->header.len;
        if (size > bufsize - done)
            break;
        memcpy((char *) buf + done, &event->header, size);
        done += size;
        list_remove(&event->links);
        free(event);
        __atomic_store_n(&in->num_events, in->num_events - 1, __ATOMIC_RELEASE);
    }
    unlock(&inotify_lock);
    return done != 0 ? (ssize_t) done : _EINVAL;
}

static int inotify_poll(struct fd *fd) {
    struct inotify *in = fd->data;
    return __atomic_load_n(&in->num_events, __ATOMIC_ACQUIRE) != 0 ? POLL_READ : 0;
}

static ssize_t inotify_ioctl_size(int cmd) {
    return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1;
}

static int inotify_ioctl(struct fd *fd, int UNUSED(cmd), void *arg) {
    struct inotify *in = fd->data;
    dword_t size = 0;
    lock(&inotify_lock);
    struct event *event;
    list_for_each_entry(&in->events, event, links)
        size += sizeof(event->header) + event->header.len;
    unlock(&inotify_lock);
    memcpy(arg, &size, sizeof(size));
    return 0;
}

static struct fd_ops inotify_ops = {
    .kind = "inotify",
    .read = inotify_read,
    .poll = inotify_poll,
    .ioctl_size = inotify_ioctl_size,
    .ioctl = inotify_ioctl,
    .close = inotify_close,
};
