#ifndef FS_XNET_INTERNAL_H
#define FS_XNET_INTERNAL_H
// The half of fs/xnet.c that fs/sock.c calls. See fs/xnet.h for what it does.
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/types.h>

struct fd;

// The master switch, read once per connect(). Nothing else of xnet runs for
// a socket while it is false and the socket was never forwarded.
extern atomic_bool xnet_on;

// Set once ish_xnet_follow_file named a file; otherwise one flag load.
extern atomic_bool xnet_following;
int xnet_follow_check(void);
static inline void xnet_follow(void) {
    if (atomic_load_explicit(&xnet_following, memory_order_relaxed))
        xnet_follow_check();
}

// Returned by xnet_connect when connect() should go on as if xnet did not
// exist. Any other value is connect()'s result.
#define XNET_PASS 1

// connect() of an AF_INET/AF_INET6 stream socket with no xnet state yet.
// addr is the host form sockaddr_read() produced.
int xnet_connect(struct fd *sock, const struct sockaddr *addr, socklen_t len);
// connect() again on a socket xnet took (sock->socket.xnet != NULL):
// EALREADY, EISCONN, the error not reported yet, or XNET_PASS after putting
// a fresh socket back for a new attempt, as Linux allows after a failure.
int xnet_reconnect(struct fd *sock);
// Before reading or writing a socket xnet took: 0 to go on, or EAGAIN (not
// connected yet and the call would not block), EINTR, or the connection's
// error, reported once. A blocking call waits for the entry's answer.
int xnet_io_gate(struct fd *sock, bool dontwait);
// SO_ERROR: true and *err set (0 or a negative errno) if xnet answers it.
bool xnet_so_error(struct fd *sock, int *err);
// getpeername/getsockname of a socket xnet took. Return 0 with the address
// in *out (host form), a negative errno, or XNET_PASS to ask the host.
int xnet_getpeername(struct fd *sock, struct sockaddr_storage *out, socklen_t *len);
int xnet_getsockname(struct fd *sock, struct sockaddr_storage *out, socklen_t *len);
// The socket's last reference is going away.
void xnet_release(struct fd *sock);

// UDP of an AF_INET/AF_INET6 datagram socket. The send and receive calls
// take a host msghdr and host flags and behave as sendmsg()/recvmsg() on
// real_fd (a result, or -1 with errno set). They return false when the
// datagram is none of xnet's business: the caller then makes the host call
// it would have made anyway.
//
// Send: whenever the switch is on or sock->socket.xudp is set. Receive: only
// when sock->socket.xudp is set.
bool xnet_udp_sendmsg(struct fd *sock, const struct msghdr *msg, int flags, ssize_t *result);
bool xnet_udp_recvmsg(struct fd *sock, struct msghdr *msg, int flags, ssize_t *result);
// connect() and getpeername() of such a socket: a result, or XNET_PASS.
int xnet_udp_connect(struct fd *sock, const struct sockaddr *addr, socklen_t len);
int xnet_udp_getpeername(struct fd *sock, struct sockaddr_storage *out, socklen_t *len);
void xnet_udp_release(struct fd *sock);
// socket() of an IPv4 ICMP socket the host refused: whether ping is
// forwarded, and the guest may have one for that. The caller then makes a
// host UDP socket and calls xnet_icmp_created() with it.
bool xnet_icmp_possible(void);
void xnet_icmp_created(struct fd *sock);

#endif
