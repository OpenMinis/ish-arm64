#ifndef FS_DBFS_H
#define FS_DBFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct mount;
struct fs_ops;

// A file system in a folder of the host's (`mount -t dbfs`, the source is the folder's path on the host, as with "real"):
//
//   fs.db    names, attributes, links, and the content of small files
//   data/N   the content of file N, once it is larger than DBFS_SMALL
//
// "fakefs" keeps a file of the host's for each of the guest's, under the guest's name. Here the host's file system is never
// asked for a guest's name, a link, an owner or a mode, and never has an open file renamed. So it works the same on every
// host, a name may be any bytes, and what a program does to many small files is a few writes to one file.
//
// - Small files are in memory while they are open: written back when the last one closes them, on fsync, and every few
//   seconds.
// - A file that is cut while a program has it mapped is cut for the guests at once; on a Windows host the file there is cut
//   when it is not mapped any more, and until then a program finds zeros behind the end, not SIGBUS.
// - With "none" as the source everything is in memory.

#define DBFS_SMALL (64 << 10)

extern const struct fs_ops dbfs;

// ---- For the host ----

// Writes back what is only in memory.
void dbfs_sync(struct mount *mount);
// Makes a file (and the folders above it) also where the guest may not write; NULL as `data` takes the path away.
int dbfs_put(struct mount *mount, const char *path, const void *data, size_t size, unsigned mode);
// The files in such a folder, in no order: calls `each` with their paths until it says false. It must not be mounted.
// 0, or a negative errno.
int dbfs_list(const char *folder, bool (*each)(void *context, const char *path, uint32_t mode, uint32_t rdev), void *context);

#endif
