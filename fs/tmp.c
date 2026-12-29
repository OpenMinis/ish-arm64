#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "fs/dev.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/tmp.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

// Names, owners and modes are in memory. What is in the files is in files of the
// host's, one for each and called by its number, in a folder of its own among
// the host's temporary ones: so all that can be done with an open file, mmap()
// and flock() included, is realfs's, and the memory of the app stays free. They
// go with the mount, with the process, or, if that was killed, at the next start.

const char *tmpfs_folder = NULL;

// An extended attribute, for a file system on top of this one (fs/overlay.h).
struct tmp_attribute {
    struct tmp_attribute *next;
    size_t size;
    char *value;
    char name[];
};

struct tmp_node {
    unsigned refs;              // by its names
    struct statbuf stat;        // of a file: size and times are the host's
    // What the host says since utimensat(), and what was asked for: it may keep less of
    // it (NTFS has steps of 100 ns). [0] when it was read, [1] when it was written.
    struct { struct timespec asked, kept; } times[2];
    struct list inside;         // of a folder: struct tmp_name, the oldest first
    unsigned long next_index;
    char *target;               // of a symlink
    struct tmp_attribute *attributes;
};

// A name in a folder. An open file has one, too: it stays when the name goes.
struct tmp_name {
    unsigned refs;              // the tree, those in the folder, open files
    char *text;
    struct tmp_node *node;      // NULL: only where somebody reading the folder is
    struct tmp_name *folder;    // NULL: the root
    unsigned long index;        // in the folder, for telldir()
    struct list others;
    struct tmp_name *next;      // with the same hash
    bool linked;
};

struct tmp_fs {
    lock_t lock;                // all of the above
    struct tmp_name *root;
    struct tmp_name **names;    // by folder and text
    size_t buckets, count;
    uint64_t last_inode;
    dev_t_ dev;
    char *host;                 // the folder of the files
    off_t limit;                // size=, 0: none
    lock_t grow_lock;
    off_t used;                 // only with a limit
    struct tmp_fs *next;        // tmp_all
};

static struct tmp_fs *tmp_fs(struct mount *mount) {
    return mount->data;
}

// ==== The host's folder ====

#define HOST_PREFIX "ish-tmpfs."
static struct tmp_fs *tmp_all;
static pthread_mutex_t tmp_all_lock = PTHREAD_MUTEX_INITIALIZER;

static void host_name(char *buf, const struct tmp_node *node) {
    sprintf(buf, "/%llu", (unsigned long long) node->stat.inode);
}

// Only what is called by a number: nobody else's files, should there be any.
static void remove_folder(const char *path) {
    DIR *dir = opendir(path);
    if (dir == NULL)
        return;
    struct dirent *entry;
    char file[PATH_MAX];
    while ((entry = readdir(dir)) != NULL)
        if (entry->d_name[strspn(entry->d_name, "0123456789")] == '\0' && snprintf(file, sizeof(file), "%s/%s", path, entry->d_name) < (int) sizeof(file))
            unlink(file);
    closedir(dir);
    rmdir(path);
}

static void remove_all(void) {
    pthread_mutex_lock(&tmp_all_lock);
    for (struct tmp_fs *fs = tmp_all; fs != NULL; fs = fs->next)
        remove_folder(fs->host);
    tmp_all = NULL;
    pthread_mutex_unlock(&tmp_all_lock);
}

// What processes left that did not get to it.
static void remove_left(const char *base) {
#ifndef _WIN32
    DIR *dir = opendir(base);
    if (dir == NULL)
        return;
    struct dirent *entry;
    char path[PATH_MAX];
    while ((entry = readdir(dir)) != NULL) {
        int pid, n, len = 0;
        if (sscanf(entry->d_name, HOST_PREFIX "%d.%d%n", &pid, &n, &len) != 2 || entry->d_name[len] != '\0' || pid <= 0)
            continue;
        if ((pid == getpid() || (kill(pid, 0) < 0 && errno == ESRCH)) && snprintf(path, sizeof(path), "%s/%s", base, entry->d_name) < (int) sizeof(path))
            remove_folder(path);
    }
    closedir(dir);
#else
    (void) base;
#endif
}

static int make_folder(struct mount *mount, struct tmp_fs *fs) {
    static char base[PATH_MAX];
    pthread_mutex_lock(&tmp_all_lock);
    if (base[0] == '\0' && realfs_temporary(tmpfs_folder, base, sizeof(base))) {
        remove_left(base);
        atexit(remove_all);
    }
    static int number;
    char path[PATH_MAX];
    int err = _ENOENT;
    if (base[0] != '\0' && snprintf(path, sizeof(path), "%s/" HOST_PREFIX "%d.%d", base, getpid(), ++number) < (int) sizeof(path)) {
        err = 0;
        if (mkdir(path, 0700) < 0 || (mount->root_fd = open(path, O_RDONLY | O_DIRECTORY)) < 0)
            err = errno_map();
    }
    if (err == 0) {
        fcntl(mount->root_fd, F_SETFD, FD_CLOEXEC);
        fs->host = strdup(path);
        fs->dev = dev_make(0, 256 + number);
        fs->next = tmp_all;
        tmp_all = fs;
    }
    pthread_mutex_unlock(&tmp_all_lock);
    return err;
}

// ==== Names. All with the lock ====

static void times_now(struct statbuf *stat, bool changed) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    stat->ctime = now.tv_sec;
    stat->ctime_nsec = now.tv_nsec;
    if (changed) {
        stat->mtime = now.tv_sec;
        stat->mtime_nsec = now.tv_nsec;
    }
}

static struct tmp_node *node_new(struct tmp_fs *fs, struct tmp_node *folder, mode_t_ mode) {
    struct tmp_node *node = calloc(1, sizeof(*node));
    if (node == NULL)
        return NULL;
    list_init(&node->inside);
    node->next_index = 2;       // behind . and ..
    node->stat = (struct statbuf) {
        .dev = fs->dev, .inode = ++fs->last_inode, .mode = mode, .blksize = 4096,
        .uid = current != NULL ? current->euid : 0, .gid = current != NULL ? current->egid : 0,
    };
    if (folder != NULL && folder->stat.mode & S_ISGID) {
        node->stat.gid = folder->stat.gid;
        if (S_ISDIR(mode))
            node->stat.mode |= S_ISGID;
    }
    if (S_ISDIR(mode))
        node->stat.nlink = 1;   // its .
    times_now(&node->stat, true);
    node->stat.atime = node->stat.mtime;
    node->stat.atime_nsec = node->stat.mtime_nsec;
    return node;
}

static void attribute_free(struct tmp_attribute *attribute) {
    free(attribute->value);
    free(attribute);
}

static void node_free(struct tmp_node *node) {
    for (struct tmp_attribute *next; node->attributes != NULL; node->attributes = next) {
        next = node->attributes->next;
        attribute_free(node->attributes);
    }
    free(node->target);
    free(node);
}

static void name_release(struct tmp_name *name) {
    while (name != NULL && --name->refs == 0) {
        struct tmp_name *folder = name->folder;
        if (name->node != NULL && --name->node->refs == 0)
            node_free(name->node);
        free(name->text);
        free(name);
        name = folder;
    }
}

static struct tmp_name *name_new(struct tmp_node *node, const char *text) {
    struct tmp_name *name = calloc(1, sizeof(*name));
    if (name == NULL || (name->text = strdup(text)) == NULL) {
        free(name);
        return NULL;
    }
    name->refs = 1;
    name->node = node;
    if (node != NULL)
        node->refs++;
    return name;
}

static size_t bucket(struct tmp_fs *fs, struct tmp_name *folder, const char *text, size_t len) {
    uint64_t hash = 0xcbf29ce484222325ull ^ folder->node->stat.inode;
    for (size_t i = 0; i < len; i++)
        hash = (hash ^ (unsigned char) text[i]) * 0x100000001b3ull;
    return (hash ^ hash >> 32) & (fs->buckets - 1);
}

static struct tmp_name *name_find(struct tmp_fs *fs, struct tmp_name *folder, const char *text, size_t len) {
    struct tmp_name *name = fs->names[bucket(fs, folder, text, len)];
    while (name != NULL && !(name->folder == folder && strncmp(name->text, text, len) == 0 && name->text[len] == '\0'))
        name = name->next;
    return name;
}

static void names_grow(struct tmp_fs *fs) {
    struct tmp_name **old = fs->names, **new = calloc(fs->buckets * 2, sizeof(*new));
    if (new == NULL)
        return;     // the chains get longer
    size_t buckets = fs->buckets;
    fs->names = new;
    fs->buckets *= 2;
    for (size_t i = 0; i < buckets; i++) {
        struct tmp_name *name, *next;
        for (name = old[i]; name != NULL; name = next) {
            next = name->next;
            size_t b = bucket(fs, name->folder, name->text, strlen(name->text));
            name->next = new[b];
            new[b] = name;
        }
    }
    free(old);
}

// Takes over the caller's reference to the name.
static void name_link(struct tmp_fs *fs, struct tmp_name *folder, struct tmp_name *name) {
    if (fs->count >= fs->buckets)
        names_grow(fs);
    folder->refs++;
    name->folder = folder;
    name->index = folder->node->next_index++;
    name->linked = true;
    list_add_tail(&folder->node->inside, &name->others);
    size_t b = bucket(fs, folder, name->text, strlen(name->text));
    name->next = fs->names[b];
    fs->names[b] = name;
    fs->count++;
    name->node->stat.nlink++;
    if (S_ISDIR(name->node->stat.mode))
        folder->node->stat.nlink++;
    folder->node->stat.size += 20;
    times_now(&folder->node->stat, true);
    times_now(&name->node->stat, false);
}

// It stays a name in its folder for who has it open, but nobody finds it.
static void name_unlink(struct tmp_fs *fs, struct tmp_name *name) {
    struct tmp_name **at = &fs->names[bucket(fs, name->folder, name->text, strlen(name->text))];
    while (*at != name)
        at = &(*at)->next;
    *at = name->next;
    fs->count--;
    list_remove(&name->others);
    name->linked = false;
    name->node->stat.nlink--;
    if (S_ISDIR(name->node->stat.mode))
        name->folder->node->stat.nlink--;
    name->folder->node->stat.size -= 20;
    times_now(&name->folder->node->stat, true);
    times_now(&name->node->stat, false);
}

static bool has_host_file(const struct tmp_node *node) {
    return S_ISREG(node->stat.mode);    // (a named pipe is a name only: fs/pipenode.h)
}

static void account(struct tmp_fs *fs, off_t change) {
    if (fs->limit == 0)
        return;
    lock(&fs->grow_lock);
    fs->used += change;
    unlock(&fs->grow_lock);
}

// Its last name is gone: what is in it is there only for who has it open.
static void host_forget(struct mount *mount, struct tmp_node *node) {
    if (!has_host_file(node) || node->stat.nlink != 0)
        return;
    char file[32];
    host_name(file, node);
    struct stat stat;
    if (tmp_fs(mount)->limit != 0 && fstatat(mount->root_fd, file + 1, &stat, AT_SYMLINK_NOFOLLOW) == 0) {
        node->stat.size = stat.st_size;
        account(tmp_fs(mount), -stat.st_size);
    }
    unlinkat(mount->root_fd, file + 1, 0);
}

// Not retained. An ERR_PTR when it is not there; *folder and *text, if they are
// wanted: where it would be, if that is there.
static struct tmp_name *lookup(struct tmp_fs *fs, const char *path, struct tmp_name **folder, const char **text) {
    struct tmp_name *name = fs->root, *in = NULL;
    const char *last = "";
    while (*path == '/') {
        if (name == NULL)
            return ERR_PTR(_ENOENT);
        if (!S_ISDIR(name->node->stat.mode))
            return ERR_PTR(_ENOTDIR);
        in = name;
        last = ++path;
        size_t len = strcspn(path, "/");
        if (len > MAX_NAME)
            return ERR_PTR(_ENAMETOOLONG);
        name = name_find(fs, in, path, len);
        path += len;
    }
    if (folder != NULL) {
        *folder = in;
        *text = last;
    }
    return name != NULL ? name : ERR_PTR(_ENOENT);
}

// A new one of that kind at the path.
static int make(struct mount *mount, const char *path, mode_t_ mode, dev_t_ rdev, const char *target, struct tmp_name **made) {
    struct tmp_fs *fs = tmp_fs(mount);
    struct tmp_name *folder = NULL, *name;
    const char *text;
    name = lookup(fs, path, &folder, &text);
    if (!IS_ERR(name))
        return _EEXIST;
    if (folder == NULL || PTR_ERR(name) != _ENOENT)
        return PTR_ERR(name);
    if (!folder->linked && folder != fs->root)
        return _ENOENT;
    struct tmp_node *node = node_new(fs, folder->node, mode);
    name = node != NULL ? name_new(node, text) : NULL;
    int err = name == NULL ? _ENOMEM : 0;
    if (err == 0 && target != NULL) {
        node->target = strdup(target);
        node->stat.size = strlen(target);
        err = node->target == NULL ? _ENOMEM : 0;
    }
    if (err == 0 && has_host_file(node)) {
        char file[32];
        host_name(file, node);
        err = realfs.mknod(mount, file, (mode & S_IFMT) | 0600, 0);
    }
    if (err < 0) {
        if (name != NULL)
            name_release(name);
        else if (node != NULL)
            node_free(node);
        return err;
    }
    node->stat.rdev = rdev;
    name_link(fs, folder, name);
    if (made != NULL)
        *made = name;
    return 0;
}

// ==== The file system ====

static bool option_size(const char *text, off_t *size) {
    char *end;
    unsigned long long n = strtoull(text, &end, 0);
    if (end == text)
        return false;
    switch (*end) {
        case 'g': case 'G': n <<= 30; end++; break;
        case 'm': case 'M': n <<= 20; end++; break;
        case 'k': case 'K': n <<= 10; end++; break;
        case '%': n = 0; end++; break;      // of a memory that this does not use
    }
    *size = n;
    return *end == '\0' && n <= LLONG_MAX;
}

static int tmpfs_options(const char *info, struct tmp_fs *fs) {
    struct statbuf *root = &fs->root->node->stat;
    char *options = strdup(info != NULL ? info : ""), *rest = options, *option;
    int err = options == NULL ? _ENOMEM : 0;
    while (err == 0 && (option = strsep(&rest, ",")) != NULL) {
        char *value = strchr(option, '=');
        if (*option == '\0')
            continue;
        if (value == NULL)
            continue;       // (noswap, inode64, huge and the like say nothing here)
        *value++ = '\0';
        char *end = value;
        if (strcmp(option, "size") == 0) {
            if (!option_size(value, &fs->limit))
                err = _EINVAL;
        } else if (strcmp(option, "mode") == 0) {
            root->mode = S_IFDIR | (strtoul(value, &end, 8) & 07777);
        } else if (strcmp(option, "uid") == 0) {
            root->uid = uid_from(strtoul(value, &end, 10));
            err = root->uid == (uid_t_) -1 ? _EINVAL : 0;
        } else if (strcmp(option, "gid") == 0) {
            root->gid = gid_from(strtoul(value, &end, 10));
            err = root->gid == (uid_t_) -1 ? _EINVAL : 0;
        } else {
            continue;
        }
        if (*value == '\0' || (end != value && *end != '\0') || (end == value && strcmp(option, "size") != 0))
            err = _EINVAL;
    }
    free(options);
    return err;
}

static void tmpfs_free(struct mount *mount, struct tmp_fs *fs) {
    for (size_t i = 0; i < fs->buckets; i++) {
        struct tmp_name *name, *next;
        for (name = fs->names[i]; name != NULL; name = next) {
            next = name->next;
            if (--name->node->refs == 0)
                node_free(name->node);
            free(name->text);
            free(name);
        }
    }
    free(fs->names);
    if (fs->root != NULL) {
        node_free(fs->root->node);
        free(fs->root->text);
        free(fs->root);
    }
    if (fs->host != NULL) {
        close(mount->root_fd);
        remove_folder(fs->host);
        free(fs->host);
    }
    free(fs);
    mount->data = NULL;
}

static int tmpfs_mount(struct mount *mount) {
    struct tmp_fs *fs = calloc(1, sizeof(*fs));
    if (fs == NULL)
        return _ENOMEM;
    lock_init(&fs->lock);
    lock_init(&fs->grow_lock);
    fs->buckets = 64;
    fs->names = calloc(fs->buckets, sizeof(*fs->names));
    int err = fs->names == NULL ? _ENOMEM : make_folder(mount, fs);
    if (err == 0) {
        struct tmp_node *node = node_new(fs, NULL, S_IFDIR | 01777);
        fs->root = node != NULL ? name_new(node, "") : NULL;
        if (fs->root == NULL) {
            free(node);
            err = _ENOMEM;
        } else {
            node->stat.nlink = 2;
            node->stat.size = 40;
            err = tmpfs_options(mount->info, fs);
        }
    }
    mount->data = fs;
    if (err < 0) {
        struct tmp_fs **at;
        pthread_mutex_lock(&tmp_all_lock);
        for (at = &tmp_all; *at != NULL && *at != fs; at = &(*at)->next);
        if (*at != NULL)
            *at = fs->next;
        pthread_mutex_unlock(&tmp_all_lock);
        if (fs->names == NULL)
            fs->buckets = 0;
        tmpfs_free(mount, fs);
    }
    return err;
}

// Nobody has any of it open: mount_remove() would have said EBUSY.
static int tmpfs_umount(struct mount *mount) {
    struct tmp_fs *fs = tmp_fs(mount), **at;
    pthread_mutex_lock(&tmp_all_lock);
    for (at = &tmp_all; *at != NULL && *at != fs; at = &(*at)->next);
    if (*at != NULL)
        *at = fs->next;
    pthread_mutex_unlock(&tmp_all_lock);
    tmpfs_free(mount, fs);
    return 0;
}

static int tmpfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct tmp_fs *fs = tmp_fs(mount);
    int err = realfs.statfs(mount, stat);
    if (err < 0 || fs->limit == 0)
        return err;
    lock(&fs->grow_lock);
    off_t left = fs->used < fs->limit ? fs->limit - fs->used : 0;
    unlock(&fs->grow_lock);
    stat->bsize = stat->frsize = 4096;
    stat->blocks = (fs->limit + 4095) / 4096;
    stat->bfree = stat->bavail = left / 4096;
    return 0;
}

static const struct fd_ops tmpfs_fdops;
static struct fd_ops tmpfs_limited_fdops;
static void make_limited_fdops(void);

static struct fd *open_name(struct mount *mount, struct tmp_name *name, int flags) {
    struct tmp_node *node = name->node;
    char file[32];
    host_name(file, node);
    int host = -1;
    const struct fd_ops *ops = &tmpfs_fdops;
    if (S_ISREG(node->stat.mode) && !(flags & O_PATH_)) {
        int host_flags = flags & O_RDWR_ ? O_RDWR : flags & O_WRONLY_ ? O_WRONLY : O_RDONLY;
        if (flags & O_APPEND_)
            host_flags |= O_APPEND;
        if (flags & O_NONBLOCK_)
            host_flags |= O_NONBLOCK;
        if (flags & O_TRUNC_) {
            host_flags |= O_TRUNC;
            struct stat stat;
            if (tmp_fs(mount)->limit != 0 && fstatat(mount->root_fd, file + 1, &stat, AT_SYMLINK_NOFOLLOW) == 0)
                account(tmp_fs(mount), -stat.st_size);
        }
        host = openat(mount->root_fd, file + 1, host_flags);
        if (host < 0)
            return ERR_PTR(errno_map());
        fcntl(host, F_SETFD, FD_CLOEXEC);
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, make_limited_fdops);
        ops = tmp_fs(mount)->limit != 0 ? &tmpfs_limited_fdops : &realfs_fdops;
    }
    struct fd *fd = fd_create(ops);
    if (fd == NULL) {
        if (host >= 0)
            close(host);
        return ERR_PTR(_ENOMEM);
    }
    fd->real_fd = host;
    return fd;
}

static struct fd *tmpfs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    int err = 0;
    if (IS_ERR(name)) {
        err = PTR_ERR(name);
        if (err == _ENOENT && flags & O_CREAT_)
            err = make(mount, path, S_IFREG | (mode & 07777), 0, NULL, &name);
    } else if (flags & O_CREAT_ && flags & O_EXCL_) {
        err = _EEXIST;
    }
    struct fd *fd = err < 0 ? ERR_PTR(err) : open_name(mount, name, flags);
    if (!IS_ERR(fd)) {
        name->refs++;
        fd->tmpfs.name = name;
    }
    unlock(&fs->lock);
    return fd;
}

static int tmpfs_close(struct fd *fd) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    lock(&fs->lock);
    if (fd->tmpfs.at != NULL) {
        list_remove_safe(&fd->tmpfs.at->others);
        name_release(fd->tmpfs.at);
    }
    name_release(fd->tmpfs.name);
    unlock(&fs->lock);
    return 0;
}

static void with_host_stat(struct statbuf *stat, const struct stat *host) {
    stat->size = host->st_size;
    stat->blocks = host->st_blocks;
    stat->atime = host->st_atime;
    stat->mtime = host->st_mtime;
    bool later = host->st_ctime > stat->ctime;
#if __APPLE__
#define TIMESPEC(x) st_##x##timespec
#else
#define TIMESPEC(x) st_##x##tim
#endif
    later = later || (host->st_ctime == stat->ctime && host->TIMESPEC(c).tv_nsec > stat->ctime_nsec);
    stat->atime_nsec = host->TIMESPEC(a).tv_nsec;
    stat->mtime_nsec = host->TIMESPEC(m).tv_nsec;
    if (later) {
        stat->ctime = host->st_ctime;
        stat->ctime_nsec = host->TIMESPEC(c).tv_nsec;
    }
#undef TIMESPEC
}

static bool same_time(uint64_t sec, uint64_t nsec, struct timespec time) {
    return sec == (uint64_t) time.tv_sec && nsec == (uint64_t) time.tv_nsec && (sec | nsec) != 0;
}

static void node_stat(struct mount *mount, struct tmp_node *node, int host, struct statbuf *stat) {
    *stat = node->stat;
    struct stat of;
    char file[32];
    host_name(file, node);
    if (S_ISREG(stat->mode) && (host >= 0 ? fstat(host, &of) : fstatat(mount->root_fd, file + 1, &of, AT_SYMLINK_NOFOLLOW)) == 0) {
        with_host_stat(stat, &of);
        if (same_time(stat->atime, stat->atime_nsec, node->times[0].kept))
            stat->atime_nsec = node->times[0].asked.tv_nsec;
        if (same_time(stat->mtime, stat->mtime_nsec, node->times[1].kept))
            stat->mtime_nsec = node->times[1].asked.tv_nsec;
    }
}

static int tmpfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    if (!IS_ERR(name))
        node_stat(mount, name->node, -1, stat);
    unlock(&fs->lock);
    return IS_ERR(name) ? PTR_ERR(name) : 0;
}

static int tmpfs_fstat(struct fd *fd, struct statbuf *stat) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    lock(&fs->lock);
    node_stat(fd->mount, fd->tmpfs.name->node, fd->real_fd, stat);
    unlock(&fs->lock);
    return 0;
}

static ssize_t tmpfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    ssize_t res = IS_ERR(name) ? PTR_ERR(name) : S_ISLNK(name->node->stat.mode) ? (ssize_t) name->node->stat.size : _EINVAL;
    if (res >= 0) {
        if ((size_t) res > bufsize)
            res = bufsize;
        memcpy(buf, name->node->target, res);
    }
    unlock(&fs->lock);
    return res;
}

static int tmpfs_make(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev, const char *target) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    int err = make(mount, path, mode, dev, target, NULL);
    unlock(&fs->lock);
    return err;
}
static int tmpfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    int err = tmpfs_make(mount, path, S_IFDIR | (mode & 07777), 0, NULL);
    return err;
}
static int tmpfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    return tmpfs_make(mount, path, mode, S_ISCHR(mode) || S_ISBLK(mode) ? dev : 0, NULL);
}
static int tmpfs_symlink(struct mount *mount, const char *target, const char *link) {
    return tmpfs_make(mount, link, S_IFLNK | 0777, 0, target);
}

static int tmpfs_link(struct mount *mount, const char *src, const char *dst) {
    struct tmp_fs *fs = tmp_fs(mount);
    struct tmp_name *folder = NULL, *new;
    const char *text;
    lock(&fs->lock);
    struct tmp_name *from = lookup(fs, src, NULL, NULL), *there = lookup(fs, dst, &folder, &text);
    int err = 0;
    if (IS_ERR(from))
        err = PTR_ERR(from);
    else if (!IS_ERR(there))
        err = _EEXIST;
    else if (folder == NULL || PTR_ERR(there) != _ENOENT)
        err = PTR_ERR(there);
    else if (S_ISDIR(from->node->stat.mode))
        err = _EPERM;
    else if ((new = name_new(from->node, text)) == NULL)
        err = _ENOMEM;
    else
        name_link(fs, folder, new);
    unlock(&fs->lock);
    return err;
}

static int take_away(struct mount *mount, const char *path, bool is_folder) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    int err = 0;
    if (IS_ERR(name))
        err = PTR_ERR(name);
    else if (name == fs->root)
        err = _EBUSY;
    else if (S_ISDIR(name->node->stat.mode) != is_folder)
        err = is_folder ? _ENOTDIR : _EISDIR;
    else if (is_folder && name->node->stat.size != 0)
        err = _ENOTEMPTY;
    if (err == 0) {
        name_unlink(fs, name);
        host_forget(mount, name->node);
        name_release(name);
    }
    unlock(&fs->lock);
    return err;
}
static int tmpfs_unlink(struct mount *mount, const char *path) {
    return take_away(mount, path, false);
}
static int tmpfs_rmdir(struct mount *mount, const char *path) {
    return take_away(mount, path, true);
}

static int tmpfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct tmp_fs *fs = tmp_fs(mount);
    struct tmp_name *folder = NULL;
    const char *text;
    char *copy = NULL;
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, src, NULL, NULL), *there = lookup(fs, dst, &folder, &text);
    int err = 0;
    if (IS_ERR(name))
        err = PTR_ERR(name);
    else if (IS_ERR(there) && (folder == NULL || PTR_ERR(there) != _ENOENT))
        err = PTR_ERR(there);
    else if (name == fs->root || there == fs->root)
        err = _EBUSY;
    if (err < 0 || (!IS_ERR(there) && there->node == name->node))
        goto out;       // (two names of one file stay both)
    const bool is_folder = S_ISDIR(name->node->stat.mode);
    for (struct tmp_name *in = folder; in != NULL; in = in->folder)
        if (in == name)
            err = _EINVAL;      // into itself
    if (err == 0 && !IS_ERR(there)) {
        if (S_ISDIR(there->node->stat.mode) != is_folder)
            err = is_folder ? _ENOTDIR : _EISDIR;
        else if (is_folder && there->node->stat.size != 0)
            err = _ENOTEMPTY;
    }
    if (err == 0 && (copy = strdup(text)) == NULL)
        err = _ENOMEM;
    if (err < 0)
        goto out;
    if (!IS_ERR(there)) {
        name_unlink(fs, there);
        host_forget(mount, there->node);
        name_release(there);
    }
    // The same name elsewhere: who has it open finds it there.
    struct tmp_name *old = name->folder;
    name_unlink(fs, name);
    free(name->text);
    name->text = copy;
    name_link(fs, folder, name);
    name_release(old);
out:
    unlock(&fs->lock);
    return err;
}

static int node_setattr(struct mount *mount, struct tmp_node *node, int host, struct attr attr) {
    if (attr.type == attr_size) {
        if (!S_ISREG(node->stat.mode))
            return S_ISDIR(node->stat.mode) ? _EISDIR : _EINVAL;
        char file[32];
        host_name(file, node);
        int fd = host >= 0 ? host : openat(mount->root_fd, file + 1, O_WRONLY);
        if (fd < 0)
            return errno_map();
        struct stat before = {0};
        fstat(fd, &before);
        int err = ftruncate(fd, attr.size) < 0 ? errno_map() : 0;
        if (fd != host)
            close(fd);
        if (err == 0)
            account(tmp_fs(mount), attr.size - before.st_size);
        return err;
    }
    switch (attr.type) {
        case attr_uid: node->stat.uid = attr.uid; break;
        case attr_gid: node->stat.gid = attr.gid; break;
        case attr_mode: node->stat.mode = (node->stat.mode & S_IFMT) | (attr.mode & ~S_IFMT); break;
        default: break;
    }
    times_now(&node->stat, false);
    return 0;
}
static int tmpfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    int err = IS_ERR(name) ? PTR_ERR(name) : node_setattr(mount, name->node, -1, attr);
    unlock(&fs->lock);
    return err;
}
static int tmpfs_fsetattr(struct fd *fd, struct attr attr) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    lock(&fs->lock);
    int err = node_setattr(fd->mount, fd->tmpfs.name->node, fd->real_fd, attr);
    unlock(&fs->lock);
    return err;
}

static int node_utime(struct mount *mount, struct tmp_node *node, int host, const struct timespec times[2]) {
    if (S_ISREG(node->stat.mode)) {
        char file[32];
        host_name(file, node);
        int err = host >= 0 ? futimens(host, times) : utimensat(mount->root_fd, file + 1, times, AT_SYMLINK_NOFOLLOW);
        if (err < 0)
            return errno_map();
        memset(node->times, 0, sizeof(node->times));
        struct statbuf is;
        node_stat(mount, node, host, &is);
        for (int i = 0; i < 2; i++) {
            struct timespec kept = i == 0 ? (struct timespec) {is.atime, is.atime_nsec} : (struct timespec) {is.mtime, is.mtime_nsec};
            if (times[i].tv_nsec != UTIME_OMIT && times[i].tv_nsec != UTIME_NOW && kept.tv_sec == times[i].tv_sec)
                node->times[i].asked = times[i], node->times[i].kept = kept;
        }
    } else {
        struct timespec now, set[2] = {times[0], times[1]};
        clock_gettime(CLOCK_REALTIME, &now);
        for (int i = 0; i < 2; i++)
            if (set[i].tv_nsec == UTIME_NOW)
                set[i] = now;
        if (set[0].tv_nsec != UTIME_OMIT) {
            node->stat.atime = set[0].tv_sec;
            node->stat.atime_nsec = set[0].tv_nsec;
        }
        if (set[1].tv_nsec != UTIME_OMIT) {
            node->stat.mtime = set[1].tv_sec;
            node->stat.mtime_nsec = set[1].tv_nsec;
        }
    }
    times_now(&node->stat, false);
    return 0;
}
static int tmpfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    int err = IS_ERR(name) ? PTR_ERR(name) : node_utime(mount, name->node, -1, (struct timespec[2]) {atime, mtime});
    unlock(&fs->lock);
    return err;
}
static int tmpfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    lock(&fs->lock);
    int err = node_utime(fd->mount, fd->tmpfs.name->node, fd->real_fd, (struct timespec[2]) {atime, mtime});
    unlock(&fs->lock);
    return err;
}

static struct tmp_attribute **attribute_find(struct tmp_node *node, const char *text) {
    struct tmp_attribute **at = &node->attributes;
    while (*at != NULL && strcmp((*at)->name, text) != 0)
        at = &(*at)->next;
    return at;
}

static ssize_t tmpfs_getxattr(struct mount *mount, const char *path, const char *text, void *value, size_t size) {
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    ssize_t result = IS_ERR(name) ? PTR_ERR(name) : _ENODATA;
    struct tmp_attribute *attribute = IS_ERR(name) ? NULL : *attribute_find(name->node, text);
    if (attribute != NULL) {
        result = attribute->size > size ? _ERANGE : (ssize_t) attribute->size;
        if (result > 0)
            memcpy(value, attribute->value, attribute->size);
    }
    unlock(&fs->lock);
    return result;
}

static int tmpfs_setxattr(struct mount *mount, const char *path, const char *text, const void *value, size_t size) {
    struct tmp_attribute *made = NULL;
    if (value != NULL) {
        made = malloc(sizeof(*made) + strlen(text) + 1);
        char *copy = malloc(size > 0 ? size : 1);
        if (made == NULL || copy == NULL) {
            free(made);
            free(copy);
            return _ENOMEM;
        }
        memcpy(copy, value, size);
        *made = (struct tmp_attribute) {.size = size, .value = copy};
        strcpy(made->name, text);
    }
    struct tmp_fs *fs = tmp_fs(mount);
    lock(&fs->lock);
    struct tmp_name *name = lookup(fs, path, NULL, NULL);
    int err = IS_ERR(name) ? PTR_ERR(name) : 0;
    if (err == 0) {
        struct tmp_attribute **at = attribute_find(name->node, text), *old = *at;
        if (old != NULL) {
            *at = old->next;
            attribute_free(old);
        }
        if (made != NULL) {
            made->next = name->node->attributes;
            name->node->attributes = made;
        } else if (old == NULL) {
            err = _ENODATA;
        }
    } else if (made != NULL) {
        attribute_free(made);
    }
    unlock(&fs->lock);
    return err;
}

static int tmpfs_getpath(struct fd *fd, char *buf) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    char *p = buf + MAX_PATH - 1;
    *p = '\0';
    int err = 0;
    lock(&fs->lock);
    for (struct tmp_name *name = fd->tmpfs.name; name->folder != NULL; name = name->folder) {
        size_t len = strlen(name->text);
        if ((size_t) (p - buf) < len + 1) {
            err = _ENAMETOOLONG;
            break;
        }
        p -= len + 1;
        *p = '/';
        memcpy(p + 1, name->text, len);
    }
    unlock(&fs->lock);
    if (err == 0)
        memmove(buf, p, strlen(p) + 1);
    return err;
}

const struct fs_ops tmpfs = {
    .anybody = true,
    .name = "tmpfs", .magic = 0x01021994,
    .flags = FS_KEEPS_NAMES_,
    .mount = tmpfs_mount,
    .umount = tmpfs_umount,
    .statfs = tmpfs_statfs,
    .open = tmpfs_open,
    .close = tmpfs_close,
    .stat = tmpfs_stat,
    .fstat = tmpfs_fstat,
    .readlink = tmpfs_readlink,
    .link = tmpfs_link,
    .unlink = tmpfs_unlink,
    .rmdir = tmpfs_rmdir,
    .rename = tmpfs_rename,
    .symlink = tmpfs_symlink,
    .mknod = tmpfs_mknod,
    .mkdir = tmpfs_mkdir,
    .setattr = tmpfs_setattr,
    .fsetattr = tmpfs_fsetattr,
    .utime = tmpfs_utime,
    .futime = tmpfs_futime,
    .getxattr = tmpfs_getxattr,
    .setxattr = tmpfs_setxattr,
    .getpath = tmpfs_getpath,
    .flock = realfs_flock,
};

// ==== What is open: folders, and what has nothing to read ====

static ssize_t tmpfs_read(struct fd *fd, void *UNUSED(buf), size_t UNUSED(bufsize)) {
    return S_ISDIR(fd->type) ? _EISDIR : _EBADF;
}
static ssize_t tmpfs_write(struct fd *UNUSED(fd), const void *UNUSED(buf), size_t UNUSED(bufsize)) {
    return _EBADF;
}

// Where a listing is: a name without a file, in front of the next one. What is
// made and removed meanwhile does not matter to it.
static struct tmp_name *listing(struct fd *fd) {
    struct tmp_name *at = fd->tmpfs.at;
    if (at == NULL && (at = calloc(1, sizeof(*at))) != NULL) {
        at->refs = 1;
        list_add(&fd->tmpfs.name->node->inside, &at->others);
        fd->tmpfs.at = at;
    }
    return at;
}

static int tmpfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct tmp_name *folder = fd->tmpfs.name;
    if (!S_ISDIR(folder->node->stat.mode))
        return _ENOTDIR;
    struct tmp_fs *fs = tmp_fs(fd->mount);
    lock(&fs->lock);
    struct tmp_name *at = listing(fd), *next = NULL;
    int res = at == NULL ? _ENOMEM : 0;
    if (at != NULL && at->index < 2) {
        struct tmp_name *of = at->index == 1 && folder->folder != NULL ? folder->folder : folder;
        entry->inode = of->node->stat.inode;
        strcpy(entry->name, at->index == 0 ? "." : "..");
        at->index++;
        res = 1;
    } else if (at != NULL) {
        struct list *item = at->others.next;
        for (; item != &folder->node->inside; item = item->next) {
            next = list_entry(item, struct tmp_name, others);
            if (next->node != NULL)     // not another listing
                break;
            next = NULL;
        }
        if (next != NULL) {
            entry->inode = next->node->stat.inode;
            strcpy(entry->name, next->text);
            at->index = next->index + 1;
            list_remove(&at->others);
            list_add_after(&next->others, &at->others);
            res = 1;
        }
    }
    unlock(&fs->lock);
    return res;
}

static unsigned long tmpfs_telldir(struct fd *fd) {
    return fd->tmpfs.at != NULL ? fd->tmpfs.at->index : 0;
}

static void tmpfs_seekdir(struct fd *fd, unsigned long ptr) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    struct tmp_name *folder = fd->tmpfs.name, *name;
    free(fd->dir_pending);
    fd->dir_pending = NULL;
    lock(&fs->lock);
    struct tmp_name *at = listing(fd);
    if (at != NULL) {
        list_remove(&at->others);
        struct list *before = &folder->node->inside;    // at the end
        list_for_each_entry(&folder->node->inside, name, others) {
            if (name->node != NULL && name->index >= ptr) {
                before = &name->others;
                break;
            }
        }
        list_add_before(before, &at->others);
        at->index = ptr;
    }
    unlock(&fs->lock);
}

static off_t_ tmpfs_lseek(struct fd *fd, off_t_ off, int whence) {
    if (!S_ISDIR(fd->type))
        return _ESPIPE;
    if (whence == LSEEK_CUR)
        off += tmpfs_telldir(fd);
    if (whence == LSEEK_END || off < 0)
        return _EINVAL;
    tmpfs_seekdir(fd, off);
    return off;
}

static const struct fd_ops tmpfs_fdops = {
    .read = tmpfs_read,
    .write = tmpfs_write,
    .lseek = tmpfs_lseek,
    .readdir = tmpfs_readdir,
    .telldir = tmpfs_telldir,
    .seekdir = tmpfs_seekdir,
};

// ==== Files with size= ====

// How much of `size` bytes at `at` (-1: where the descriptor is) there is room
// for, and that is taken. What truncate() makes room for counts, too, but is
// not refused: as on Linux, where it takes none until it is written.
static ssize_t take_room(struct fd *fd, off_t at, size_t size, off_t *before) {
    struct tmp_fs *fs = tmp_fs(fd->mount);
    struct stat stat;
    if (fstat(fd->real_fd, &stat) < 0)
        return errno_map();
    *before = stat.st_size;
    int flags = fcntl(fd->real_fd, F_GETFL);
    if (flags >= 0 && flags & O_APPEND)
        at = stat.st_size;
    else if (at < 0 && (at = lseek(fd->real_fd, 0, SEEK_CUR)) < 0)
        return errno_map();
    off_t end = at + (off_t) size, room = fs->used < fs->limit ? fs->limit - fs->used : 0;
    if (end > stat.st_size && end - stat.st_size > room)
        end = stat.st_size + room;
    return size == 0 ? 0 : end > at ? end - at : _ENOSPC;
}
static ssize_t room_taken(struct fd *fd, ssize_t res, off_t before) {
    struct stat stat;
    if (fstat(fd->real_fd, &stat) == 0)
        tmp_fs(fd->mount)->used += stat.st_size - before;
    unlock(&tmp_fs(fd->mount)->grow_lock);
    return res;
}
static ssize_t limited_write(struct fd *fd, const void *buf, size_t size) {
    off_t before = 0;
    lock(&tmp_fs(fd->mount)->grow_lock);
    ssize_t res = take_room(fd, -1, size, &before);
    if (res < 0) {
        unlock(&tmp_fs(fd->mount)->grow_lock);
        return res;
    }
    return room_taken(fd, realfs_fdops.write(fd, buf, res), before);
}
static ssize_t limited_pwrite(struct fd *fd, const void *buf, size_t size, off_t off) {
    off_t before = 0;
    lock(&tmp_fs(fd->mount)->grow_lock);
    ssize_t res = take_room(fd, off, size, &before);
    if (res < 0) {
        unlock(&tmp_fs(fd->mount)->grow_lock);
        return res;
    }
    return room_taken(fd, realfs_fdops.pwrite(fd, buf, res, off), before);
}

static struct fd_ops tmpfs_limited_fdops;
static void make_limited_fdops(void) {
    tmpfs_limited_fdops = realfs_fdops;
    tmpfs_limited_fdops.write = limited_write;
    tmpfs_limited_fdops.pwrite = limited_pwrite;
}
