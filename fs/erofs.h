#ifndef FS_EROFS_H
#define FS_EROFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// EROFS: a read-only file system in one file, made by mkfs.erofs. Written from the description of the format; only what is not
// compressed, so that a file is one run of the image and can be mapped from it.
//
// Mounting (`mount -t erofs`): the source is a file of the guest's, or if there is none with
// that name, the image's path on the host, as with "real".
struct fs_ops;
extern const struct fs_ops erofs;

// The reader by itself. An inode is known by its nid. Nothing here takes a lock: an image never changes.

struct erofs {
    int fd;
    const uint8_t *map;
    size_t size;
    unsigned block_bits;
    uint64_t meta;      // where the inodes begin
    uint64_t root;      // nid
};

struct erofs_node {
    uint16_t mode;
    uint32_t uid, gid, nlink, rdev;
    int64_t mtime;
    uint32_t mtime_nsec;
    uint64_t size;
    // Where the content is. A file may end with a piece kept behind its inode: then `tail_size` bytes are at `tail`.
    uint64_t data;
    uint64_t tail;
    uint32_t tail_size;
};

struct erofs_entry {
    uint64_t nid;
    unsigned type;      // S_IFMT >> 12, or 0: it does not say
    const char *name;   // `length` bytes, no NUL
    unsigned length;
};

// 0, or a negative errno: _EINVAL when it is no image this can read.
int erofs_open(struct erofs *fs, const char *path);
// The same with a descriptor of the host's, which it takes over.
int erofs_open_fd(struct erofs *fs, int fd);
void erofs_close(struct erofs *fs);

int erofs_stat(const struct erofs *fs, uint64_t nid, struct erofs_node *node);
// At most `size` bytes from `offset` on; how many there were.
size_t erofs_read(const struct erofs *fs, const struct erofs_node *node, void *buf, size_t size, uint64_t offset);
// The nid behind a name in a folder; 0 when there is none.
uint64_t erofs_lookup(const struct erofs *fs, uint64_t folder, const char *name, size_t length);
// Calls `each` for every name in a folder but "." and "..", in order, until it says false.
void erofs_list(const struct erofs *fs, uint64_t folder, bool (*each)(void *context, const struct erofs_entry *entry), void *context);

#endif
