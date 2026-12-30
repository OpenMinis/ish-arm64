// Descriptors of the host's that are not for other programs. An app that links
// the kernel starts programs of its own, from any thread and at any time, and
// they get every descriptor that is not close-on-exec: what the guests have
// open, and the writing end of a pipe, whose reader waits for ever then.
//
// It has nothing to do with the guest's own close-on-exec (O_CLOEXEC_): a
// guest's exec is not one of the host's. For open() there is O_CLOEXEC.
//
// Linux marks them as it makes them. Elsewhere there is a moment in between.
#ifndef UTIL_HOSTFD_H
#define UTIL_HOSTFD_H
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__linux__) && !defined(PLATFORM_NT)
// The C library shows these with _GNU_SOURCE only, which has to come before
// the first header.
int pipe2(int fds[2], int flags);
int accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags);
int dup3(int from, int to, int flags);

static inline int host_pipe(int fds[2]) { return pipe2(fds, O_CLOEXEC); }
static inline int host_socket(int domain, int type, int protocol) { return socket(domain, type | SOCK_CLOEXEC, protocol); }
static inline int host_socketpair(int domain, int type, int protocol, int fds[2]) {
    return socketpair(domain, type | SOCK_CLOEXEC, protocol, fds);
}
static inline int host_accept(int fd, struct sockaddr *addr, socklen_t *len) { return accept4(fd, addr, len, SOCK_CLOEXEC); }
static inline int host_dup(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 0); }
static inline int host_dup2(int from, int to) { return dup3(from, to, O_CLOEXEC); }

#elif defined(_WIN32) || defined(PLATFORM_NT)
// Nothing is inherited there that was not asked for.
static inline int host_pipe(int fds[2]) { return pipe(fds); }
static inline int host_socket(int domain, int type, int protocol) { return socket(domain, type, protocol); }
static inline int host_socketpair(int domain, int type, int protocol, int fds[2]) { return socketpair(domain, type, protocol, fds); }
static inline int host_accept(int fd, struct sockaddr *addr, socklen_t *len) { return accept(fd, addr, len); }
static inline int host_dup(int fd) { return dup(fd); }
static inline int host_dup2(int from, int to) { return dup2(from, to); }

#else
static inline int host_keep(int fd) {
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
static inline int host_pipe(int fds[2]) {
    int err = pipe(fds);
    if (err == 0)
        host_keep(fds[0]), host_keep(fds[1]);
    return err;
}
static inline int host_socket(int domain, int type, int protocol) { return host_keep(socket(domain, type, protocol)); }
static inline int host_socketpair(int domain, int type, int protocol, int fds[2]) {
    int err = socketpair(domain, type, protocol, fds);
    if (err == 0)
        host_keep(fds[0]), host_keep(fds[1]);
    return err;
}
static inline int host_accept(int fd, struct sockaddr *addr, socklen_t *len) { return host_keep(accept(fd, addr, len)); }
static inline int host_dup(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 0); }
static inline int host_dup2(int from, int to) { return host_keep(dup2(from, to)); }
#endif

#endif
