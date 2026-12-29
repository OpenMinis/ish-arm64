#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/proc.h"
#include "fs/path.h"

__thread struct pid_ns *proc_ns;
dword_t proc_nr(dword_t id) {
    return pid_nr_in(proc_ns, id);
}

// Set for the time of a call. (One can lead to another /proc: a link's target.)
static struct pid_ns *proc_enter(struct mount *mount) {
    struct pid_ns *before = proc_ns;
    proc_ns = mount->fs == &procfs ? mount->data : NULL;
    return before;
}
static void proc_leave(struct pid_ns **before) {
    proc_ns = *before;
}
#define PROC_IN(mount) __attribute__((cleanup(proc_leave))) struct pid_ns *before_ = proc_enter(mount)

static int proc_mount(struct mount *mount) {
    struct pid_ns *ns = current != NULL ? current->pid_ns : NULL;
    if (ns != NULL)
        ns_retain(&ns->ns);
    mount->data = ns;
    return 0;
}
static int proc_umount(struct mount *mount) {
    if (mount->data != NULL)
        ns_release(&((struct pid_ns *) mount->data)->ns);
    return 0;
}

// The same for both filesystems made of entries: /proc and /sys.
static int proc_look_check(struct proc_entry *entry) {
    if (!entry->meta->inside)
        return 0;
    lock(&pids_lock);
    struct task *task = pid_get_task(entry->pid);
    bool may = task == NULL || may_look_into(task);
    unlock(&pids_lock);
    return may ? 0 : _EACCES;
}

static int proc_lookup(struct mount *mount, const char *path, struct proc_entry *entry) {
    entry->meta = mount->fs == &sysfs ? &sys_root : &proc_root;
    char component[MAX_NAME + 1];
    int err = 0;
    while (path_next_component(&path, component, &err)) {
        if (!S_ISDIR(proc_entry_mode(entry))) {
            err = _ENOTDIR;
            break;
        }
        err = proc_look_check(entry);
        if (err < 0)
            break;

        unsigned long index = 0;
        struct proc_entry next_entry = {0};
        char entry_name[MAX_NAME];
        bool named = entry->meta->lookup != NULL && entry->meta->lookup(component, &next_entry);
        while (named || proc_dir_read(entry, &index, &next_entry)) {
            // tack on some dynamically generated attributes
            if (next_entry.meta->parent == NULL)
                next_entry.meta->parent = entry->meta;
            else
                // this asserts that an entry has a unique parent
                assert(next_entry.meta->parent == entry->meta);

            proc_entry_getname(&next_entry, entry_name);
            if (named || strcmp(entry_name, component) == 0)
                goto found;
            proc_entry_cleanup(&next_entry);
        }
        err = _ENOENT;
        break;
found:
        proc_entry_cleanup(entry);
        *entry = next_entry;
    }
    if (err < 0)
        proc_entry_cleanup(entry);
    return err;
}

extern const struct fd_ops procfs_fdops;

static struct fd *proc_open(struct mount *mount, const char *path, int flags, int UNUSED(mode)) {
    PROC_IN(mount);
    struct proc_entry entry = {0};
    int err = proc_lookup(mount, path, &entry);
    if (err >= 0 && !(flags & O_PATH_) && (err = proc_look_check(&entry)) < 0)
        proc_entry_cleanup(&entry);
    if (err < 0)
        return ERR_PTR(err);
    struct fd *fd = fd_create(&procfs_fdops);
    fd->proc.entry = entry;
    fd->proc.opener = current != NULL ? current->euid : 0;
    fd->proc.data.data = NULL;
    return fd;
}

static int proc_getpath(struct fd *fd, char *buf) {
    PROC_IN(fd->mount);
    char *p = buf + MAX_PATH - 1;
    size_t n = 0;
    p[0] = '\0';
    struct proc_entry entry = fd->proc.entry;
    while (entry.meta->parent != NULL) {   // up to the root
        char component[MAX_NAME];
        proc_entry_getname(&entry, component);
        size_t component_len = strlen(component) + 1; // plus one for the slash
        p -= component_len;
        n += component_len;
        *p = '/';
        memcpy(p + 1, component, component_len - 1);
        entry.meta = entry.meta->parent;
    }
    memmove(buf, p, n + 1); // plus one for the null
    return 0;
}

static int proc_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    PROC_IN(mount);
    struct proc_entry entry = {0};
    int err = proc_lookup(mount, path, &entry);
    if (err < 0)
        return err;
    int ret = proc_entry_stat(&entry, stat);
    proc_entry_cleanup(&entry);
    return ret;
}

static int proc_fstat(struct fd *fd, struct statbuf *stat) {
    PROC_IN(fd->mount);
    return proc_entry_stat(&fd->proc.entry, stat);
}

static int proc_refresh_data(struct fd *fd) {
    mode_t_ mode = proc_entry_mode(&fd->proc.entry);
    if (S_ISDIR(mode))
        return _EISDIR;
    assert(S_ISREG(mode));

    if (fd->proc.data.data == NULL) {
        fd->proc.data.capacity = 4096;
        fd->proc.data.data = malloc(fd->proc.data.capacity); // default size
    }
    // Not every regular proc entry has a show(): entries that serve their
    // content through pread/pwrite (e.g. /proc/<pid>/mem) leave it NULL, and
    // proc_entry_mode() defaults a typeless entry to S_IFREG, so the S_ISDIR
    // check above lets them through. Calling the NULL pointer jumped to
    // address 0 and the kernel killed us with CODESIGNING/Invalid Page.
    if (fd->proc.entry.meta->show == NULL)
        return _EINVAL;

    fd->proc.data.size = 0;
    struct proc_entry *entry = &fd->proc.entry;
    int err = entry->meta->show(entry, &fd->proc.data);
    if (err < 0)
        return err;
    return 0;
}

static off_t_ proc_seek(struct fd *fd, off_t_ off, int whence) {
    PROC_IN(fd->mount);
    // pread-backed entries have no snapshot to size, and their offset is an
    // address rather than a position in a buffer — /proc/<pid>/mem is read by
    // seeking to the guest address and reading. Seek them without an end
    // bound instead of refreshing (which would have no show() to call).
    // LSEEK_END is meaningless for an address space, so it stays refused.
    if (fd->proc.entry.meta->pread != NULL) {
        if (whence == LSEEK_END)
            return _EINVAL;
        // generic_seek checks for a negative result on the CUR and END paths
        // but not on LSEEK_SET, which stores the offset verbatim. Since
        // fd->offset is unsigned, a negative would wrap to a huge value and
        // then be truncated into a guest address by the pread handler, so
        // reject it up front. Returning before generic_seek also leaves
        // fd->offset untouched — a failed seek must not move the file.
        // (Linux returns EINVAL for a negative resulting position too.)
        if (whence == LSEEK_SET && off < 0)
            return _EINVAL;
        int err = generic_seek(fd, off, whence, 0);
        if (err < 0)
            return err;
        return fd->offset;
    }

    int err = proc_refresh_data(fd);
    if (err < 0)
        return err;

    err = generic_seek(fd, off, whence, fd->proc.data.size);
    if (err < 0)
        return err;

    return fd->offset;
}

static ssize_t proc_pread(struct fd *fd, void *buf, size_t bufsize, off_t off) {
    PROC_IN(fd->mount);
    if (fd->proc.entry.meta->pread) {
        struct proc_data data = {buf, bufsize, bufsize};
        return fd->proc.entry.meta->pread(&fd->proc.entry, &data, off);
    }
    
    int err = proc_refresh_data(fd);
    if (err < 0)
        return err;

    const char *data = fd->proc.data.data;
    assert(data != NULL);

    size_t remaining = fd->proc.data.size - off;
    if ((size_t) off > fd->proc.data.size)
        remaining = 0;
    size_t n = bufsize;
    if (n > remaining)
        n = remaining;

    memcpy(buf, data + off, n);
    return n;
}

static void proc_buf_write(struct proc_data *buf, const void *data, size_t size, size_t off) {
    assert(off <= buf->size);
    size_t tidemark = off + size;
    if (tidemark > buf->capacity) {
        size_t new_capacity = buf->capacity + 1;
        while (tidemark > new_capacity)
            new_capacity *= 2;
        char *new_data = realloc(buf->data, new_capacity);
        if (new_data == NULL) {
            // just give up, error reporting is a pain
            return;
        }
        buf->data = new_data;
        buf->capacity = new_capacity;
    }
    assert(tidemark <= buf->capacity);
    memcpy(buf->data + off, data, size);
    if (tidemark > buf->size) {
        buf->size = tidemark;
    }
}

static ssize_t proc_pwrite(struct fd *fd, const void *buf, size_t bufsize, off_t off) {
    PROC_IN(fd->mount);
    mode_t_ mode = proc_entry_mode(&fd->proc.entry);
    if (S_ISDIR(mode))
        return _EISDIR;
    assert(S_ISREG(mode));
    
    if (fd->proc.entry.meta->by_opener && fd->proc.opener != current->euid)
        return _EPERM;
    if (fd->proc.entry.meta->pwrite) {
        struct proc_data data = {(char *) buf, bufsize, bufsize};
        return fd->proc.entry.meta->pwrite(&fd->proc.entry, &data, off);
    }
    
    if (!fd->proc.entry.meta->update) {
        return _EPERM;
    }
    
    struct proc_data data = {(char *)buf, bufsize, bufsize};
    fd->proc.entry.meta->update(&fd->proc.entry, &data);
    
    return bufsize;
}

static int proc_readdir(struct fd *fd, struct dir_entry *entry) {
    PROC_IN(fd->mount);
    // "." and ".." first, as Linux lists them in /proc and /sys too. procps'
    // sysctl -a skips the first two entries of every directory for them, so
    // without these it dropped fs and kernel at the top and the first two
    // keys of every subtree (11 of 103 keys came out, all vm.*).
    if (fd->offset < 2) {
        struct proc_entry *dir = &fd->proc.entry;
        strcpy(entry->name, fd->offset == 0 ? "." : "..");
        if (fd->offset == 1 && dir->meta->parent != NULL) {
            struct proc_entry parent = {.meta = dir->meta->parent, .pid = dir->pid, .fd = dir->fd};
            entry->inode = proc_entry_inode(&parent);
        } else {
            entry->inode = proc_entry_inode(dir);
        }
        fd->offset++;
        return 1;
    }
    unsigned long index = fd->offset - 2;
    struct proc_entry proc_entry = {0};
    bool any_left = proc_dir_read(&fd->proc.entry, &index, &proc_entry);
    fd->offset = index + 2;
    if (!any_left)
        return 0;
    proc_entry_getname(&proc_entry, entry->name);
    entry->inode = proc_entry_inode(&proc_entry);
    proc_entry_cleanup(&proc_entry);
    return 1;
}

static int proc_close(struct fd *fd) {
    if (fd->proc.data.data != NULL)
        free(fd->proc.data.data);
    proc_entry_cleanup(&fd->proc.entry);
    return 0;
}

const struct fd_ops procfs_fdops = {
    .pread = proc_pread,
    .pwrite = proc_pwrite,
    .lseek = proc_seek,
    .readdir = proc_readdir,
    .close = proc_close,
};

static ssize_t proc_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    PROC_IN(mount);
    struct proc_entry entry = {0};
    int err = proc_lookup(mount, path, &entry);
    if (err < 0)
        return err;
    if (!S_ISLNK(proc_entry_mode(&entry))) {
        proc_entry_cleanup(&entry);
        return _EINVAL;
    }

    char target[MAX_PATH + 1];
    err = proc_look_check(&entry);
    if (err >= 0)
        err = entry.meta->readlink(&entry, target);
    proc_entry_cleanup(&entry);
    if (err < 0)
        return err;
    if (bufsize > strlen(target))
        bufsize = strlen(target);
    memcpy(buf, target, bufsize);
    return bufsize;
}

static int proc_unlink(struct mount *mount, const char *path) {
    PROC_IN(mount);
    struct proc_entry entry = {0};
    int err = proc_lookup(mount, path, &entry);
    if (err < 0)
        return err;
    err = _EPERM;
    if (entry.meta->unlink)
        err = entry.meta->unlink(&entry);
    proc_entry_cleanup(&entry);
    return err;
}

void proc_buf_append(struct proc_data *buf, const void *data, size_t size) {
    proc_buf_write(buf, data, size, buf->size);
}

void proc_printf(struct proc_data *buf, const char *format, ...) {
    char data[4096];
    va_list args, again;
    va_start(args, format);
    va_copy(again, args);
    int size = vsnprintf(data, sizeof(data), format, args);
    va_end(args);
    // vsnprintf returns the length the whole text needs: longer ones (e.g.
    // /proc/ish/jit with many images) are formatted again on the heap instead
    // of appending past the end of data
    if (size >= (int) sizeof(data)) {
        char *big = malloc((size_t) size + 1);
        if (big) {
            vsnprintf(big, (size_t) size + 1, format, again);
            proc_buf_append(buf, big, (size_t) size);
            free(big);
        } else {
            proc_buf_append(buf, data, sizeof(data) - 1);
        }
    } else if (size > 0) {
        proc_buf_append(buf, data, (size_t) size);
    }
    va_end(again);
}

const struct fs_ops procfs = {
    .anybody = true,
    .name = "proc", .magic = 0x9fa0,
    .mount = proc_mount,
    .umount = proc_umount,
    .open = proc_open,
    .getpath = proc_getpath,
    .stat = proc_stat,
    .fstat = proc_fstat,
    .readlink = proc_readlink,
    .unlink = proc_unlink,
};

const struct fs_ops sysfs = {
    .anybody = true,
    .name = "sysfs", .magic = 0x62656572,
    .open = proc_open,
    .getpath = proc_getpath,
    .stat = proc_stat,
    .fstat = proc_fstat,
    .readlink = proc_readlink,
    .unlink = proc_unlink,
};
