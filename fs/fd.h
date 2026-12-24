#ifndef FD_H
#define FD_H
#include <dirent.h>
#include "kernel/memory.h"
#include "util/list.h"
#include "util/sync.h"
#include "util/bits.h"
#include "fs/stat.h"
#include "fs/proc.h"
#include "fs/sockrestart.h"

// FIXME almost everything that uses the structs in this file does so without any kind of sane locking

struct fd {
    atomic_uint refcount;
    unsigned flags;
    mode_t_ type; // just the S_IFMT part, it can't change
    const struct fd_ops *ops;
    struct list poll_fds;
    lock_t poll_lock;
    struct fd *wake_next; // poll_wakeup_later()'s queue
    int wake_events;      // not 0: in that queue
    unsigned long offset;
    // Links this fd into the global pidfd registry (pidfd_open only).
    struct list pidfd_links;

    // fd data
    union {
        // pidfd (pidfd_open): references a process by pid
        struct {
            pid_t_ pid;
            // Set true by pidfd_notify_exit when `pid` becomes a zombie. Read
            // lock-free by pidfd_poll so polling never takes pids_lock (which
            // would create a poll->lock <-> pids_lock ABBA against the exit
            // path that wakes pidfd pollers while holding pids_lock).
            _Atomic bool exited;
        } pidfd;
        // tty
        struct {
            struct tty *tty;
            // links together fds pointing to the same tty
            // locked by the tty
            struct list tty_other_fds;
        };
        struct {
            struct poll *poll;
        } epollfd;
        struct {
            uint64_t val;
            bool semaphore; // EFD_SEMAPHORE: a read takes 1, not the whole count
        } eventfd;
        struct {
            struct timer *timer;
            uint64_t expirations;
        } timerfd;
        struct {
            uint64_t mask; // sigset_t_
            struct list links;
        } signalfd;
        struct {
            int domain;
            int type;
            int protocol;

            // These are only used as strong references, to keep the inode
            // alive while there is a listener.
            struct inode_data *unix_name_inode;
            struct unix_abstract *unix_name_abstract;
            uint8_t unix_name_len;
            char unix_name[108];
            struct fd *unix_peer; // locked by peer_lock, for simplicity
            // A connect() not yet picked up by accept(): its token, sent to
            // the listener, and its link on the pending list (peer_lock).
            uint64_t unix_connect_token;
            struct list unix_pending;
            // AF_NETLINK stub: the write end of the backing socketpair
            // (-1 for every non-netlink socket), the groups bind() asked
            // for, and whether a dump whose replies did not all fit the
            // queue is still owed its NLMSG_DONE, and the receive timeout.
            // See fs/sock.c.
            int netlink_peer_fd;
            uint32_t netlink_groups;
            uint32_t netlink_owe_seq;
            bool netlink_owe_done;
            long netlink_rcvtimeo_ms; // SO_RCVTIMEO; 0 = wait
            // A TCP connection fs/xnet.c forwards through the app's entry,
            // NULL for every other socket. See fs/xnet.h.
            struct xnet_conn *xnet;
            // A datagram socket that sent through the entry's UDP relay (or
            // connect()ed to a destination that does), NULL otherwise.
            struct xnet_udp *xudp;
            cond_t unix_got_peer;
            // Queue of struct scm for sending file descriptors
            // locked by fd->lock
            struct list unix_scm;
            struct ucred_ {
                pid_t_ pid;
                uid_t_ uid;
                uid_t_ gid;
            } unix_cred;
            bool unix_passcred; // SO_PASSCRED
        } socket;

        // See app/Pasteboard.m
        struct {
            // UIPasteboard.changeCount
            uint64_t generation;
            // Buffer for written data
            void* buffer;
            // its capacity
            size_t buffer_cap;
            // length of actual data stored in the buffer
            size_t buffer_len;
        } clipboard;

        // can fit anything in here
        void *data;
    };
    // fs data
    union {
        struct {
            struct proc_entry entry;
            unsigned dir_index;
            struct proc_data data;
        } proc;
        struct {
            int num;
        } devpts;
        struct {
            struct tmp_dirent *dirent;
            struct tmp_dirent *dir_pos;
        } tmpfs;
        void *fs_data;
    };

    // fs/inode data
    struct mount *mount;
    int real_fd; // seeks on this fd require the lock TODO think about making a special lock just for that
    // [T-ish-flock-proxy] host fd + 1 of this open file's flock proxy (see
    // realfs_flock), 0 if it never took a flock
    _Atomic int flock_proxy;
    DIR *dir;
    struct inode_data *inode;
    ino_t fake_inode;
    // [T-ish-hook-fd-meta] fakefs opened this fd through the path-translate
    // hook: fake_inode is then the HOST inode number, which means nothing in
    // meta.db and must never be looked up there.
    bool fake_via_hook;
    // [T-ish-bind-host-mode] fakefs opened this fd under a static bind mount
    // (a user-mounted host folder): fstat and fchmod then follow the bind
    // mount mode rule (see bind_mount_report_mode in fake.c).
    bool fake_via_bind;
    // [T-ish-exec-fewer-meta-txns] fakefs_open reads the stat row inside the
    // transaction it already holds for the path lookup and parks it here; the
    // first fstat after open (generic_openat's own) consumes it instead of
    // opening a second meta.db transaction. One-shot, so any later fstat sees
    // chmod/chown done by other tasks. Cleared by generic_openat regardless.
    struct { uint32_t mode, uid, gid, rdev; bool valid; } fake_open_stat;
    // The stat generic_openat obtained at open time. exec used to fstat the
    // fd again right after open, which on fakefs is a third meta.db
    // transaction per exec for a value it already had.
    struct statbuf open_stat;
    struct statbuf stat; // for adhoc fs
    struct fd_sockrestart sockrestart; // argh

    // these are used for a variety of things related to the fd
    lock_t lock;
    cond_t cond;
};

typedef sdword_t fd_t;
#define AT_FDCWD_ -100

struct fd *fd_create(const struct fd_ops *ops);
struct fd *fd_retain(struct fd *fd);
int fd_close(struct fd *fd);

int fd_getflags(struct fd *fd);
int fd_setflags(struct fd *fd, int flags);

#define NAME_MAX 255
struct dir_entry {
    qword_t inode;
    char name[NAME_MAX + 1];
};

#define LSEEK_SET 0
#define LSEEK_CUR 1
#define LSEEK_END 2

struct fd_ops {
    // required for files
    // TODO make optional for non-files
    ssize_t (*read)(struct fd *fd, void *buf, size_t bufsize);
    ssize_t (*write)(struct fd *fd, const void *buf, size_t bufsize);
    ssize_t (*pread)(struct fd *fd, void *buf, size_t bufsize, off_t off);
    ssize_t (*pwrite)(struct fd *fd, const void *buf, size_t bufsize, off_t off);
    off_t_ (*lseek)(struct fd *fd, off_t_ off, int whence);

    // Reads a directory entry from the stream
    // required for directories
    int (*readdir)(struct fd *fd, struct dir_entry *entry);
    // Return an opaque value representing the current point in the directory stream
    // optional, fd->offset will be used instead
    unsigned long (*telldir)(struct fd *fd);
    // Seek to the location represented by a pointer returned from telldir
    // optional, fd->offset will be used instead
    void (*seekdir)(struct fd *fd, unsigned long ptr);

    // map the file
    int (*mmap)(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);

    // returns a bitmask of operations that won't block
    int (*poll)(struct fd *fd);

    // returns the size needed for the output of ioctl, 0 if the arg is not a
    // pointer, -1 for invalid command
    ssize_t (*ioctl_size)(int cmd);
    // if ioctl_size returns non-zero, arg must point to ioctl_size valid bytes
    int (*ioctl)(struct fd *fd, int cmd, void *arg);

    int (*fsync)(struct fd *fd);
    int (*close)(struct fd *fd);

    // handle F_GETFL, i.e. return open flags for this fd
    int (*getflags)(struct fd *fd);
    // handle F_SETFL, i.e. set O_NONBLOCK
    int (*setflags)(struct fd *fd, dword_t arg);
};

struct fdtable {
    atomic_uint refcount;
    unsigned orphans;   // how many of the references are orphans' (fdtable_orphan)
    unsigned size;
    struct fd **files;
    bits_t *cloexec;
    lock_t lock;
};

struct fdtable *fdtable_new(int size);
void fdtable_release(struct fdtable *table);
// The holder of a reference is stuck in the host while its process is gone. It
// keeps the table, which it may look at when it wakes up, but once only such
// holders are left the files are closed: the other ends of pipes wait for that.
void fdtable_orphan(struct fdtable *table);
void fdtable_release_orphan(struct fdtable *table);
struct fdtable *fdtable_copy(struct fdtable *table);
void fdtable_free(struct fdtable *table);
void fdtable_do_cloexec(struct fdtable *table);
struct fd *fdtable_get(struct fdtable *table, fd_t f);

struct fd *f_get(fd_t f);
struct fd *f_get_io(fd_t f);
struct fd *f_get_retained(fd_t f);
// steals a reference to the fd, gives it to the table on success and destroys it on error
// flags is checked for O_CLOEXEC and O_NONBLOCK
fd_t f_install(struct fd *fd, int flags);
int f_close(fd_t f);

#endif
