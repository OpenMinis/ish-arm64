#ifndef FS_NOTIFY_H
#define FS_NOTIFY_H
// inotify events, raised by the guest's own file operations (kernel/inotify.c).
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "misc.h"

#define IN_MODIFY_ 0x2
#define IN_ATTRIB_ 0x4
#define IN_CLOSE_WRITE_ 0x8
#define IN_CLOSE_NOWRITE_ 0x10
#define IN_OPEN_ 0x20
#define IN_MOVED_FROM_ 0x40
#define IN_MOVED_TO_ 0x80
#define IN_CREATE_ 0x100
#define IN_DELETE_ 0x200
#define IN_DELETE_SELF_ 0x400
#define IN_MOVE_SELF_ 0x800
#define IN_ISDIR_ 0x40000000

struct fd;

// Number of watches in the whole system. Every hook tests it first, so file
// operations cost one relaxed load while nothing is being watched.
extern atomic_uint inotify_watch_count;
static inline bool inotify_active(void) {
    return atomic_load_explicit(&inotify_watch_count, memory_order_relaxed) != 0;
}

// `path` is absolute and normalized. Reported to a watch on the path itself
// and, with the last component as the name, to a watch on its directory.
void inotify_path_event(const char *path, uint32_t mask);
// The same for a path of that mount namespace.
void inotify_path_event_in(unsigned ns, const char *path, uint32_t mask);
// An open file: its path is looked up.
void inotify_fd_event(struct fd *fd, uint32_t mask);
void inotify_removed(const char *path, bool is_dir, bool last_link);
void inotify_renamed(const char *src, const char *dst, bool is_dir);

static inline void inotify_note_write(struct fd *fd, ssize_t res) {
    if (res > 0 && inotify_active())
        inotify_fd_event(fd, IN_MODIFY_);
}
#endif
