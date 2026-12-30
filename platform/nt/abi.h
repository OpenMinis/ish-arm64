// The host interface of platform/nt: what a Linux libc gives, on Windows.
//
// ish's sources see it under the usual names (platform/nt/posix.h, included
// ahead of every file); the files that implement it include <windows.h> and
// use the px_ names. Constants have Linux's values.
//
// All of it lives in this process: descriptors are a table here, pipes and
// Unix sockets never leave it, and a "signal" to a thread ends its wait.
#ifndef PLATFORM_NT_ABI_H
#define PLATFORM_NT_ABI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define PX_O_RDONLY 0
#define PX_O_WRONLY 1
#define PX_O_RDWR 2
#define PX_O_ACCMODE 3
#define PX_O_CREAT 0x40
#define PX_O_EXCL 0x80
#define PX_O_NOCTTY 0x100
#define PX_O_TRUNC 0x200
#define PX_O_APPEND 0x400
#define PX_O_NONBLOCK 0x800
#define PX_O_DIRECTORY 0x10000
#define PX_O_NOFOLLOW 0x20000
#define PX_O_CLOEXEC 0x80000
#define PX_O_PATH 0x200000

#define PX_AT_FDCWD (-100)
#define PX_AT_SYMLINK_NOFOLLOW 0x100
#define PX_AT_REMOVEDIR 0x200
#define PX_AT_SYMLINK_FOLLOW 0x400
#define PX_AT_EMPTY_PATH 0x1000

#define PX_F_DUPFD 0
#define PX_F_GETFD 1
#define PX_F_SETFD 2
#define PX_F_GETFL 3
#define PX_F_SETFL 4
#define PX_F_DUPFD_CLOEXEC 1030

#define PX_S_IFMT 0170000
#define PX_S_IFSOCK 0140000
#define PX_S_IFLNK 0120000
#define PX_S_IFREG 0100000
#define PX_S_IFBLK 0060000
#define PX_S_IFDIR 0040000
#define PX_S_IFCHR 0020000
#define PX_S_IFIFO 0010000

struct px_stat {
    uint64_t st_dev, st_ino;
    uint32_t st_mode, st_nlink, st_uid, st_gid;
    uint64_t st_rdev;
    int64_t st_size, st_blksize, st_blocks;
    struct timespec st_atim, st_mtim, st_ctim;
};
struct px_statvfs {
    uint64_t f_bsize, f_frsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, f_fsid, f_flag, f_namemax;
};
struct px_dirent {
    uint64_t d_ino;
    unsigned char d_type;
    char d_name[255 * 3 + 1];   // 255 UTF-16 units
};
typedef struct px_dir px_DIR;

struct px_iovec { void *iov_base; size_t iov_len; };

// Unlike msvcrt's these take UTF-8 paths, with either slash, and descriptors of the table here.
int px_open(const char *path, int flags, ...);
int px_openat(int dir, const char *path, int flags, ...);
int px_close(int fd);
ssize_t px_read(int fd, void *buf, size_t size);
ssize_t px_write(int fd, const void *buf, size_t size);
ssize_t px_readv(int fd, const struct px_iovec *iov, int count);
ssize_t px_writev(int fd, const struct px_iovec *iov, int count);
ssize_t px_pread(int fd, void *buf, size_t size, int64_t off);
ssize_t px_pwrite(int fd, const void *buf, size_t size, int64_t off);
int64_t px_lseek(int fd, int64_t off, int whence);
int px_dup(int fd);
int px_dup2(int fd, int to);
int px_fcntl(int fd, int cmd, ...);
int px_ioctl(int fd, unsigned long cmd, ...);
int px_isatty(int fd);
int px_fstat(int fd, struct px_stat *st);
int px_fstatat(int dir, const char *path, struct px_stat *st, int flags);
int px_stat(const char *path, struct px_stat *st);
int px_lstat(const char *path, struct px_stat *st);
int px_fstatvfs(int fd, struct px_statvfs *st);
int px_fsync(int fd);
int px_ftruncate(int fd, int64_t size);
int px_truncate(const char *path, int64_t size);
int px_access(const char *path, int mode);
int px_chmod(const char *path, unsigned mode);
int px_fchmod(int fd, unsigned mode);
int px_fchmodat(int dir, const char *path, unsigned mode, int flags);
int px_fchown(int fd, unsigned uid, unsigned gid);
int px_fchownat(int dir, const char *path, unsigned uid, unsigned gid, int flags);
int px_mkdir(const char *path, unsigned mode);
int px_mkdirat(int dir, const char *path, unsigned mode);
int px_mkfifo(const char *path, unsigned mode);
int px_unlink(const char *path);
int px_rmdir(const char *path);
int px_unlinkat(int dir, const char *path, int flags);
int px_rename(const char *from, const char *to);
int px_renameat(int from_dir, const char *from, int to_dir, const char *to);
int px_link(const char *from, const char *to);
int px_linkat(int from_dir, const char *from, int to_dir, const char *to, int flags);
int px_symlink(const char *target, const char *path);
int px_symlinkat(const char *target, int dir, const char *path);
ssize_t px_readlink(const char *path, char *buf, size_t size);
ssize_t px_readlinkat(int dir, const char *path, char *buf, size_t size);
int px_utimensat(int dir, const char *path, const struct timespec times[2], int flags);
int px_futimens(int fd, const struct timespec times[2]);
char *px_realpath(const char *path, char *out);
char *px_getcwd(char *buf, size_t size);
int px_chdir(const char *path);
int px_fchdir(int fd);
int px_flock(int fd, int op);
px_DIR *px_opendir(const char *path);
px_DIR *px_fdopendir(int fd);
struct px_dirent *px_readdir(px_DIR *dir);
int px_closedir(px_DIR *dir);
int px_dirfd(px_DIR *dir);
long px_telldir(px_DIR *dir);
void px_seekdir(px_DIR *dir, long pos);
void px_rewinddir(px_DIR *dir);
#include <stdio.h>
FILE *px_fopen(const char *path, const char *mode);

// A descriptor for a copy of the handle behind one of the C runtime's; -1 with errno.
int px_from_crt(int crt_fd);
// The Winsock socket behind a descriptor, -1 if it is none. Sockets fit an int.
int px_socket_handle(int fd);
// Two ends of a stream: a socket of Winsock's for the embedding app, and a descriptor. 0, or -1 with errno.
int px_app_pair(int *app, int *fd);
void px_app_close(int app);
// A path for the C library's functions that take wide ones, to be freed; NULL with errno.
#include <wchar.h>
wchar_t *px_wide_path(const char *path);
// Zeros a part of a file and gives its room back. False where that cannot be.
bool px_punch_hole(int fd, int64_t at, int64_t size);

// The path of an open file or folder ("C:/x/y"). 0, or -1.
int px_fd_path(int fd, char *buf, size_t size);

// Sockets
typedef uint32_t px_socklen_t;
struct px_sockaddr { uint16_t sa_family; char sa_data[14]; };
struct px_sockaddr_storage { uint16_t ss_family; char pad[6]; uint64_t align[15]; };
struct px_in_addr { uint32_t s_addr; };
struct px_in6_addr { union { uint8_t s6_addr[16]; uint16_t s6_addr16[8]; uint32_t s6_addr32[4]; }; };
struct px_sockaddr_in { uint16_t sin_family, sin_port; struct px_in_addr sin_addr; char sin_zero[8]; };
struct px_sockaddr_in6 { uint16_t sin6_family, sin6_port; uint32_t sin6_flowinfo; struct px_in6_addr sin6_addr; uint32_t sin6_scope_id; };
struct px_sockaddr_un { uint16_t sun_family; char sun_path[108]; };
struct px_sockaddr_ll { uint16_t sll_family, sll_protocol; int sll_ifindex; uint16_t sll_hatype; uint8_t sll_pkttype, sll_halen, sll_addr[8]; };
struct px_msghdr {
    void *msg_name;
    px_socklen_t msg_namelen;
    struct px_iovec *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
};
struct px_cmsghdr { size_t cmsg_len; int cmsg_level, cmsg_type; };
struct px_in_pktinfo { int ipi_ifindex; struct px_in_addr ipi_spec_dst, ipi_addr; };
struct px_in6_pktinfo { struct px_in6_addr ipi6_addr; uint32_t ipi6_ifindex; };
struct px_ip_mreq { struct px_in_addr imr_multiaddr, imr_interface; };
struct px_ip_mreqn { struct px_in_addr imr_multiaddr, imr_address; int imr_ifindex; };
struct px_ipv6_mreq { struct px_in6_addr ipv6mr_multiaddr; uint32_t ipv6mr_interface; };
struct px_linger { int l_onoff, l_linger; };
struct px_timeval { int64_t tv_sec, tv_usec; };

#define PX_AF_UNSPEC 0
#define PX_AF_UNIX 1
#define PX_AF_INET 2
#define PX_AF_INET6 10
#define PX_AF_PACKET 17
#define PX_SOCK_STREAM 1
#define PX_SOCK_DGRAM 2
#define PX_SOCK_RAW 3
#define PX_SOCK_SEQPACKET 5
#define PX_SOCK_CLOEXEC 0x80000
#define PX_SOCK_NONBLOCK 0x800

#define PX_MSG_OOB 0x1
#define PX_MSG_PEEK 0x2
#define PX_MSG_DONTROUTE 0x4
#define PX_MSG_CTRUNC 0x8
#define PX_MSG_TRUNC 0x20
#define PX_MSG_DONTWAIT 0x40
#define PX_MSG_EOR 0x80
#define PX_MSG_WAITALL 0x100
#define PX_MSG_NOSIGNAL 0x4000

#define PX_SOL_SOCKET 1
#define PX_SO_REUSEADDR 2
#define PX_SO_TYPE 3
#define PX_SO_ERROR 4
#define PX_SO_BROADCAST 6
#define PX_SO_SNDBUF 7
#define PX_SO_RCVBUF 8
#define PX_SO_KEEPALIVE 9
#define PX_SO_OOBINLINE 10
#define PX_SO_LINGER 13
#define PX_SO_REUSEPORT 15
#define PX_SO_RCVTIMEO 20
#define PX_SO_SNDTIMEO 21
#define PX_SO_TIMESTAMP 29
#define PX_SO_ACCEPTCONN 30

#define PX_IP_TOS 1
#define PX_IP_TTL 2
#define PX_IP_HDRINCL 3
#define PX_IP_OPTIONS 4
#define PX_IP_RETOPTS 7
#define PX_IP_PKTINFO 8
#define PX_IP_MTU_DISCOVER 10
#define PX_IP_RECVTTL 12
#define PX_IP_RECVTOS 13
#define PX_IP_MULTICAST_IF 32
#define PX_IP_MULTICAST_TTL 33
#define PX_IP_MULTICAST_LOOP 34
#define PX_IP_ADD_MEMBERSHIP 35
#define PX_IP_DROP_MEMBERSHIP 36
#define PX_IPV6_UNICAST_HOPS 16
#define PX_IPV6_MULTICAST_IF 17
#define PX_IPV6_MULTICAST_HOPS 18
#define PX_IPV6_MULTICAST_LOOP 19
#define PX_IPV6_JOIN_GROUP 20
#define PX_IPV6_LEAVE_GROUP 21
#define PX_IPV6_V6ONLY 26
#define PX_IPV6_RECVPKTINFO 49
#define PX_IPV6_PKTINFO 50
#define PX_IPV6_TCLASS 67
#define PX_TCP_NODELAY 1
#define PX_TCP_MAXSEG 2
#define PX_TCP_KEEPIDLE 4
#define PX_TCP_KEEPINTVL 5
#define PX_TCP_KEEPCNT 6
#define PX_TCP_INFO 11
#define PX_TCP_CONGESTION 13
#define PX_TCP_USER_TIMEOUT 18

int px_pipe(int fds[2]);
int px_socketpair(int domain, int type, int protocol, int fds[2]);
int px_socket(int domain, int type, int protocol);
int px_bind(int fd, const struct px_sockaddr *addr, px_socklen_t len);
int px_connect(int fd, const struct px_sockaddr *addr, px_socklen_t len);
int px_listen(int fd, int backlog);
int px_accept(int fd, struct px_sockaddr *addr, px_socklen_t *len);
int px_getsockname(int fd, struct px_sockaddr *addr, px_socklen_t *len);
int px_getpeername(int fd, struct px_sockaddr *addr, px_socklen_t *len);
int px_getsockopt(int fd, int level, int option, void *value, px_socklen_t *len);
int px_setsockopt(int fd, int level, int option, const void *value, px_socklen_t len);
int px_shutdown(int fd, int how);
ssize_t px_send(int fd, const void *buf, size_t size, int flags);
ssize_t px_sendto(int fd, const void *buf, size_t size, int flags, const struct px_sockaddr *addr, px_socklen_t len);
ssize_t px_sendmsg(int fd, const struct px_msghdr *msg, int flags);
ssize_t px_recv(int fd, void *buf, size_t size, int flags);
ssize_t px_recvfrom(int fd, void *buf, size_t size, int flags, struct px_sockaddr *addr, px_socklen_t *len);
ssize_t px_recvmsg(int fd, struct px_msghdr *msg, int flags);

struct px_ifaddrs {
    struct px_ifaddrs *ifa_next;
    char *ifa_name;
    unsigned ifa_flags;
    struct px_sockaddr *ifa_addr, *ifa_netmask;
    union { struct px_sockaddr *ifa_broadaddr, *ifa_dstaddr; };
    void *ifa_data;
};
int px_getifaddrs(struct px_ifaddrs **out);
void px_freeifaddrs(struct px_ifaddrs *list);
unsigned px_if_nametoindex(const char *name);
char *px_if_indextoname(unsigned index, char *name);
const char *px_inet_ntop(int family, const void *addr, char *buf, px_socklen_t size);
int px_inet_pton(int family, const char *text, void *addr);
// The name servers of the interfaces that are up, one "nameserver x" line each.
size_t px_name_servers(char *out, size_t size);
// Whether an arm64 processor has the SHA512 instructions.
bool px_has_sha512(void);
bool px_has_crypto(void);

#define PX_POLLIN 1
#define PX_POLLPRI 2
#define PX_POLLOUT 4
#define PX_POLLERR 8
#define PX_POLLHUP 16
#define PX_POLLNVAL 32
#define PX_POLLRDHUP 0x2000
#define PX_EPOLLET (1u << 31)
#define PX_EPOLLONESHOT (1u << 30)
struct px_pollfd { int fd; short events, revents; };
struct px_epoll_event { uint32_t events; union { void *ptr; int fd; uint32_t u32; uint64_t u64; } data; };
int px_poll(struct px_pollfd *fds, unsigned long count, int timeout_ms);
int px_epoll_create1(int flags);
int px_epoll_ctl(int ep, int op, int fd, struct px_epoll_event *event);
int px_epoll_wait(int ep, struct px_epoll_event *events, int max, int timeout_ms);

// Memory
#define PX_PROT_NONE 0
#define PX_PROT_READ 1
#define PX_PROT_WRITE 2
#define PX_PROT_EXEC 4
#define PX_MAP_SHARED 1
#define PX_MAP_PRIVATE 2
#define PX_MAP_FIXED 0x10
#define PX_MAP_ANONYMOUS 0x20
#define PX_MAP_NORESERVE 0x4000
#define PX_MADV_DONTNEED 4
void *px_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
int px_munmap(void *addr, size_t len);
int px_mprotect(void *addr, size_t len, int prot);
int px_madvise(void *addr, size_t len, int advice);
// Bit 0 for each page of the host that is in memory.
int px_mincore(void *addr, size_t len, void *pages);

// Threads. The locks are the system's slim ones; a condition's waiters wait
// on their thread's own event, so that short timeouts are kept.
typedef struct px_thread *px_pthread_t;
typedef struct { void *lock; } px_pthread_mutex_t;
typedef struct { void *lock; unsigned long writer; } px_pthread_rwlock_t;
typedef struct { void *lock, *first, *last; int clock; } px_pthread_cond_t;
typedef struct { int clock; } px_pthread_condattr_t;
typedef struct { int unused; } px_pthread_mutexattr_t;
typedef struct { int unused; } px_pthread_rwlockattr_t;
typedef struct { int detached; size_t stack; } px_pthread_attr_t;
typedef struct { void *once; } px_pthread_once_t;
typedef unsigned long px_pthread_key_t;
typedef uint64_t px_sigset_t;

int px_pthread_create(px_pthread_t *thread, const px_pthread_attr_t *attr, void *(*start)(void *), void *arg);
void px_pthread_exit(void *value) __attribute__((noreturn));
int px_pthread_join(px_pthread_t thread, void **value);
int px_pthread_detach(px_pthread_t thread);
px_pthread_t px_pthread_self(void);
int px_pthread_kill(px_pthread_t thread, int sig);
int px_pthread_setname_np(px_pthread_t thread, const char *name);
int px_pthread_getname_np(px_pthread_t thread, char *name, size_t size);
int px_pthread_attr_init(px_pthread_attr_t *attr);
int px_pthread_attr_destroy(px_pthread_attr_t *attr);
int px_pthread_attr_setdetachstate(px_pthread_attr_t *attr, int state);
int px_pthread_attr_setstacksize(px_pthread_attr_t *attr, size_t size);
int px_pthread_mutex_init(px_pthread_mutex_t *mutex, const px_pthread_mutexattr_t *attr);
int px_pthread_mutex_destroy(px_pthread_mutex_t *mutex);
int px_pthread_mutex_lock(px_pthread_mutex_t *mutex);
int px_pthread_mutex_trylock(px_pthread_mutex_t *mutex);
int px_pthread_mutex_unlock(px_pthread_mutex_t *mutex);
int px_pthread_rwlock_init(px_pthread_rwlock_t *lock, const px_pthread_rwlockattr_t *attr);
int px_pthread_rwlock_destroy(px_pthread_rwlock_t *lock);
int px_pthread_rwlock_rdlock(px_pthread_rwlock_t *lock);
int px_pthread_rwlock_tryrdlock(px_pthread_rwlock_t *lock);
int px_pthread_rwlock_wrlock(px_pthread_rwlock_t *lock);
int px_pthread_rwlock_trywrlock(px_pthread_rwlock_t *lock);
int px_pthread_rwlock_unlock(px_pthread_rwlock_t *lock);
int px_pthread_condattr_init(px_pthread_condattr_t *attr);
int px_pthread_condattr_destroy(px_pthread_condattr_t *attr);
int px_pthread_condattr_setclock(px_pthread_condattr_t *attr, int clock);
int px_pthread_cond_init(px_pthread_cond_t *cond, const px_pthread_condattr_t *attr);
int px_pthread_cond_destroy(px_pthread_cond_t *cond);
int px_pthread_cond_wait(px_pthread_cond_t *cond, px_pthread_mutex_t *mutex);
int px_pthread_cond_timedwait(px_pthread_cond_t *cond, px_pthread_mutex_t *mutex, const struct timespec *until);
int px_pthread_cond_signal(px_pthread_cond_t *cond);
int px_pthread_cond_broadcast(px_pthread_cond_t *cond);
// Run by pthread_exit(), the last pushed first.
struct px_cleanup { void (*function)(void *); void *argument; struct px_cleanup *next; };
void px_cleanup_push(struct px_cleanup *cleanup);
void px_cleanup_pop(int run);
int px_pthread_once(px_pthread_once_t *once, void (*init)(void));
int px_pthread_key_create(px_pthread_key_t *key, void (*destroy)(void *));
int px_pthread_key_delete(px_pthread_key_t key);
void *px_pthread_getspecific(px_pthread_key_t key);
int px_pthread_setspecific(px_pthread_key_t key, const void *value);
int px_pthread_sigmask(int how, const px_sigset_t *set, px_sigset_t *old);

// Signals: only ones a thread of this process sends another with
// pthread_kill(). They are handled when the thread next waits in here, which
// ends the wait with EINTR, as SIGUSR1 ends ish's blocking calls on Linux.
#define PX_SIGHUP 1
#define PX_SIGINT 2
#define PX_SIGQUIT 3
#define PX_SIGILL 4
#define PX_SIGTRAP 5
#define PX_SIGABRT 6
#define PX_SIGBUS 7
#define PX_SIGFPE 8
#define PX_SIGKILL 9
#define PX_SIGUSR1 10
#define PX_SIGSEGV 11
#define PX_SIGUSR2 12
#define PX_SIGPIPE 13
#define PX_SIGALRM 14
#define PX_SIGTERM 15
#define PX_SIGCHLD 17
#define PX_SIGCONT 18
#define PX_SIGSTOP 19
#define PX_SIGTSTP 20
#define PX_NSIG 65
typedef struct { int si_signo, si_errno, si_code; void *si_addr; } px_siginfo_t;
// What a SIGSEGV handler gets, and may change. Only filled on arm64, whose engine
// uses it; esr has just bit 6, set for a write.
struct px_ucontext { struct { uint64_t regs[31], sp, pc, pstate, esr; } uc_mcontext; };
struct px_sigaction {
    union { void (*sa_handler)(int); void (*sa_sigaction)(int, px_siginfo_t *, void *); };
    px_sigset_t sa_mask;
    int sa_flags;
};
// No process of the host's is ever ish's: ENOSYS.
int px_kill(int pid, int sig);
// AT_HWCAP on arm64, with Linux's bits for what this one has: AES to CRC32, ATOMICS, ASIMDDP, SHA512.
unsigned long px_hwcap(void);
int px_fnmatch(const char *pattern, const char *name, int flags);   // '*' and '?' only
int px_sigaction(int sig, const struct px_sigaction *action, struct px_sigaction *old);
void (*px_signal(int sig, void (*handler)(int)))(int);
int px_raise(int sig);

// Time and the system
int px_clock_gettime(int clock, struct timespec *ts);
int px_pthread_getcpuclockid(px_pthread_t thread, int *clock);
int px_clock_getres(int clock, struct timespec *ts);
int px_nanosleep(const struct timespec *time, struct timespec *left);
int px_usleep(unsigned us);
int px_gettimeofday(struct px_timeval *tv, void *tz);
struct px_rusage { struct px_timeval ru_utime, ru_stime; int64_t ru_maxrss, ru_minflt, ru_majflt, ru_nvcsw, ru_nivcsw, ru_inblock, ru_oublock; };
int px_getrusage(int who, struct px_rusage *usage);
int px_getrandom(void *buf, size_t size);
struct px_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };
int px_uname(struct px_utsname *name);
struct px_sysinfo { int64_t uptime; uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap; uint16_t procs; uint64_t totalhigh, freehigh; uint32_t mem_unit; };
int px_sysinfo(struct px_sysinfo *info);
int64_t px_sysconf(int name);
void px_cpu_ticks(uint64_t *user, uint64_t *system, uint64_t *idle);
uint64_t px_footprint(void);
int px_jit_alloc(size_t len, void **rw, void **rx);
void px_jit_flush(void *rx, size_t len);
#define PX_SC_NPROCESSORS_CONF 83
#define PX_SC_NPROCESSORS_ONLN 84
#define PX_SC_PAGESIZE 30
#define PX_SC_PHYS_PAGES 85
#define PX_SC_AVPHYS_PAGES 86
#define PX_SC_CLK_TCK 2

#endif
