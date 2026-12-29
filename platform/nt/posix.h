// Included ahead of every source file of ish on Windows (meson.build): gives
// it the names of a Linux libc, implemented by platform/nt (abi.h). The
// headers it includes by name (<unistd.h>, <sys/socket.h>...) are empty files
// in platform/nt/include.
//
// The names are macros, set after every header of the C library that could
// mention them, so that all sources see the same ones, field names included.
#ifndef PLATFORM_NT_POSIX_H
#define PLATFORM_NT_POSIX_H
// Not for platform/nt's own sources, which include <windows.h>.
#if !defined(__ASSEMBLER__) && !defined(PLATFORM_NT_IMPLEMENTATION)

#define __USE_MINGW_ANSI_STDIO 1
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fenv.h>
#include <getopt.h>
#include <inttypes.h>
#include <io.h>
#include <limits.h>
#include <math.h>
#include <process.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include "platform/nt/abi.h"

// ish's sources ask for Linux in a few places, and Linux's ways are what this layer gives.
#ifndef __linux__
#define __linux__ 1
#endif
#define PLATFORM_NT 1

#undef open
#define open px_open
#undef openat
#define openat px_openat
#undef close
#define close px_close
#undef read
#define read px_read
#undef write
#define write px_write
#undef readv
#define readv px_readv
#undef writev
#define writev px_writev
#undef pread
#define pread px_pread
#undef pwrite
#define pwrite px_pwrite
#undef lseek
#define lseek px_lseek
#undef dup
#define dup px_dup
#undef dup2
#define dup2 px_dup2
#undef fcntl
#define fcntl px_fcntl
#undef ioctl
#define ioctl px_ioctl
#undef isatty
#define isatty px_isatty
#undef fstat
#define fstat px_fstat
#undef fstatat
#define fstatat px_fstatat
#undef lstat
#define lstat px_lstat
#undef fstatvfs
#define fstatvfs px_fstatvfs
#undef fsync
#define fsync px_fsync
#undef ftruncate
#define ftruncate px_ftruncate
#undef truncate
#define truncate px_truncate
#undef access
#define access px_access
#undef chmod
#define chmod px_chmod
#undef fchmod
#define fchmod px_fchmod
#undef fchmodat
#define fchmodat px_fchmodat
#undef fchown
#define fchown px_fchown
#undef fchownat
#define fchownat px_fchownat
#undef mkdir
#define mkdir px_mkdir
#undef mkdirat
#define mkdirat px_mkdirat
#undef mkfifo
#define mkfifo px_mkfifo
#undef unlink
#define unlink px_unlink
#undef rmdir
#define rmdir px_rmdir
#undef unlinkat
#define unlinkat px_unlinkat
#undef rename
#define rename px_rename
#undef renameat
#define renameat px_renameat
#undef link
#define link px_link
#undef linkat
#define linkat px_linkat
#undef symlink
#define symlink px_symlink
#undef symlinkat
#define symlinkat px_symlinkat
#undef readlink
#define readlink px_readlink
#undef readlinkat
#define readlinkat px_readlinkat
#undef utimensat
#define utimensat px_utimensat
#undef futimens
#define futimens px_futimens
#undef realpath
#define realpath px_realpath
#undef getcwd
#define getcwd px_getcwd
#undef chdir
#define chdir px_chdir
#undef fchdir
#define fchdir px_fchdir
#undef flock
#define flock px_flock
#undef opendir
#define opendir px_opendir
#undef fdopendir
#define fdopendir px_fdopendir
#undef readdir
#define readdir px_readdir
#undef closedir
#define closedir px_closedir
#undef dirfd
#define dirfd px_dirfd
#undef telldir
#define telldir px_telldir
#undef seekdir
#define seekdir px_seekdir
#undef rewinddir
#define rewinddir px_rewinddir
#undef pthread_getcpuclockid
#define pthread_getcpuclockid px_pthread_getcpuclockid
#undef kill
#define kill px_kill
#undef fnmatch
#define fnmatch px_fnmatch
#undef fopen
#define fopen px_fopen
#undef pipe
#define pipe px_pipe
#undef socketpair
#define socketpair px_socketpair
#undef socket
#define socket px_socket
#undef bind
#define bind px_bind
#undef connect
#define connect px_connect
#undef listen
#define listen px_listen
#undef accept
#define accept px_accept
#undef getsockname
#define getsockname px_getsockname
#undef getpeername
#define getpeername px_getpeername
#undef getsockopt
#define getsockopt px_getsockopt
#undef setsockopt
#define setsockopt px_setsockopt
#undef shutdown
#define shutdown px_shutdown
#undef send
#define send px_send
#undef sendto
#define sendto px_sendto
#undef sendmsg
#define sendmsg px_sendmsg
#undef recv
#define recv px_recv
#undef recvfrom
#define recvfrom px_recvfrom
#undef recvmsg
#define recvmsg px_recvmsg
#undef getifaddrs
#define getifaddrs px_getifaddrs
#undef freeifaddrs
#define freeifaddrs px_freeifaddrs
#undef if_nametoindex
#define if_nametoindex px_if_nametoindex
#undef if_indextoname
#define if_indextoname px_if_indextoname
#undef inet_ntop
#define inet_ntop px_inet_ntop
#undef inet_pton
#define inet_pton px_inet_pton
#undef epoll_create1
#define epoll_create1 px_epoll_create1
#undef EPOLL_CLOEXEC
#define EPOLL_CLOEXEC PX_O_CLOEXEC   // nothing is inherited anyway
#undef epoll_ctl
#define epoll_ctl px_epoll_ctl
#undef epoll_wait
#define epoll_wait px_epoll_wait
#undef mmap
#define mmap px_mmap
#undef munmap
#define munmap px_munmap
#undef mprotect
#define mprotect px_mprotect
#undef madvise
#define madvise px_madvise
#undef mincore
#define mincore px_mincore
#undef pthread_create
#define pthread_create px_pthread_create
#undef pthread_exit
#define pthread_exit px_pthread_exit
#undef pthread_join
#define pthread_join px_pthread_join
#undef pthread_detach
#define pthread_detach px_pthread_detach
#undef pthread_self
#define pthread_self px_pthread_self
#undef pthread_equal
#define pthread_equal(a, b) ((a) == (b))
#undef pthread_kill
#define pthread_kill px_pthread_kill
#undef pthread_setname_np
#define pthread_setname_np px_pthread_setname_np
#undef pthread_getname_np
#define pthread_getname_np px_pthread_getname_np
#undef pthread_attr_init
#define pthread_attr_init px_pthread_attr_init
#undef pthread_attr_destroy
#define pthread_attr_destroy px_pthread_attr_destroy
#undef pthread_attr_setdetachstate
#define pthread_attr_setdetachstate px_pthread_attr_setdetachstate
#undef pthread_attr_setstacksize
#define pthread_attr_setstacksize px_pthread_attr_setstacksize
#undef pthread_mutex_init
#define pthread_mutex_init px_pthread_mutex_init
#undef pthread_mutex_destroy
#define pthread_mutex_destroy px_pthread_mutex_destroy
#undef pthread_mutex_lock
#define pthread_mutex_lock px_pthread_mutex_lock
#undef pthread_mutex_trylock
#define pthread_mutex_trylock px_pthread_mutex_trylock
#undef pthread_mutex_unlock
#define pthread_mutex_unlock px_pthread_mutex_unlock
#undef pthread_rwlock_init
#define pthread_rwlock_init px_pthread_rwlock_init
#undef pthread_rwlock_destroy
#define pthread_rwlock_destroy px_pthread_rwlock_destroy
#undef pthread_rwlock_rdlock
#define pthread_rwlock_rdlock px_pthread_rwlock_rdlock
#undef pthread_rwlock_tryrdlock
#define pthread_rwlock_tryrdlock px_pthread_rwlock_tryrdlock
#undef pthread_rwlock_wrlock
#define pthread_rwlock_wrlock px_pthread_rwlock_wrlock
#undef pthread_rwlock_trywrlock
#define pthread_rwlock_trywrlock px_pthread_rwlock_trywrlock
#undef pthread_rwlock_unlock
#define pthread_rwlock_unlock px_pthread_rwlock_unlock
#undef pthread_condattr_init
#define pthread_condattr_init px_pthread_condattr_init
#undef pthread_condattr_destroy
#define pthread_condattr_destroy px_pthread_condattr_destroy
#undef pthread_condattr_setclock
#define pthread_condattr_setclock px_pthread_condattr_setclock
#undef pthread_cond_init
#define pthread_cond_init px_pthread_cond_init
#undef pthread_cond_destroy
#define pthread_cond_destroy px_pthread_cond_destroy
#undef pthread_cond_wait
#define pthread_cond_wait px_pthread_cond_wait
#undef pthread_cond_timedwait
#define pthread_cond_timedwait px_pthread_cond_timedwait
#undef pthread_cond_signal
#define pthread_cond_signal px_pthread_cond_signal
#undef pthread_cond_broadcast
#define pthread_cond_broadcast px_pthread_cond_broadcast
#undef pthread_once
#define pthread_once px_pthread_once
#undef pthread_key_create
#define pthread_key_create px_pthread_key_create
#undef pthread_key_delete
#define pthread_key_delete px_pthread_key_delete
#undef pthread_getspecific
#define pthread_getspecific px_pthread_getspecific
#undef pthread_setspecific
#define pthread_setspecific px_pthread_setspecific
#undef pthread_sigmask
#define pthread_sigmask px_pthread_sigmask
#undef signal
#define signal px_signal
#undef raise
#define raise px_raise
#undef clock_gettime
#define clock_gettime px_clock_gettime
#undef clock_getres
#define clock_getres px_clock_getres
#undef nanosleep
#define nanosleep px_nanosleep
#undef usleep
#define usleep px_usleep
#undef gettimeofday
#define gettimeofday px_gettimeofday
#undef getrusage
#define getrusage px_getrusage
#undef uname
#define uname px_uname
#undef sysconf
#define sysconf px_sysconf
#undef stat
#define stat px_stat
#undef statvfs
#define statvfs px_statvfs
#undef poll
#define poll px_poll
#undef sigaction
#define sigaction px_sigaction
#undef sysinfo
#define sysinfo px_sysinfo
#undef dirent
#define dirent px_dirent
#undef iovec
#define iovec px_iovec
#undef sockaddr
#define sockaddr px_sockaddr
#undef sockaddr_storage
#define sockaddr_storage px_sockaddr_storage
#undef in_addr
#define in_addr px_in_addr
#undef in6_addr
#define in6_addr px_in6_addr
#undef sockaddr_in
#define sockaddr_in px_sockaddr_in
#undef sockaddr_in6
#define sockaddr_in6 px_sockaddr_in6
#undef sockaddr_un
#define sockaddr_un px_sockaddr_un
#undef sockaddr_ll
#define sockaddr_ll px_sockaddr_ll
#undef msghdr
#define msghdr px_msghdr
#undef cmsghdr
#define cmsghdr px_cmsghdr
#undef in_pktinfo
#define in_pktinfo px_in_pktinfo
#undef in6_pktinfo
#define in6_pktinfo px_in6_pktinfo
#undef ip_mreq
#define ip_mreq px_ip_mreq
#undef ip_mreqn
#define ip_mreqn px_ip_mreqn
#undef ipv6_mreq
#define ipv6_mreq px_ipv6_mreq
#undef linger
#define linger px_linger
#undef timeval
#define timeval px_timeval
#undef ifaddrs
#define ifaddrs px_ifaddrs
#undef pollfd
#define pollfd px_pollfd
#undef epoll_event
#define epoll_event px_epoll_event
#undef rusage
#define rusage px_rusage
#undef utsname
#define utsname px_utsname
#undef DIR
#define DIR px_DIR
#undef socklen_t
#define socklen_t px_socklen_t
#undef pthread_t
#define pthread_t px_pthread_t
#undef pthread_mutex_t
#define pthread_mutex_t px_pthread_mutex_t
#undef pthread_rwlock_t
#define pthread_rwlock_t px_pthread_rwlock_t
#undef pthread_cond_t
#define pthread_cond_t px_pthread_cond_t
#undef pthread_condattr_t
#define pthread_condattr_t px_pthread_condattr_t
#undef pthread_mutexattr_t
#define pthread_mutexattr_t px_pthread_mutexattr_t
#undef pthread_rwlockattr_t
#define pthread_rwlockattr_t px_pthread_rwlockattr_t
#undef pthread_attr_t
#define pthread_attr_t px_pthread_attr_t
#undef pthread_once_t
#define pthread_once_t px_pthread_once_t
#undef pthread_key_t
#define pthread_key_t px_pthread_key_t
#undef sigset_t
#define sigset_t px_sigset_t
#undef siginfo_t
#define siginfo_t px_siginfo_t

#undef O_RDONLY
#define O_RDONLY PX_O_RDONLY
#undef O_WRONLY
#define O_WRONLY PX_O_WRONLY
#undef O_RDWR
#define O_RDWR PX_O_RDWR
#undef O_ACCMODE
#define O_ACCMODE PX_O_ACCMODE
#undef O_CREAT
#define O_CREAT PX_O_CREAT
#undef O_EXCL
#define O_EXCL PX_O_EXCL
#undef O_NOCTTY
#define O_NOCTTY PX_O_NOCTTY
#undef O_TRUNC
#define O_TRUNC PX_O_TRUNC
#undef O_APPEND
#define O_APPEND PX_O_APPEND
#undef O_NONBLOCK
#define O_NONBLOCK PX_O_NONBLOCK
#undef O_DIRECTORY
#define O_DIRECTORY PX_O_DIRECTORY
#undef O_NOFOLLOW
#define O_NOFOLLOW PX_O_NOFOLLOW
#undef O_CLOEXEC
#define O_CLOEXEC PX_O_CLOEXEC
#undef O_PATH
#define O_PATH PX_O_PATH
#undef AT_FDCWD
#define AT_FDCWD PX_AT_FDCWD
#undef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW PX_AT_SYMLINK_NOFOLLOW
#undef AT_REMOVEDIR
#define AT_REMOVEDIR PX_AT_REMOVEDIR
#undef AT_SYMLINK_FOLLOW
#define AT_SYMLINK_FOLLOW PX_AT_SYMLINK_FOLLOW
#undef AT_EMPTY_PATH
#define AT_EMPTY_PATH PX_AT_EMPTY_PATH
#undef F_DUPFD
#define F_DUPFD PX_F_DUPFD
#undef F_GETFD
#define F_GETFD PX_F_GETFD
#undef F_SETFD
#define F_SETFD PX_F_SETFD
#undef F_GETFL
#define F_GETFL PX_F_GETFL
#undef F_SETFL
#define F_SETFL PX_F_SETFL
#undef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC PX_F_DUPFD_CLOEXEC
#undef S_IFMT
#define S_IFMT PX_S_IFMT
#undef S_IFSOCK
#define S_IFSOCK PX_S_IFSOCK
#undef S_IFLNK
#define S_IFLNK PX_S_IFLNK
#undef S_IFREG
#define S_IFREG PX_S_IFREG
#undef S_IFBLK
#define S_IFBLK PX_S_IFBLK
#undef S_IFDIR
#define S_IFDIR PX_S_IFDIR
#undef S_IFCHR
#define S_IFCHR PX_S_IFCHR
#undef S_IFIFO
#define S_IFIFO PX_S_IFIFO
#undef AF_UNSPEC
#define AF_UNSPEC PX_AF_UNSPEC
#undef AF_UNIX
#define AF_UNIX PX_AF_UNIX
#undef AF_INET
#define AF_INET PX_AF_INET
#undef AF_INET6
#define AF_INET6 PX_AF_INET6
#undef AF_PACKET
#define AF_PACKET PX_AF_PACKET
#undef SOCK_STREAM
#define SOCK_STREAM PX_SOCK_STREAM
#undef SOCK_DGRAM
#define SOCK_DGRAM PX_SOCK_DGRAM
#undef SOCK_RAW
#define SOCK_RAW PX_SOCK_RAW
#undef SOCK_SEQPACKET
#define SOCK_SEQPACKET PX_SOCK_SEQPACKET
#undef SOCK_CLOEXEC
#define SOCK_CLOEXEC PX_SOCK_CLOEXEC
#undef SOCK_NONBLOCK
#define SOCK_NONBLOCK PX_SOCK_NONBLOCK
#undef MSG_OOB
#define MSG_OOB PX_MSG_OOB
#undef MSG_PEEK
#define MSG_PEEK PX_MSG_PEEK
#undef MSG_DONTROUTE
#define MSG_DONTROUTE PX_MSG_DONTROUTE
#undef MSG_CTRUNC
#define MSG_CTRUNC PX_MSG_CTRUNC
#undef MSG_TRUNC
#define MSG_TRUNC PX_MSG_TRUNC
#undef MSG_DONTWAIT
#define MSG_DONTWAIT PX_MSG_DONTWAIT
#undef MSG_EOR
#define MSG_EOR PX_MSG_EOR
#undef MSG_WAITALL
#define MSG_WAITALL PX_MSG_WAITALL
#undef MSG_NOSIGNAL
#define MSG_NOSIGNAL PX_MSG_NOSIGNAL
#undef SOL_SOCKET
#define SOL_SOCKET PX_SOL_SOCKET
#undef SO_REUSEADDR
#define SO_REUSEADDR PX_SO_REUSEADDR
#undef SO_TYPE
#define SO_TYPE PX_SO_TYPE
#undef SO_ERROR
#define SO_ERROR PX_SO_ERROR
#undef SO_BROADCAST
#define SO_BROADCAST PX_SO_BROADCAST
#undef SO_SNDBUF
#define SO_SNDBUF PX_SO_SNDBUF
#undef SO_RCVBUF
#define SO_RCVBUF PX_SO_RCVBUF
#undef SO_KEEPALIVE
#define SO_KEEPALIVE PX_SO_KEEPALIVE
#undef SO_OOBINLINE
#define SO_OOBINLINE PX_SO_OOBINLINE
#undef SO_LINGER
#define SO_LINGER PX_SO_LINGER
#undef SO_REUSEPORT
#define SO_REUSEPORT PX_SO_REUSEPORT
#undef SO_RCVTIMEO
#define SO_RCVTIMEO PX_SO_RCVTIMEO
#undef SO_SNDTIMEO
#define SO_SNDTIMEO PX_SO_SNDTIMEO
#undef SO_TIMESTAMP
#define SO_TIMESTAMP PX_SO_TIMESTAMP
#undef SO_ACCEPTCONN
#define SO_ACCEPTCONN PX_SO_ACCEPTCONN
#undef IP_TOS
#define IP_TOS PX_IP_TOS
#undef IP_TTL
#define IP_TTL PX_IP_TTL
#undef IP_HDRINCL
#define IP_HDRINCL PX_IP_HDRINCL
#undef IP_OPTIONS
#define IP_OPTIONS PX_IP_OPTIONS
#undef IP_RETOPTS
#define IP_RETOPTS PX_IP_RETOPTS
#undef IP_PKTINFO
#define IP_PKTINFO PX_IP_PKTINFO
#undef IP_MTU_DISCOVER
#define IP_MTU_DISCOVER PX_IP_MTU_DISCOVER
#undef IP_RECVTTL
#define IP_RECVTTL PX_IP_RECVTTL
#undef IP_RECVTOS
#define IP_RECVTOS PX_IP_RECVTOS
#undef IP_MULTICAST_IF
#define IP_MULTICAST_IF PX_IP_MULTICAST_IF
#undef IP_MULTICAST_TTL
#define IP_MULTICAST_TTL PX_IP_MULTICAST_TTL
#undef IP_MULTICAST_LOOP
#define IP_MULTICAST_LOOP PX_IP_MULTICAST_LOOP
#undef IP_ADD_MEMBERSHIP
#define IP_ADD_MEMBERSHIP PX_IP_ADD_MEMBERSHIP
#undef IP_DROP_MEMBERSHIP
#define IP_DROP_MEMBERSHIP PX_IP_DROP_MEMBERSHIP
#undef IPV6_UNICAST_HOPS
#define IPV6_UNICAST_HOPS PX_IPV6_UNICAST_HOPS
#undef IPV6_MULTICAST_IF
#define IPV6_MULTICAST_IF PX_IPV6_MULTICAST_IF
#undef IPV6_MULTICAST_HOPS
#define IPV6_MULTICAST_HOPS PX_IPV6_MULTICAST_HOPS
#undef IPV6_MULTICAST_LOOP
#define IPV6_MULTICAST_LOOP PX_IPV6_MULTICAST_LOOP
#undef IPV6_JOIN_GROUP
#define IPV6_JOIN_GROUP PX_IPV6_JOIN_GROUP
#undef IPV6_LEAVE_GROUP
#define IPV6_LEAVE_GROUP PX_IPV6_LEAVE_GROUP
#undef IPV6_V6ONLY
#define IPV6_V6ONLY PX_IPV6_V6ONLY
#undef IPV6_RECVPKTINFO
#define IPV6_RECVPKTINFO PX_IPV6_RECVPKTINFO
#undef IPV6_PKTINFO
#define IPV6_PKTINFO PX_IPV6_PKTINFO
#undef IPV6_TCLASS
#define IPV6_TCLASS PX_IPV6_TCLASS
#undef TCP_NODELAY
#define TCP_NODELAY PX_TCP_NODELAY
#undef TCP_MAXSEG
#define TCP_MAXSEG PX_TCP_MAXSEG
#undef TCP_KEEPIDLE
#define TCP_KEEPIDLE PX_TCP_KEEPIDLE
#undef TCP_KEEPINTVL
#define TCP_KEEPINTVL PX_TCP_KEEPINTVL
#undef TCP_KEEPCNT
#define TCP_KEEPCNT PX_TCP_KEEPCNT
#undef TCP_INFO
#define TCP_INFO PX_TCP_INFO
#undef TCP_CONGESTION
#define TCP_CONGESTION PX_TCP_CONGESTION
#undef TCP_USER_TIMEOUT
#define TCP_USER_TIMEOUT PX_TCP_USER_TIMEOUT
#undef POLLIN
#define POLLIN PX_POLLIN
#undef POLLPRI
#define POLLPRI PX_POLLPRI
#undef POLLOUT
#define POLLOUT PX_POLLOUT
#undef POLLERR
#define POLLERR PX_POLLERR
#undef POLLHUP
#define POLLHUP PX_POLLHUP
#undef POLLNVAL
#define POLLNVAL PX_POLLNVAL
#undef POLLRDHUP
#define POLLRDHUP PX_POLLRDHUP
#undef EPOLLET
#define EPOLLET PX_EPOLLET
#undef EPOLLONESHOT
#define EPOLLONESHOT PX_EPOLLONESHOT
#undef PROT_NONE
#define PROT_NONE PX_PROT_NONE
#undef PROT_READ
#define PROT_READ PX_PROT_READ
#undef PROT_WRITE
#define PROT_WRITE PX_PROT_WRITE
#undef PROT_EXEC
#define PROT_EXEC PX_PROT_EXEC
#undef MAP_SHARED
#define MAP_SHARED PX_MAP_SHARED
#undef MAP_PRIVATE
#define MAP_PRIVATE PX_MAP_PRIVATE
#undef MAP_FIXED
#define MAP_FIXED PX_MAP_FIXED
#undef MAP_ANONYMOUS
#define MAP_ANONYMOUS PX_MAP_ANONYMOUS
#undef MAP_NORESERVE
#define MAP_NORESERVE PX_MAP_NORESERVE
#undef MADV_DONTNEED
#define MADV_DONTNEED PX_MADV_DONTNEED
#undef SIGHUP
#define SIGHUP PX_SIGHUP
#undef SIGINT
#define SIGINT PX_SIGINT
#undef SIGQUIT
#define SIGQUIT PX_SIGQUIT
#undef SIGILL
#define SIGILL PX_SIGILL
#undef SIGTRAP
#define SIGTRAP PX_SIGTRAP
#undef SIGABRT
#define SIGABRT PX_SIGABRT
#undef SIGBUS
#define SIGBUS PX_SIGBUS
#undef SIGFPE
#define SIGFPE PX_SIGFPE
#undef SIGKILL
#define SIGKILL PX_SIGKILL
#undef SIGUSR1
#define SIGUSR1 PX_SIGUSR1
#undef SIGSEGV
#define SIGSEGV PX_SIGSEGV
#undef SIGUSR2
#define SIGUSR2 PX_SIGUSR2
#undef SIGPIPE
#define SIGPIPE PX_SIGPIPE
#undef SIGALRM
#define SIGALRM PX_SIGALRM
#undef SIGTERM
#define SIGTERM PX_SIGTERM
#undef SIGCHLD
#define SIGCHLD PX_SIGCHLD
#undef SIGCONT
#define SIGCONT PX_SIGCONT
#undef SIGSTOP
#define SIGSTOP PX_SIGSTOP
#undef SIGTSTP
#define SIGTSTP PX_SIGTSTP
#undef SIGTTIN
#define SIGTTIN 21
#undef SIGTTOU
#define SIGTTOU 22
#undef NSIG
#define NSIG PX_NSIG
#undef _SC_NPROCESSORS_CONF
#define _SC_NPROCESSORS_CONF PX_SC_NPROCESSORS_CONF
#undef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_ONLN PX_SC_NPROCESSORS_ONLN
#undef _SC_PAGESIZE
#define _SC_PAGESIZE PX_SC_PAGESIZE
#undef _SC_PHYS_PAGES
#define _SC_PHYS_PAGES PX_SC_PHYS_PAGES
#undef _SC_AVPHYS_PAGES
#define _SC_AVPHYS_PAGES PX_SC_AVPHYS_PAGES
#undef _SC_CLK_TCK
#define _SC_CLK_TCK PX_SC_CLK_TCK

#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec
#undef S_ISREG
#undef S_ISDIR
#undef S_ISCHR
#undef S_ISBLK
#undef S_ISFIFO
#undef S_ISLNK
#undef S_ISSOCK
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#undef S_IRWXU
#undef S_IRUSR
#undef S_IWUSR
#undef S_IXUSR
#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define S_IRWXU 0700
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#undef S_IRWXG
#undef S_IRWXO
#undef S_IRGRP
#undef S_IWGRP
#undef S_IXGRP
#undef S_IROTH
#undef S_IWOTH
#undef S_IXOTH
#define S_IRWXG 070
#define S_IRGRP 040
#define S_IWGRP 020
#define S_IXGRP 010
#define S_IRWXO 07
#define S_IROTH 04
#define S_IWOTH 02
#define S_IXOTH 01
#define UTIME_NOW ((1l << 30) - 1l)
#define UTIME_OMIT ((1l << 30) - 2l)
#undef R_OK
#undef W_OK
#undef X_OK
#undef F_OK
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define FD_CLOEXEC 1
#undef PATH_MAX
#define PATH_MAX 4096
#undef NAME_MAX
#define NAME_MAX 255
#define IOV_MAX 1024

typedef unsigned uid_t, gid_t;
typedef uint16_t sa_family_t;
typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;
#define dev_t uint64_t
#define ino_t uint64_t
#define major(dev) ((unsigned) ((dev) >> 8 & 0xfff))
#define minor(dev) ((unsigned) (((dev) & 0xff) | ((dev) >> 12 & 0xfff00)))
#define makedev(major, minor) ((uint64_t) (((minor) & 0xffu) | ((major) & 0xfffu) << 8 | ((uint64_t) ((minor) & ~0xffu)) << 12))

// Sockets
#define AF_LOCAL AF_UNIX
#define PF_UNSPEC AF_UNSPEC
#define PF_UNIX AF_UNIX
#define PF_LOCAL AF_UNIX
#define PF_INET AF_INET
#define PF_INET6 AF_INET6
#define PF_PACKET AF_PACKET
#define SOMAXCONN 4096
#define SHUT_RD 0
#define SHUT_WR 1
#define SHUT_RDWR 2
#define SCM_RIGHTS 1
#define SO_RCVLOWAT 18
#define SO_SNDLOWAT 19
#define SO_BINDTODEVICE 25
#define MCAST_JOIN_GROUP 42
#define MCAST_LEAVE_GROUP 45
#define IPPROTO_IP 0
#define IPPROTO_ICMP 1
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17
#define IPPROTO_IPV6 41
#define IPPROTO_ICMPV6 58
#define IPPROTO_RAW 255
#define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#define IPV6_DROP_MEMBERSHIP IPV6_LEAVE_GROUP
#define INADDR_ANY 0u
#define INADDR_LOOPBACK 0x7f000001u
#define INADDR_NONE 0xffffffffu
#define INET_ADDRSTRLEN 16
#define INET6_ADDRSTRLEN 46
extern const struct in6_addr px_in6addr_any, px_in6addr_loopback;
#define in6addr_any px_in6addr_any
#define in6addr_loopback px_in6addr_loopback
#define htons(x) __builtin_bswap16(x)
#define ntohs(x) __builtin_bswap16(x)
#define htonl(x) __builtin_bswap32(x)
#define ntohl(x) __builtin_bswap32(x)
#define IN6_IS_ADDR_LOOPBACK(a) (memcmp((a), &in6addr_loopback, 16) == 0)
#define IN6_IS_ADDR_UNSPECIFIED(a) (memcmp((a), &in6addr_any, 16) == 0)
#define IN6_IS_ADDR_V4MAPPED(a) ((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == htonl(0xffff))
#define IN6_IS_ADDR_LINKLOCAL(a) ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_MULTICAST(a) ((a)->s6_addr[0] == 0xff)
#define CMSG_ALIGN(len) (((len) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define CMSG_LEN(len) (sizeof(struct cmsghdr) + (len))
#define CMSG_SPACE(len) (sizeof(struct cmsghdr) + CMSG_ALIGN(len))
#define CMSG_DATA(c) ((unsigned char *) ((struct cmsghdr *) (c) + 1))
#define CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *) (m)->msg_control : NULL)
static inline struct cmsghdr *CMSG_NXTHDR(struct msghdr *m, struct cmsghdr *c) {
    struct cmsghdr *next = (struct cmsghdr *) ((char *) c + CMSG_ALIGN(c->cmsg_len));
    size_t end = (size_t) ((char *) (next + 1) - (char *) m->msg_control);
    return end > m->msg_controllen || (size_t) ((char *) next - (char *) m->msg_control) + next->cmsg_len > m->msg_controllen ? NULL : next;
}
#define IFF_UP 1
#define IFF_BROADCAST 2
#define IFF_DEBUG 4
#define IFF_LOOPBACK 8
#define IFF_POINTOPOINT 16
#define IFF_NOTRAILERS 32
#define IFF_RUNNING 64
#define IFF_NOARP 128
#define IFF_PROMISC 256
#define IFF_ALLMULTI 512
#define IFF_MULTICAST 4096
#define IFNAMSIZ 16
#define IF_NAMESIZE 16
struct ifreq {
    char ifr_name[IFNAMSIZ];
    union { struct sockaddr ifr_addr; int ifr_mtu, ifr_ifindex; short ifr_flags; char pad[24]; };
};
struct rtnl_link_stats {
    uint32_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_errors, tx_errors, rx_dropped, tx_dropped, multicast, collisions,
        rx_length_errors, rx_over_errors, rx_crc_errors, rx_frame_errors, rx_fifo_errors, rx_missed_errors,
        tx_aborted_errors, tx_carrier_errors, tx_fifo_errors, tx_heartbeat_errors, tx_window_errors, rx_compressed, tx_compressed, rx_nohandler;
};
#define ARPHRD_ETHER 1
#define ARPHRD_LOOPBACK 772

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
#define EPOLLIN 1u
#define EPOLLPRI 2u
#define EPOLLOUT 4u
#define EPOLLERR 8u
#define EPOLLHUP 16u
#define EPOLLRDHUP 0x2000u
#define POLLRDNORM 0x40
#define POLLWRNORM 0x100

// ioctl()
#define FIONREAD 0x541b
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define SIOCGIFMTU 0x8921
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };

// Terminals: a console's own settings are not translated; it is no terminal to ish.
typedef unsigned char cc_t;
struct termios { unsigned c_iflag, c_oflag, c_cflag, c_lflag; cc_t c_line, c_cc[32]; };
#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2
#define OPOST 1
#define ONLCR 4
#define OCRNL 010
#define ONOCR 020
#define ONLRET 040
#define INLCR 0100
#define IGNCR 0200
#define ICRNL 0400
#define ISIG 1
#define ICANON 2
#define ECHO 010
#define ECHOE 020
#define ECHOK 040
#define ECHONL 0100
#define NOFLSH 0200
#define ECHOCTL 01000
#define VINTR 0
#define VQUIT 1
#define VERASE 2
#define VKILL 3
#define VEOF 4
#define VTIME 5
#define VMIN 6
#define VSTART 8
#define VSTOP 9
#define VSUSP 10
#define VEOL 11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE 14
#define VLNEXT 15
#define VEOL2 16
static inline int tcgetattr(int fd, struct termios *t) { (void) fd, (void) t; errno = ENOTTY; return -1; }
static inline int tcsetattr(int fd, int how, const struct termios *t) { (void) fd, (void) how, (void) t; errno = ENOTTY; return -1; }
static inline void cfmakeraw(struct termios *t) { (void) t; }

// Threads and signals
#undef PTHREAD_MUTEX_INITIALIZER
#undef PTHREAD_COND_INITIALIZER
#undef PTHREAD_RWLOCK_INITIALIZER
#undef PTHREAD_ONCE_INIT
#define PTHREAD_MUTEX_INITIALIZER {0}
#define PTHREAD_COND_INITIALIZER {0}
#define PTHREAD_RWLOCK_INITIALIZER {0}
#define PTHREAD_ONCE_INIT {0}
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1
#define pthread_cleanup_push(function, argument) { \
    struct px_cleanup px_cleanup_ = {(void (*)(void *)) (function), (argument)}; px_cleanup_push(&px_cleanup_)
#define pthread_cleanup_pop(run) px_cleanup_pop(run); }
#undef SIG_DFL
#undef SIG_IGN
#undef SIG_ERR
#define SIG_DFL ((void (*)(int)) 0)
#define SIG_IGN ((void (*)(int)) 1)
#define SIG_ERR ((void (*)(int)) -1)
#undef SIG_BLOCK
#undef SIG_UNBLOCK
#undef SIG_SETMASK
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2
#define SA_SIGINFO 4
#define SA_ONSTACK 0x08000000
#define SA_RESTART 0x10000000
#define SA_NODEFER 0x40000000
#define SA_RESETHAND 0x80000000
#undef sigemptyset
#undef sigfillset
#undef sigaddset
#undef sigdelset
#undef sigismember
#define sigemptyset(set) (*(set) = 0, 0)
#define sigfillset(set) (*(set) = ~0ull, 0)
#define sigaddset(set, sig) (*(set) |= 1ull << (sig), 0)
#define sigdelset(set, sig) (*(set) &= ~(1ull << (sig)), 0)
#define sigismember(set, sig) ((int) (*(set) >> (sig) & 1))
#define sigprocmask pthread_sigmask
typedef struct { void *ss_sp; int ss_flags; size_t ss_size; } stack_t;
#define SIGSTKSZ 8192
#define SS_DISABLE 2
#undef timegm
#define timegm _mkgmtime
static inline unsigned px_sleep(unsigned seconds) { struct timespec t = {seconds, 0}; return nanosleep(&t, &t) == 0 ? 0 : (unsigned) t.tv_sec; }
#undef sleep
#define sleep px_sleep
static inline int sigaltstack(const stack_t *stack, stack_t *old) { (void) stack, (void) old; return 0; }
typedef volatile int sig_atomic_t;
typedef struct px_ucontext ucontext_t;
#define AT_HWCAP 16
#define getauxval(what) ((what) == AT_HWCAP ? px_hwcap() : 0)
#define HWCAP_SHA512 (1 << 21)
static inline int getloadavg(double *load, int count) { (void) load, (void) count; return -1; }
// Nothing here knows an address's symbol.
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
static inline int dladdr(const void *at, Dl_info *info) { (void) at, (void) info; return 0; }
#define sigjmp_buf jmp_buf
#define sigsetjmp(buf, mask) setjmp(buf)
#define siglongjmp longjmp
static inline unsigned alarm(unsigned seconds) { (void) seconds; return 0; }
int px_sched_yield(void);
#define sched_yield px_sched_yield

#define MAP_FAILED ((void *) -1)
#define MAP_ANON MAP_ANONYMOUS
#define RUSAGE_SELF 0
#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD 1
#undef getpid
#define getpid _getpid
#define getpagesize() 4096
static inline unsigned getuid(void) { return 0; }
static inline unsigned getgid(void) { return 0; }

// What this C library does not have of glibc's
void *px_memmem(const void *hay, size_t hay_size, const void *needle, size_t needle_size);
size_t px_strlcpy(char *to, const char *from, size_t size);
size_t px_strlcat(char *to, const char *from, size_t size);
char *px_strndup(const char *s, size_t size);
#define memmem px_memmem
#define strlcpy px_strlcpy
#define strlcat px_strlcat
#define strndup px_strndup
char *px_strsep(char **rest, const char *between);
#define strsep px_strsep
#define SYS_getrandom 278
static inline int syscall(int number, void *buf, size_t size, unsigned flags) { (void) number, (void) flags; return px_getrandom(buf, size); }
#define LOG_USER 8
static inline void openlog(const char *name, int options, int facility) { (void) name, (void) options, (void) facility; }
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define bzero(p, size) memset((p), 0, (size))
#define strtok_r strtok_s
static inline int backtrace(void **frames, int size) { (void) frames, (void) size; return 0; }
static inline void backtrace_symbols_fd(void *const *frames, int size, int fd) { (void) frames, (void) size, (void) fd; }

// errno values that the C library does not have, or has apart
#undef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN
#undef ENOTSUP
#define ENOTSUP EOPNOTSUPP
#define PX_ERRNO(n) (300 + (n))
#define ENOTBLK PX_ERRNO(15)
#define ECHRNG PX_ERRNO(44)
#define ESOCKTNOSUPPORT PX_ERRNO(94)
#define EPFNOSUPPORT PX_ERRNO(96)
#define ESHUTDOWN PX_ERRNO(108)
#define ETOOMANYREFS PX_ERRNO(109)
#define EHOSTDOWN PX_ERRNO(112)
#define ESTALE PX_ERRNO(116)
#define EREMOTE PX_ERRNO(66)
#define EUSERS PX_ERRNO(87)
#define EDQUOT PX_ERRNO(122)
#define EMULTIHOP PX_ERRNO(72)


// _WIN32 asks for platform/windows in iSH's own sources.
#ifdef PLATFORM_NT_CORE
#undef _WIN32
#endif
#endif
#endif
