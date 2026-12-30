#ifndef FD_H
#define FD_H
#include <dirent.h>
#include <netinet/in.h>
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
    uint64_t offset;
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
            uint32_t netlink_port;  // its own, 0: none yet
            struct list netlink_ports;
            uint32_t netlink_owe_seq;
            bool netlink_owe_done;
            long netlink_rcvtimeo_ms; // SO_RCVTIMEO; 0 = wait
            // A TCP connection fs/xnet.c forwards through the app's entry,
            // NULL for every other socket. See fs/xnet.h.
            struct xnet_conn *xnet;
            // A datagram socket that sent through the entry's UDP relay (or
            // connect()ed to a destination that does), NULL otherwise.
            struct xnet_udp *xudp;
            struct vsock *vsock;    // AF_VSOCK (fs/vsock.h)
            // fs/netns.h: the network it is in, and there its port, its own
            // name and the other side's; family 0: none.
            struct net_ns *net;
            struct net_port *net_port;
            bool net_v6_only;
            struct sockaddr_in6 net_near, net_far;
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
            // For the policy (fs/netpolicy.h): it is bound to a port that the
            // guest chose, so who sends to it is looked at; SO_MARK; and what
            // was sent elsewhere than the guest said, NULL: nothing.
            bool policy_receives;
            uint32_t mark;
            struct sock_redirects *redirects;
            // listen() done: /proc/net/* show LISTEN (fs/proc/net.c; the host
            // does not tell on macOS, SO_ACCEPTCONN fails there)
            bool listening;
            // TCP_CORK as set by the guest; not applied to the host (fs/sock.h)
            bool cork;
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
            uid_t_ opener;
            unsigned dir_index;
            struct proc_data data;
        } proc;
        struct {
            int num;
        } devpts;
        void *fs_data;
    };

    // fs/tmp.c: its name there, and where a listing is. (Not with the above: a
    // device has a name, too.)
    union {
        struct { struct tmp_name *name, *at; } tmpfs;
        // fs/androidfs.c
        struct {
            struct document *document;
            struct androidfs_listing *listing;
            bool appends;
            struct list writers;
            bool writes;
        } androidfs;
    };

    // fs/inode data
    struct mount *mount;
    struct vfsmount *place;     // where in it, NULL for what is in no namespace (fs/adhoc.c)
    int real_fd; // seeks on this fd require the lock TODO think about making a special lock just for that
    // [T-ish-flock-proxy] host fd + 1 of this open file's flock proxy (see
    // realfs_flock), 0 if it never took a flock
    _Atomic int flock_proxy;
    // fs/fifo.c: the FIFO node this description is open on, its place in the
    // list there, and the count of writers up to which it sees no hangup
    struct fifo *fifo;
    struct list fifo_fds;
    unsigned fifo_no_hup;
    // realfs_open added O_NONBLOCK to the host open (so that a FIFO never
    // makes it wait) when the guest did not ask for it: hidden from F_GETFL
    // until the guest's own F_SETFL sets the host flags
    bool host_nonblock_extra;
    // Cached O_NONBLOCK of real_fd (-1 unknown, 0 blocking, 1 non-blocking).
    // Every socket receive used to re-read it with fcntl(F_GETFL), which cost
    // a host syscall per recv - as much as the recv itself on a ready socket.
    // Refreshed wherever iSH sets the flags (realfs_setflags).
    signed char host_nonblock_cache;
    DIR *dir;
    // fakefs_readdir(): the directory's guest path, asked of the host once a
    // listing instead of once an entry (MAX_PATH + 1 bytes, directories
    // only); dir_path_gen is the fakefs_rename_gen it was taken at, so a
    // rename anywhere has it asked again
    char *dir_path;
    uint64_t dir_path_gen;
    // getdents: the entry read that did not fit the caller's buffer, for
    // the next call (the fs's cursor is past it already); realfs: entries
    // consumed from the host so far, its telldir cookie (macOS's telldir
    // walks a list it grows on every call, and getdents called it twice an
    // entry)
    struct dir_entry *dir_pending;
    off_t_ dir_pending_off;
    unsigned long dir_pos;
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
    // Slot + 1 of the bind mount this fd was opened through, 0 if none. Two
    // mounts of one host folder resolve to the same host path, so only this
    // tells getpath which guest path the process entered by.
    int bind_mount;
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
    // F_SETOWN's owner, for F_GETOWN. No SIGIO or SIGURG is sent: the flag
    // (O_ASYNC, FIOASYNC) is remembered and that is all.
    pid_t_ owner;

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
    byte_t type;    // Linux's DT_ number, S_IFMT >> 12; 0 when the file system does not say (whoever asks sets it to that before)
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

    // What a descriptor of a kind with no path reads as in /proc/<pid>/fd
    // (fs/adhoc.c): anon_inode:[<kind>], Linux's names ("eventpoll",
    // "eventfd", "timerfd", "signalfd", "inotify", "pidfd"). Sockets and
    // pipes go by their mode instead: socket:[inode], pipe:[inode].
    const char *kind;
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
int fdtable_unshare(void);
void fdtable_free(struct fdtable *table);
void fdtable_do_cloexec(struct fdtable *table);
struct fd *fdtable_get(struct fdtable *table, fd_t f);

struct fd *f_get(fd_t f);
bool fd_is_eventfd(struct fd *fd);   // kernel/eventfd.c
struct fd *f_get_io_retained(fd_t f);  // for FD_HELD
struct fd *f_get_retained(fd_t f);
// A variable that holds such a reference until the function is left. For every call that may wait: another thread may close
// the number meanwhile, and the call goes on with what it has, as in Linux.
static inline void fd_put_held(struct fd **fd) {
    if (*fd != NULL && *fd != (struct fd *) -2)     // (AT_PWD, which is none)
        fd_close(*fd);
}
#define FD_HELD __attribute__((cleanup(fd_put_held))) struct fd *
// steals a reference to the fd, gives it to the table on success and destroys it on error
// flags is checked for O_CLOEXEC and O_NONBLOCK
fd_t f_install(struct fd *fd, int flags);
int f_close(fd_t f);

#endif
