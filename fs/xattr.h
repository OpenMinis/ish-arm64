#ifndef FS_XATTR_H
#define FS_XATTR_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include "misc.h"

// Extended attributes, kept by the kernel for every filesystem.
//
// None of iSH's filesystems stored extended attributes, and every xattr
// syscall answered EOPNOTSUPP. Programs that clear or check a file's POSIX
// ACL before writing a secret (asc's web session cache, which removes
// system.posix_acl_access and then requires getxattr to say ENODATA) failed
// closed on that answer. The kernel now keeps the attributes itself, by
// (mount, inode), so user.*, trusted.*, security.* and the two POSIX ACL
// names behave as on a Linux filesystem with xattr support.
//
// The attributes live in memory: they last as long as the iSH kernel runs
// (the same lifetime as tmpfs contents), not across restarts. An inode's
// attributes go when its last link is removed, so a reused inode number does
// not inherit them.

#define XATTR_NAME_MAX_ 255
#define XATTR_SIZE_MAX_ 65536
#define XATTR_LIST_MAX_ 65536
#define XATTR_CREATE_ 0x1
#define XATTR_REPLACE_ 0x2

struct mount;

// Store operations. `mount` and `inode` name the file; the caller has checked
// the name and the permissions.
int xattr_store_set(struct mount *mount, qword_t inode, const char *name,
        const void *value, size_t size, int flags);
// Returns the value's size; with size 0 only measures; _ERANGE if `size` is
// too small, _ENODATA if the attribute is not set.
ssize_t xattr_store_get(struct mount *mount, qword_t inode, const char *name,
        void *value, size_t size);
// Lists the names `visible` accepts, each NUL terminated; with size 0 only
// measures.
ssize_t xattr_store_list(struct mount *mount, qword_t inode, char *list, size_t size,
        bool (*visible)(const char *name));
int xattr_store_remove(struct mount *mount, qword_t inode, const char *name);
// Drops every attribute of the inode (its last link went away).
void xattr_store_forget(struct mount *mount, qword_t inode);
// True when any attribute is set anywhere: unlink and rename look up the
// victim's inode only then, so the common case costs nothing.
bool xattr_store_in_use(void);

#endif
