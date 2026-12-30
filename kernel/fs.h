#ifndef FS_H
#define FS_H

#include "misc.h"
#include "util/list.h"
#include "fs/stat.h"
#include "fs/dev.h"
#include "fs/fake-db.h"
#include "fs/fix_path.h"
#include "kernel/memory.h"
#include <dirent.h>
#include <sqlite3.h>

struct fs_info {
    atomic_uint refcount;
    mode_t_ umask;
    struct fd *pwd;
    struct fd *root;
    bool chrooted;   // root is not the one everything began with
    lock_t lock;
};
struct fs_info *fs_info_new(void);
struct fs_info *fs_info_copy(struct fs_info *fs);
void fs_info_release(struct fs_info *fs);

// The working directory, held: another thread may change it meanwhile.
struct fd *fs_pwd(struct fs_info *fs);
void fs_chdir(struct fs_info *fs, struct fd *pwd);
// The root as a path from the real one: "/", unless there was a chroot().
int fs_root_path(struct fs_info *fs, char *buf);

#define MAX_PATH 4096
#define MAX_NAME 256

struct attr {
    enum attr_type {
        attr_uid,
        attr_gid,
        attr_mode,
        attr_size,
    } type;
    union {
        uid_t_ uid;
        uid_t_ gid;
        mode_t_ mode;
        off_t_ size;
    };
};
#define make_attr(_type, thing) \
    ((struct attr) {.type = attr_##_type, ._type = thing})

#define AT_SYMLINK_NOFOLLOW_ 0x100
#define AT_SYMLINK_FOLLOW_ 0x400
#define AT_EMPTY_PATH_ 0x1000

struct fd *generic_open(const char *path, int flags, int mode);
struct fd *generic_openat(struct fd *at, const char *path, int flags, int mode);
int generic_getpath(struct fd *fd, char *buf);
int generic_linkat(struct fd *src_at, const char *src_raw, struct fd *dst_at, const char *dst_raw, bool follow_links);
int generic_unlinkat(struct fd *at, const char *path);
int generic_rmdirat(struct fd *at, const char *path);
int generic_renameat(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst);
int generic_renameat2(struct fd *src_at, const char *src, struct fd *dst_at, const char *dst, bool noreplace);
int generic_symlinkat(const char *target, struct fd *at, const char *link);
int generic_mknodat(struct fd *at, const char *path, mode_t_ mode, dev_t_ dev);
int generic_seek(struct fd *fd, off_t_ off, int whence, size_t size);
#define AC_R 4
#define AC_W 2
#define AC_X 1
#define AC_F 0
int generic_accessat(struct fd *dirfd, const char *path, int mode);
int generic_statat(struct fd *at, const char *path, struct statbuf *stat, bool follow_links);
int generic_setattrat(struct fd *at, const char *path, struct attr attr, bool follow_links);
int generic_utime(struct fd *at, const char *path, struct timespec atime, struct timespec mtime, bool follow_links);
// _EOPNOTSUPP: only by path on this filesystem
int generic_futime(struct fd *fd, struct timespec atime, struct timespec mtime);
ssize_t generic_readlinkat(struct fd *at, const char *path, char *buf, size_t bufsize);
int generic_mkdirat(struct fd *at, const char *path, mode_t_ mode);

int access_check(struct statbuf *stat, int check);
// Whether the caller's group is `gid`, or one of its groups.
bool in_group(uid_t_ gid);
// Whether the caller may set `attr` of such a file.
int attr_check(struct statbuf *stat, struct attr attr);
// The files of a host's folder have the owners they have there, whoever of the
// guest's made them: what may be done with them the host decides alone.
bool fs_checks_owners(struct mount *mount);

// A file system that is mounted, with what it keeps.
struct mount {
    unsigned user_ns;       // the number of the user namespace it was mounted in
    const char *point;      // where it was mounted first; where it is seen: struct vfsmount
    const char *source;
    const char *info;
    int flags;
    const struct fs_ops *fs;
    unsigned refcount;
    unsigned places;
    int id;                 // no other one has it, also later (fs/xattr.c)
    bool gone;              // of the places there is none anymore: it goes with the last reference

    int root_fd;
    // realfs: the host gave root_fd (realfs_mount_folder), and source is only a name.
    bool by_folder;
    union {
        void *data;
        struct fakefs_db fakefs;
    };
};

// A place where a file system is seen: in one mount namespace (struct mnt_ns),
// all of it or a part (mount --bind). File systems know nothing of it; a file
// that is open knows where it was opened (fd->place).
struct vfsmount {
    struct list mounts;     // in ns->mounts, the longest point first
    struct list all;
    struct mount *mount;
    struct mnt_ns *ns;      // NULL: taken away, but a file is open in it
    struct vfsmount *parent;    // what it is mounted on; NULL: the root of its namespace
    char *point;            // the path in the namespace, "" for its root
    size_t point_len;
    char *root;             // the path in the file system that is seen there, "" for all
    int flags;
    // It came from another user namespace: it stays where it is, and these of its
    // flags stay, too.
    bool locked;
    int locked_flags;
    int id;                 // for /proc/<pid>/mountinfo and fdinfo
    unsigned refcount;      // files open in it
    bool covered;           // something is mounted over it: its path leads there
    int copy_of;            // the id of the one it was copied from with its namespace
    // while the lock is held
    struct vfsmount *copy;
    char *moved;
};
extern lock_t mounts_lock;
struct mnt_ns;
struct mnt_ns *mounts_here(void);

// returns a reference, which must be released
struct mount *mount_find(char *path);
void mount_retain(struct mount *mount);
void mount_release(struct mount *mount);
void mount_release_locked(struct mount *mount);  // for who has mounts_lock
struct vfsmount *vfsmount_retain(struct vfsmount *place);
// Every place where a file system of that kind is, with mounts_lock.
void mounts_of(const struct fs_ops *fs, void (*each)(struct vfsmount *place, void *arg), void *arg);
void vfsmount_release(struct vfsmount *place);
bool vfsmount_readonly(struct vfsmount *place);
// Makes of a path in the file system the one the caller finds it by.
int vfsmount_getpath(struct vfsmount *place, char *path);
// Opens a path in the file system, for the kernel: nobody is asked whether it may.
struct fd *place_open(struct vfsmount *place, const char *path, int flags);

// In two steps: the first may take its time or look up paths, the second one
// is for who holds mounts_lock. It takes the mount over.
struct mount *mount_make(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags);
// The same, of a folder that is open already, which is the mount's if there is one.
struct mount *mount_make_of(const struct fs_ops *fs, int folder, const char *source, const char *point, const char *info, int flags);
int mount_add(struct mount *mount);
// must hold mounts_lock while calling these, or traversing mounts
int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags);
// What stat says is the device, for a file system that is on none. All of them
// ask here: with ranges of their own one reached the next after many mounts.
dev_t_ mount_new_dev(void);
int do_umount(const char *point);
// As umount2() and pivot_root(), for the caller
#define MNT_DETACH_ 2
int mount_take_away(const char *target, dword_t flags);
int mount_pivot(const char *new_root, const char *put_old);
int mount_bind(const char *source, const char *point, bool deep);    // MS_BIND; deep: MS_REC, too
// mount_add() for what is to stay, whoever is root in the namespace of the mounts; and
// what the host may undo (point NULL: all of them)
int mount_add_locked(struct mount *mount);
void mounts_unlock(const char *point);
void umount_all(void);  // everything stops

// The same root and working folder in a copy of their namespace.
void fs_info_follow(struct fs_info *fs, struct mnt_ns *ns);
// Both are the root of another namespace.
int fs_info_enter(struct fs_info *fs, struct mnt_ns *ns);
bool mount_param_flag(const char *info, const char *flag);

// open flags
#define O_ACCMODE_ 3
#define O_RDONLY_ 0
#define O_WRONLY_ (1 << 0)
#define O_RDWR_ (1 << 1)
#define O_CREAT_ (1 << 6)
#define O_EXCL_ (1 << 7)
#define O_NOCTTY_ (1 << 8)
#define O_TRUNC_ (1 << 9)
#define O_APPEND_ (1 << 10)
#define O_NONBLOCK_ (1 << 11)
#define O_ASYNC_ (1 << 13)
/* arm64 overrides the asm-generic values for the three flags below
 * (arch/arm64/include/uapi/asm/fcntl.h, for AArch32 compat). O_DIRECTORY_ used
 * to carry the x86 value 1<<16, which no aarch64 guest ever sets — so the
 * generic_openat() ENOTDIR check never fired — while 1<<16 is arm64's O_DIRECT,
 * making O_DIRECT opens look like O_DIRECTORY ones. */
#ifdef GUEST_ARM64
#define O_DIRECTORY_ (1 << 14)
#define O_NOFOLLOW_ (1 << 15)
#define O_DIRECT_ (1 << 16)
#define O_LARGEFILE_ (1 << 17)
#else
/* i386 keeps the asm-generic values; musl sets O_LARGEFILE (1<<15) on every
 * open, which the arm64 values would read as O_NOFOLLOW. */
#define O_DIRECT_ (1 << 14)
#define O_LARGEFILE_ (1 << 15)
#define O_DIRECTORY_ (1 << 16)
#define O_NOFOLLOW_ (1 << 17)
#endif
#define O_NOATIME_ (1 << 18)
#define O_CLOEXEC_ (1 << 19)
#define O_PATH_ (1 << 21)
// Of the kernel alone: to run the file, which takes the right to do that and
// not the one to read it.
#define O_EXEC_ (1 << 30)

// generic ioctls
#define FIONREAD_ 0x541b
#define FIONBIO_ 0x5421
#define FIONCLEX_ 0x5450
#define FIOCLEX_ 0x5451
#define FIOASYNC_ 0x5452

// Not Linux's: what a name in it is changes through this kernel only, so a path lookup may keep it for a moment (fs/path.c).
#define FS_KEEPS_NAMES_ (1 << 29)

// All operations are optional unless otherwise specified
struct fs_ops {
    const char *name;
    int magic;
    bool anybody;   // who is root only in a user namespace of its own may mount it
    int flags;

    int (*mount)(struct mount *mount);
    int (*umount)(struct mount *mount);
    int (*statfs)(struct mount *mount, struct statfsbuf *stat);

    struct fd *(*open)(struct mount *mount, const char *path, int flags, int mode); // required
    ssize_t (*readlink)(struct mount *mount, const char *path, char *buf, size_t bufsize);

    // These return _EPERM if not present
    int (*link)(struct mount *mount, const char *src, const char *dst);
    int (*unlink)(struct mount *mount, const char *path);
    int (*rmdir)(struct mount *mount, const char *path);
    int (*rename)(struct mount *mount, const char *src, const char *dst);
    int (*symlink)(struct mount *mount, const char *target, const char *link);
    int (*mknod)(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev);
    int (*mkdir)(struct mount *mount, const char *path, mode_t_ mode);

    // There's a close function in both the fs and fd to handle device files
    // where, for instance, there's a real_fd needed for getpath and also a tty
    // reference, and both need to be released when the fd is closed.
    // If they are the same function, it will only be called once.
    int (*close)(struct fd *fd);

    int (*stat)(struct mount *mount, const char *path, struct statbuf *stat); // required
    // Optional: stat of a directory a path only leads through, for the walk's
    // "is it a directory, may we search it". May answer from what is
    // remembered longer than stat would, since whatever the path ends at is
    // looked up properly afterwards. NULL: stat is used.
    int (*stat_walk)(struct mount *mount, const char *path, struct statbuf *stat);
    int (*fstat)(struct fd *fd, struct statbuf *stat); // required
    int (*setattr)(struct mount *mount, const char *path, struct attr attr);
    int (*fsetattr)(struct fd *fd, struct attr attr);
    int (*utime)(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime);
    int (*futime)(struct fd *fd, struct timespec atime, struct timespec mtime);
    // Returns the path of the file descriptor, null terminated, buf must be at least MAX_PATH+1
    int (*getpath)(struct fd *fd, char *buf); // required

    int (*flock)(struct fd *fd, int operation);

    // For a file system on top of this one (fs/overlay.h). Optional.
    // An extended attribute's size, with the value in `value`. _ENODATA: there is none; _ERANGE: `size` is too small.
    ssize_t (*getxattr)(struct mount *mount, const char *path, const char *name, void *value, size_t size);
    // NULL as `value` takes it away.
    int (*setxattr)(struct mount *mount, const char *path, const char *name, const void *value, size_t size);
    // What a thread changes between GROUP_BEGIN_ and GROUP_END_ is done as a whole or not at all, also after a sudden end;
    // GROUP_UNDO_ takes it back. Others wait meanwhile. An error of the first one: no group was begun; of the second one: it
    // was taken back.
    int (*group)(struct mount *mount, int step);
#define GROUP_BEGIN_ 0
#define GROUP_END_ 1
#define GROUP_UNDO_ 2

    // If present, called when all references to an inode_data for this
    // filesystem go away.
    void (*inode_orphaned)(struct mount *mount, ino_t inode);
};

struct mount *find_mount_and_trim_path(char *path);
struct mount *find_mount_and_place(char *path, struct vfsmount **place);    // two references
// For a change at path: `readonly` says that it is EROFS.
struct mount *find_mount_to_write(char *path, bool *readonly);
bool contains_mount_point(const char *path);

// adhoc fs
struct fd *adhoc_fd_create(const struct fd_ops *ops);
unsigned long adhoc_inode_next(void);   // fs/adhoc.c: a fresh inode number for a path-less descriptor
// this is for the "wtf is apple smoking" section
bool is_adhoc_fd(struct fd *fd);

// filesystems
extern const struct fs_ops procfs;
extern const struct fs_ops sysfs;
extern const struct fs_ops fakefs;
extern const struct fs_ops devptsfs;
extern const struct fs_ops tmpfs;
extern const struct fs_ops erofs;
extern const struct fs_ops dbfs;
extern const struct fs_ops overlay;
void fs_register(const struct fs_ops *fs);
// The one with that name, or NULL.
const struct fs_ops *fs_find(const char *name);

#endif
