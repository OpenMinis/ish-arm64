#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs/erofs.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/stat.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/memory.h"
#include "kernel/task.h"
#include "util/hostfd.h"

#define EROFS_MAGIC 0xe0f5e1e2
#define EROFS_SUPER 1024
#define EROFS_SLOT 32

enum { LAYOUT_PLAIN = 0, LAYOUT_INLINE = 2 };

static uint16_t le16(const uint8_t *p) { return (uint16_t) (p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t) le32(p + 4) << 32; }

int erofs_open(struct erofs *fs, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    return fd < 0 ? errno_map() : erofs_open_fd(fs, fd);
}

int erofs_open_fd(struct erofs *fs, int fd) {
    *fs = (struct erofs) {.fd = fd};
    struct stat st;
    int err = _EINVAL;
    if (fstat(fs->fd, &st) < 0) {
        err = errno_map();
        goto fail;
    }
    if (st.st_size < EROFS_SUPER + 128)
        goto fail;
    fs->size = st.st_size;
    void *map = mmap(NULL, fs->size, PROT_READ, MAP_PRIVATE, fs->fd, 0);
    if (map == MAP_FAILED) {
        err = errno_map();
        goto fail;
    }
    fs->map = map;
    const uint8_t *super = fs->map + EROFS_SUPER;
    fs->block_bits = super[12];
    fs->meta = (uint64_t) le32(super + 40) << fs->block_bits;
    fs->root = le16(super + 14);
    // Bit 0 of the incompatible features only allows padding in front of compressed data: nothing to know here.
    struct erofs_node root;
    if (le32(super) == EROFS_MAGIC && fs->block_bits >= 9 && fs->block_bits <= 16 && (le32(super + 80) & ~1u) == 0 &&
            erofs_stat(fs, fs->root, &root) == 0 && S_ISDIR(root.mode))
        return 0;
    munmap(map, fs->size);
fail:
    close(fs->fd);
    fs->fd = -1;
    return err;
}

void erofs_close(struct erofs *fs) {
    munmap((void *) fs->map, fs->size);
    close(fs->fd);
}

static bool inside(const struct erofs *fs, uint64_t offset, uint64_t size) { return offset <= fs->size && size <= fs->size - offset; }

int erofs_stat(const struct erofs *fs, uint64_t nid, struct erofs_node *node) {
    uint64_t at = fs->meta + nid * EROFS_SLOT;
    if (nid >= fs->size / EROFS_SLOT || !inside(fs, at, 64))
        return _EIO;
    const uint8_t *p = fs->map + at;
    unsigned format = le16(p), layout = format >> 1 & 7, attributes = le16(p + 2);
    bool extended = format & 1;
    *node = (struct erofs_node) {.mode = le16(p + 4)};
    uint32_t where = le32(p + 16);
    if (extended) {
        node->size = le64(p + 8);
        node->uid = le32(p + 24);
        node->gid = le32(p + 28);
        node->mtime = (int64_t) le64(p + 32);
        node->mtime_nsec = le32(p + 40);
        node->nlink = le32(p + 44);
    } else {
        node->nlink = le16(p + 6);
        node->size = le32(p + 8);
        node->uid = le16(p + 24);
        node->gid = le16(p + 26);
        node->mtime = (int64_t) le64(fs->map + EROFS_SUPER + 24);
        node->mtime_nsec = le32(fs->map + EROFS_SUPER + 32);
    }
    if (S_ISCHR(node->mode) || S_ISBLK(node->mode)) {
        node->rdev = where;
        node->size = 0;
        return 0;
    }
    if (!S_ISREG(node->mode) && !S_ISDIR(node->mode) && !S_ISLNK(node->mode))
        return 0;
    node->data = (uint64_t) where << fs->block_bits;
    uint64_t whole = node->size;
    if (layout == LAYOUT_INLINE) {
        node->tail_size = node->size & ((1u << fs->block_bits) - 1);
        node->tail = at + (extended ? 64 : 32) + (attributes ? 12 + (attributes - 1) * 4 : 0);
        whole -= node->tail_size;
        if (!inside(fs, node->tail, node->tail_size))
            return _EIO;
    } else if (layout != LAYOUT_PLAIN) {
        return _EIO;
    }
    return whole == 0 || inside(fs, node->data, whole) ? 0 : _EIO;
}

size_t erofs_read(const struct erofs *fs, const struct erofs_node *node, void *buf, size_t size, uint64_t offset) {
    if (offset >= node->size)
        return 0;
    if (size > node->size - offset)
        size = node->size - offset;
    uint64_t whole = node->size - node->tail_size;
    size_t first = offset < whole ? (size < whole - offset ? size : whole - offset) : 0;
    if (first > 0)
        memcpy(buf, fs->map + node->data + offset, first);
    if (size > first)
        memcpy((char *) buf + first, fs->map + node->tail + (offset + first - whole), size - first);
    return size;
}

// A block of a folder: `count` entries of 12 bytes, then their names.
struct block {
    const uint8_t *at;
    unsigned size, count;
};

static bool folder_block(const struct erofs *fs, const struct erofs_node *node, uint64_t number, struct block *block) {
    uint64_t offset = number << fs->block_bits;
    if (offset >= node->size)
        return false;
    uint64_t left = node->size - offset;
    block->size = left < (1u << fs->block_bits) ? (unsigned) left : 1u << fs->block_bits;
    block->at = fs->map + (offset < node->size - node->tail_size ? node->data + offset : node->tail);
    if (block->size < 12)
        return false;
    unsigned names = le16(block->at + 8);
    block->count = names / 12;
    return names >= 12 && names <= block->size;
}

static bool block_entry(const struct block *block, unsigned i, struct erofs_entry *entry) {
    const uint8_t *p = block->at + i * 12;
    unsigned start = le16(p + 8), end = i + 1 < block->count ? le16(p + 12 + 8) : block->size;
    if (start > end || end > block->size)
        return false;
    static const uint8_t types[] = {0, S_IFREG >> 12, S_IFDIR >> 12, S_IFCHR >> 12, S_IFBLK >> 12, S_IFIFO >> 12, S_IFSOCK >> 12, S_IFLNK >> 12};
    entry->nid = le64(p);
    entry->type = p[10] < sizeof(types) ? types[p[10]] : 0;
    entry->name = (const char *) block->at + start;
    // The last one may be followed by zeroes.
    entry->length = (unsigned) strnlen(entry->name, end - start);
    return true;
}

static int compare(const struct erofs_entry *entry, const char *name, size_t length) {
    int order = memcmp(entry->name, name, entry->length < length ? entry->length : length);
    return order != 0 ? order : entry->length < length ? -1 : entry->length > length;
}

uint64_t erofs_lookup(const struct erofs *fs, uint64_t folder, const char *name, size_t length) {
    struct erofs_node node;
    if (erofs_stat(fs, folder, &node) < 0 || !S_ISDIR(node.mode))
        return 0;
    // The last block whose first name is not behind this one.
    uint64_t low = 0, high = (node.size + (1u << fs->block_bits) - 1) >> fs->block_bits;
    struct block block;
    struct erofs_entry entry;
    while (high - low > 1) {
        uint64_t middle = low + (high - low) / 2;
        if (!folder_block(fs, &node, middle, &block) || !block_entry(&block, 0, &entry))
            return 0;
        if (compare(&entry, name, length) <= 0)
            low = middle;
        else
            high = middle;
    }
    if (!folder_block(fs, &node, low, &block))
        return 0;
    unsigned from = 0, to = block.count;
    while (from < to) {
        unsigned middle = from + (to - from) / 2;
        if (!block_entry(&block, middle, &entry))
            return 0;
        int order = compare(&entry, name, length);
        if (order == 0)
            return entry.nid;
        if (order < 0)
            from = middle + 1;
        else
            to = middle;
    }
    return 0;
}

void erofs_list(const struct erofs *fs, uint64_t folder, bool (*each)(void *context, const struct erofs_entry *entry), void *context) {
    struct erofs_node node;
    if (erofs_stat(fs, folder, &node) < 0 || !S_ISDIR(node.mode))
        return;
    struct block block;
    for (uint64_t number = 0; folder_block(fs, &node, number, &block); number++) {
        for (unsigned i = 0; i < block.count; i++) {
            struct erofs_entry entry;
            if (!block_entry(&block, i, &entry))
                return;
            if ((entry.length == 1 && entry.name[0] == '.') || (entry.length == 2 && memcmp(entry.name, "..", 2) == 0))
                continue;
            if (!each(context, &entry))
                return;
        }
    }
}

// ==== The file system ====

struct image {
    struct erofs fs;
    dev_t_ dev;
};

// fd->fs_data
struct open {
    uint64_t nid;
    struct erofs_node node;
    char path[];
};

static struct image *of(struct mount *mount) { return mount->data; }
static const struct fd_ops erofs_fdops;

static int find(struct mount *mount, const char *path, uint64_t *nid, struct erofs_node *node) {
    const struct erofs *fs = &of(mount)->fs;
    *nid = fs->root;
    int err = erofs_stat(fs, *nid, node);
    while (err == 0 && *path == '/') {
        const char *name = path + 1;
        size_t length = strcspn(name, "/");
        if (!S_ISDIR(node->mode))
            return _ENOTDIR;
        if (length > NAME_MAX)
            return _ENAMETOOLONG;
        if ((*nid = erofs_lookup(fs, *nid, name, length)) == 0)
            return _ENOENT;
        err = erofs_stat(fs, *nid, node);
        path = name + length;
    }
    return err;
}

static int image_mount(struct mount *mount) {
    struct image *image = malloc(sizeof(struct image));
    if (image == NULL)
        return _ENOMEM;
    struct fd *fd = current != NULL ? generic_open(mount->source, O_RDONLY_, 0) : ERR_PTR(_ENOENT);
    int err;
    if (!IS_ERR(fd)) {
        // Not each file of the guest's is one of the host's (tmpfs has them in memory).
        int copy = S_ISREG(fd->type) && fd->ops->mmap == realfs_mmap ? host_dup(fd->real_fd) : -1;
        err = copy < 0 ? _ENOTBLK : erofs_open_fd(&image->fs, copy);
        fd_close(fd);
    } else {
        err = erofs_open(&image->fs, mount->source);
    }
    if (err < 0) {
        free(image);
        return err;
    }
    image->dev = mount_new_dev();
    mount->flags |= MS_READONLY_;
    mount->data = image;
    return 0;
}

static int image_umount(struct mount *mount) {
    erofs_close(&of(mount)->fs);
    free(of(mount));
    return 0;
}

static int image_statfs(struct mount *mount, struct statfsbuf *stat) {
    const struct erofs *fs = &of(mount)->fs;
    stat->bsize = stat->frsize = 1 << fs->block_bits;
    stat->blocks = fs->size >> fs->block_bits;
    stat->namelen = NAME_MAX;
    return 0;
}

static void fill(struct mount *mount, uint64_t nid, const struct erofs_node *node, struct statbuf *stat) {
    *stat = (struct statbuf) {
        .dev = of(mount)->dev, .inode = nid, .mode = node->mode, .nlink = node->nlink, .uid = node->uid, .gid = node->gid, .rdev = node->rdev,
        .size = node->size, .blksize = 4096, .blocks = (node->size + 511) / 512,
        .atime = (dword_t) node->mtime, .atime_nsec = node->mtime_nsec, .mtime = (dword_t) node->mtime, .mtime_nsec = node->mtime_nsec,
        .ctime = (dword_t) node->mtime, .ctime_nsec = node->mtime_nsec,
    };
}

static int image_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    uint64_t nid;
    struct erofs_node node;
    int err = find(mount, path, &nid, &node);
    if (err == 0)
        fill(mount, nid, &node, stat);
    return err;
}

static int image_fstat(struct fd *fd, struct statbuf *stat) {
    struct open *open = fd->fs_data;
    fill(fd->mount, open->nid, &open->node, stat);
    return 0;
}

static ssize_t image_readlink(struct mount *mount, const char *path, char *buf, size_t size) {
    uint64_t nid;
    struct erofs_node node;
    int err = find(mount, path, &nid, &node);
    if (err < 0)
        return err;
    return S_ISLNK(node.mode) ? (ssize_t) erofs_read(&of(mount)->fs, &node, buf, size, 0) : _EINVAL;
}

static struct fd *image_open(struct mount *mount, const char *path, int flags, int UNUSED(mode)) {
    uint64_t nid;
    struct erofs_node node;
    int err = find(mount, path, &nid, &node);
    if (err == _ENOENT && flags & O_CREAT_)
        err = _EROFS;
    if (err == 0 && flags & O_CREAT_ && flags & O_EXCL_)
        err = _EEXIST;
    if (err == 0 && (S_ISREG(node.mode) || S_ISDIR(node.mode)) && flags & (O_WRONLY_ | O_RDWR_ | O_TRUNC_))
        err = _EROFS;
    if (err < 0)
        return ERR_PTR(err);
    struct open *open = malloc(sizeof(struct open) + strlen(path) + 1);
    struct fd *fd = open != NULL ? fd_create(&erofs_fdops) : NULL;
    if (fd == NULL) {
        free(open);
        return ERR_PTR(_ENOMEM);
    }
    *open = (struct open) {.nid = nid, .node = node};
    strcpy(open->path, path);
    fd->fs_data = open;
    return fd;
}

static int image_close(struct fd *fd) {
    int proxy = atomic_load(&fd->flock_proxy);
    if (proxy != 0)
        close(proxy - 1); // its flock goes with it
    free(fd->fs_data);
    return 0;
}

static int image_getpath(struct fd *fd, char *buf) {
    strcpy(buf, ((struct open *) fd->fs_data)->path);
    return 0;
}

static int image_flock(struct fd *fd, int operation) {
    return realfs_flock_as(fd, of(fd->mount)->dev, ((struct open *) fd->fs_data)->nid, operation);
}

static int no_link(struct mount *UNUSED(mount), const char *UNUSED(src), const char *UNUSED(dst)) { return _EROFS; }
static int no_unlink(struct mount *UNUSED(mount), const char *UNUSED(path)) { return _EROFS; }
static int no_mkdir(struct mount *UNUSED(mount), const char *UNUSED(path), mode_t_ UNUSED(mode)) { return _EROFS; }
static int no_mknod(struct mount *UNUSED(mount), const char *UNUSED(path), mode_t_ UNUSED(mode), dev_t_ UNUSED(dev)) { return _EROFS; }
static int no_setattr(struct mount *UNUSED(mount), const char *UNUSED(path), struct attr UNUSED(attr)) { return _EROFS; }
static int no_fsetattr(struct fd *UNUSED(fd), struct attr UNUSED(attr)) { return _EROFS; }
static int no_utime(struct mount *UNUSED(mount), const char *UNUSED(path), struct timespec UNUSED(atime), struct timespec UNUSED(mtime)) { return _EROFS; }

const struct fs_ops erofs = {
    .name = "erofs", .magic = EROFS_MAGIC,
    .mount = image_mount,
    .umount = image_umount,
    .statfs = image_statfs,

    .open = image_open,
    .readlink = image_readlink,
    .link = no_link,
    .unlink = no_unlink,
    .rmdir = no_unlink,
    .rename = no_link,
    .symlink = no_link,
    .mknod = no_mknod,
    .mkdir = no_mkdir,

    .close = image_close,
    .stat = image_stat,
    .fstat = image_fstat,
    .setattr = no_setattr,
    .fsetattr = no_fsetattr,
    .utime = no_utime,
    .getpath = image_getpath,
    .flock = image_flock,
};

static ssize_t image_pread(struct fd *fd, void *buf, size_t size, off_t at) {
    struct open *open = fd->fs_data;
    if (S_ISDIR(open->node.mode))
        return _EISDIR;
    return (ssize_t) erofs_read(&of(fd->mount)->fs, &open->node, buf, size, (uint64_t) at);
}

static ssize_t image_read(struct fd *fd, void *buf, size_t size) {
    lock(&fd->lock);
    ssize_t n = image_pread(fd, buf, size, (off_t) fd->offset);
    if (n > 0)
        fd->offset += (uint64_t) n;
    unlock(&fd->lock);
    return n;
}

static off_t_ image_lseek(struct fd *fd, off_t_ off, int whence) {
    if (whence == LSEEK_SET && off < 0)
        return _EINVAL;
    lock(&fd->lock);
    int err = generic_seek(fd, off, whence, ((struct open *) fd->fs_data)->node.size);
    off_t_ result = err < 0 ? err : (off_t_) fd->offset;
    unlock(&fd->lock);
    return result;
}

// fd->offset: the number of the block, and in the low bits that of the entry. "." and ".." are among them.
#define ENTRY_BITS 13

static int image_readdir(struct fd *fd, struct dir_entry *out) {
    const struct erofs *fs = &of(fd->mount)->fs;
    struct open *open = fd->fs_data;
    if (!S_ISDIR(open->node.mode))
        return _ENOTDIR;
    struct block block;
    while (folder_block(fs, &open->node, fd->offset >> ENTRY_BITS, &block)) {
        unsigned i = fd->offset & ((1 << ENTRY_BITS) - 1);
        struct erofs_entry entry;
        if (i >= block.count) {
            fd->offset = ((fd->offset >> ENTRY_BITS) + 1) << ENTRY_BITS;
            continue;
        }
        if (!block_entry(&block, i, &entry) || entry.length >= sizeof(out->name))
            return _EIO;
        out->inode = entry.nid;
        out->type = (byte_t) entry.type;
        memcpy(out->name, entry.name, entry.length);
        out->name[entry.length] = '\0';
        fd->offset++;
        return 1;
    }
    return 0;
}

static int image_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    const struct erofs *fs = &of(fd->mount)->fs;
    const struct erofs_node *node = &((struct open *) fd->fs_data)->node;
    if (!S_ISREG(node->mode))
        return _ENODEV;
    if (flags & MMAP_SHARED && prot & P_WRITE)
        return _EACCES;
    if (node->tail_size == 0)
        return realfs_map(fs->fd, (off_t) node->data, (off_t) node->size, mem, start, pages, offset, prot, flags);
    // Its end is elsewhere: a copy.
    size_t size = pages * PAGE_SIZE;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return _ENOMEM;
    erofs_read(fs, node, memory, size, (uint64_t) offset);
    return pt_map(mem, start, pages, memory, 0, prot);
}

static int image_poll(struct fd *UNUSED(fd)) { return POLLIN | POLLOUT; }

static ssize_t image_ioctl_size(int cmd) { return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1; }
static int image_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    uint64_t size = ((struct open *) fd->fs_data)->node.size;
    *(dword_t *) arg = size > fd->offset ? (dword_t) (size - fd->offset) : 0;
    return 0;
}

static const struct fd_ops erofs_fdops = {
    .read = image_read,
    .pread = image_pread,
    .lseek = image_lseek,
    .readdir = image_readdir,
    .mmap = image_mmap,
    .poll = image_poll,
    .ioctl_size = image_ioctl_size,
    .ioctl = image_ioctl,
};
