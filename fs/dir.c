#include <sys/stat.h>
#include <string.h>

#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "fs/fd.h"

#define DENTS_DEBUG 0

static unsigned long fd_telldir(struct fd *fd) {
    unsigned long off = fd->offset;
    if (fd->ops->telldir)
        off = fd->ops->telldir(fd);
    return off;
}

static void fd_seekdir(struct fd *fd, unsigned long off) {
    fd->offset = off;
    if (fd->ops->seekdir)
        fd->ops->seekdir(fd, off);
}

struct linux_dirent_ {
    dword_t inode;
    dword_t offset;
    word_t reclen;
    char name[];
} __attribute__((packed));

struct linux_dirent64_ {
    qword_t inode;
    qword_t offset;
    word_t reclen;
    byte_t type;
    char name[];
} __attribute__((packed));

// Linux rounds d_reclen up to the word size (8 for getdents64, 4 for the
// 32-bit getdents) and zero-fills the padding, so the next record's header
// is aligned and never shorter than the fixed part of the struct. Readers
// that copy the fixed header out as a whole (rustix's Dir, used by
// procs/procfs) count on this: an unpadded 2-character name made a
// 22-byte record, the 24-byte header read ran past the end of the buffer,
// and the last entry of every getdents call was dropped.
#define DIRENT_ALIGN(len, a) (((len) + (a) - 1) & ~(size_t) ((a) - 1))

size_t fill_dirent_32(void *dirent_data, ino_t inode, off_t_ offset, const char *name, int type) {
    struct linux_dirent_ *dirent = dirent_data;
    dirent->inode = inode;
    dirent->offset = offset;
    size_t len = offsetof(struct linux_dirent_, name) + strlen(name) + 2; // name, null terminator, type
    dirent->reclen = DIRENT_ALIGN(len, 4);
    memset(dirent->name, 0, dirent->reclen - offsetof(struct linux_dirent_, name));
    strcpy(dirent->name, name);
    *((char *) dirent + dirent->reclen - 1) = type;
    return dirent->reclen;
}

size_t fill_dirent_64(void *dirent_data, ino_t inode, off_t_ offset, const char *name, int type) {
    struct linux_dirent64_ *dirent = dirent_data;
    dirent->inode = inode;
    dirent->offset = offset;
    size_t len = offsetof(struct linux_dirent64_, name) + strlen(name) + 1; // name, null terminator
    dirent->reclen = DIRENT_ALIGN(len, 8);
    dirent->type = type;
    memset(dirent->name, 0, dirent->reclen - offsetof(struct linux_dirent64_, name));
    strcpy(dirent->name, name);
    return dirent->reclen;
}

int_t sys_getdents_common(fd_t f, addr_t dirents, dword_t count,
        size_t (*fill_dirent)(void *, ino_t, off_t_, const char *, int)) {
    STRACE("getdents(%d, %#x, %#x)", f, dirents, count);
#if DENTS_DEBUG
    fprintf(stderr, "getdents: fd=%d dirents=%#x count=%d\n", f, dirents, count);
#endif
    FD_HELD fd = f_get_io_retained(f);
    if (fd == NULL) {
#if DENTS_DEBUG
        fprintf(stderr, "getdents: fd %d -> EBADF\n", f);
#endif
        return _EBADF;
    }
    if (!S_ISDIR(fd->type) || fd->ops->readdir == NULL) {
#if DENTS_DEBUG
        fprintf(stderr, "getdents: fd %d type=%#x readdir=%p -> ENOTDIR\n", f, fd->type,
                fd->ops ? (void *)fd->ops->readdir : NULL);
#endif
        return _ENOTDIR;
    }

    dword_t orig_count = count;

    long ptr = fd_telldir(fd);   // only for the no-memory fallback below
    int err;
    int printed = 0;
    while (true) {
        struct dir_entry entry;
        off_t_ offset;
        if (fd->dir_pending != NULL) {
            // left over from the last call: it did not fit
            entry = *fd->dir_pending;
            offset = fd->dir_pending_off;
            free(fd->dir_pending);
            fd->dir_pending = NULL;
        } else {
            entry.type = 0;
            err = fd->ops->readdir(fd, &entry);
            if (err < 0)
                return err;
            if (err == 0)
                break;
            offset = fd_telldir(fd);
        }

        size_t max_reclen = sizeof(struct linux_dirent64_) + strlen(entry.name) + 2 + 8; // name, NUL, type, alignment padding
        char dirent_data[max_reclen];
        ino_t inode = entry.inode;
        const char *name = entry.name;
        int type = entry.type;
        size_t reclen = fill_dirent(dirent_data, inode, offset, name, type);
        if (printed < 20) {
            STRACE(" {inode=%d, offset=%d, name=%s, type=%d, reclen=%d}",
                    inode, offset, name, type, reclen);
            printed++;
        }

        if (reclen > count) {
            // keep it for the next call instead of seeking the fs back
            // (fd_seekdir: a second telldir and a seekdir an entry)
            fd->dir_pending = malloc(sizeof(entry));
            if (fd->dir_pending != NULL) {
                *fd->dir_pending = entry;
                fd->dir_pending_off = offset;
            } else {
                fd_seekdir(fd, ptr);   // no memory: the old way, from the start of this call
            }
            break;
        }
#if DENTS_DEBUG
        fprintf(stderr, "getdents: returning entry: name='%s' inode=%lu off=%lu reclen=%zu at addr=%#llx\n",
                name, (unsigned long)inode, (unsigned long)offset, reclen, (unsigned long long)dirents);
#endif
        if (user_write(dirents, dirent_data, reclen))
            return _EFAULT;
        dirents += reclen;
        count -= reclen;
    }

#if DENTS_DEBUG
    fprintf(stderr, "getdents: returning %d bytes\n", orig_count - count);
#endif
    return orig_count - count;
}

int_t sys_getdents(fd_t f, addr_t dirents, uint_t count) {
    return sys_getdents_common(f, dirents, count, fill_dirent_32);
}

int_t sys_getdents64(fd_t f, addr_t dirents, uint_t count) {
    return sys_getdents_common(f, dirents, count, fill_dirent_64);
}
