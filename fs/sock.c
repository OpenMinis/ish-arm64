#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#if !defined(_WIN32)
#include <ifaddrs.h>
#endif
#include <net/if.h>
#if defined(_WIN32)
#elif defined(__APPLE__)
#include <net/if_dl.h>
#else
#include <netpacket/packet.h>
#include <sys/ioctl.h>
#endif
#include "kernel/calls.h"
#include "kernel/ns.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/real.h"

// TRACE() in this file routes to the `verbose` channel (debug.h's default),
// i.e. compiled out unless DEBUG_verbose is set.
#define DEFAULT_CHANNEL verbose
#include "fs/sock.h"
#include "fs/vsock.h"
#include "fs/netlink.h"
#include "fs/xnet_internal.h"
#include "fs/netpolicy.h"
#include "kernel/cgroup.h"
#include "kernel/ns.h"
#include "fs/netns.h"
#include "debug.h"
#include "util/hostfd.h"

#define SOCKET_TYPE_MASK 0xf

const struct fd_ops socket_fdops;

// ---------------------------------------------------------------------------
// AF_NETLINK stub -- the socket half. fs/netlink.c is the other half: it
// turns a request into reply datagrams.
//
// Darwin has no AF_NETLINK and there is no Linux network stack under the
// guest, so nothing is forwarded. A netlink fd is a host socketpair whose
// far end this file writes replies into, which gives poll/epoll/close and
// refcounting for free. The rules it keeps:
//
//   * Every request is answered when it is SENT -- by write(), writev(),
//     send(), sendto() or sendmsg() alike -- so a reply is already queued by
//     the time the guest reads. (The stub used to answer only sendto and
//     sendmsg: busybox `ip` sends with write() and then waited for ever.)
//   * What the host can tell us is real: RTM_GETLINK and RTM_GETADDR come
//     from getifaddrs(). What it cannot (routes, rules, neighbours, any
//     change, any protocol but NETLINK_ROUTE) is refused with NLMSG_ERROR at
//     once. Nothing is left unanswered.
//   * A read never blocks without bound. MSG_PEEK, MSG_TRUNC, MSG_DONTWAIT
//     and O_NONBLOCK mean what they mean on Linux; an empty queue is EAGAIN
//     for a non-blocking reader, and a blocking reader waits in bounded
//     polls so a guest signal always gets through. A socket bound to
//     multicast groups (ip monitor, Go's netmon) waits the same way: no
//     event is ever delivered, exactly as on a Linux box where nothing
//     changes.
//
// On by default; ISH_NETLINK_STUB=0 disables it at runtime (AF_NETLINK is
// then EAFNOSUPPORT). ISH_NETLINK_ROUTE=empty answers a route dump with an
// empty dump instead of EOPNOTSUPP.
// ---------------------------------------------------------------------------

#define AF_NETLINK_ 16
#define NETLINK_ROUTE_ 0
#define NETLINK_AUDIT_ 9

// nlmsghdr, as the guest (Linux/arm64) sees it. Same layout on all Linux
// arches: 16 bytes, 4-byte aligned.
struct nlmsghdr_ {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
#define NLMSG_NOOP_  1
#define NLMSG_ERROR_ 2
#define NLMSG_DONE_  3
#define NLMSG_ALIGN_(len) (((len) + 3) & ~3u)

// sockaddr_nl as the guest sees it (12 bytes on all Linux arches).
struct sockaddr_nl_ {
    uint16_t nl_family;
    uint16_t nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};

bool ish_netlink_stub_enabled(void) {
    static int cached = -1;
    if (cached == -1) {
        // Built in and on by default (tailscale / tsnet die at startup on
        // EAFNOSUPPORT otherwise); ISH_NETLINK_STUB=0 turns it off.
        const char *v = getenv("ISH_NETLINK_STUB");
        cached = (v != NULL && v[0] == '0') ? 0 : 1;
    }
    return cached == 1;
}

// One line per kind of event for the life of the process, not one per call:
// the stub sits on paths Go programs hit in a loop.
static void netlink_stub_log_once(int *flag, const char *what, unsigned type, unsigned seq) {
    if (__sync_bool_compare_and_swap(flag, 0, 1))
        printk("NETLINK_STUB %s (pid=%d comm=%s type=%u seq=%u; logged once)\n",
               what, current->pid, current->comm, type, seq);
}

struct netlink_emit_ctx {
    struct fd *fd;
    bool overflow;
    bool refused;
    unsigned count;
};

// Queue one reply datagram into the socketpair. The far end is
// non-blocking: a full queue is recorded, never waited on.
static int netlink_stub_emit(void *opaque, const void *dgram, size_t len) {
    struct netlink_emit_ctx *ctx = opaque;
    int peer = ctx->fd->socket.netlink_peer_fd;
    if (peer < 0)
        return _EINVAL;
    if (len >= 20 && ((const struct nlmsghdr_ *) dgram)->nlmsg_type == NLMSG_ERROR_ &&
            ((const int32_t *) dgram)[4] != 0)
        ctx->refused = true;
    for (;;) {
        ssize_t w = send(peer, dgram, len, MSG_DONTWAIT);
        if (w >= 0) {
            ctx->count++;
            return 0;
        }
        if (errno == EINTR)
            continue;
        ctx->overflow = true;
        return _ENOBUFS;
    }
}

// A netlink socket has a port of its own among those of its protocol in its
// network. bind() that names none, connect() and the first message give it the
// number of the process, or when that is taken one far from any process.
static lock_t netlink_lock = LOCK_INITIALIZER;
static struct list netlink_ports = {&netlink_ports, &netlink_ports};

static bool netlink_take(struct fd *sock, uint32_t port) {
    struct fd *other;
    list_for_each_entry(&netlink_ports, other, socket.netlink_ports) {
        if (other->socket.netlink_port == port && other->socket.protocol == sock->socket.protocol && other->socket.net == sock->socket.net)
            return false;
    }
    sock->socket.netlink_port = port;
    list_add(&netlink_ports, &sock->socket.netlink_ports);
    return true;
}
static void netlink_autobind(struct fd *sock) {
    lock(&netlink_lock);
    uint32_t port = pid_nr(current->tgid);
    static uint32_t next = -4096;
    while (sock->socket.netlink_port == 0 && !netlink_take(sock, port)) {
        if (--next < 1u << 31)
            next = -4097;
        port = next;
    }
    unlock(&netlink_lock);
}
static int netlink_bind(struct fd *sock, addr_t addr, dword_t len) {
    struct sockaddr_nl_ nl;
    if (len < sizeof(nl))
        return _EINVAL;
    if (user_get(addr, nl))
        return _EFAULT;
    if (nl.nl_family != AF_NETLINK_)
        return _EINVAL;
    int err = 0;
    lock(&netlink_lock);
    if (sock->socket.netlink_port != 0)
        err = nl.nl_pid == sock->socket.netlink_port ? 0 : _EINVAL;
    else if (nl.nl_pid != 0 && !netlink_take(sock, nl.nl_pid))
        err = _EADDRINUSE;
    unlock(&netlink_lock);
    if (err < 0)
        return err;
    netlink_autobind(sock);
    // Remembered for the log only: no event is ever multicast, so a subscribed
    // reader simply waits (in bounded polls, see netlink_stub_dequeue).
    sock->socket.netlink_groups = nl.nl_groups;
    return 0;
}
static int netlink_connect(struct fd *sock, addr_t addr, dword_t len) {
    struct sockaddr_nl_ nl;
    if (len < sizeof(nl.nl_family))
        return _EINVAL;
    if (user_get(addr, nl.nl_family))
        return _EFAULT;
    if (nl.nl_family == PF_UNSPEC)
        return 0;
    if (nl.nl_family != AF_NETLINK_ || len < sizeof(nl))
        return _EINVAL;
    netlink_autobind(sock);
    return 0;
}
static void netlink_closed(struct fd *sock) {
    lock(&netlink_lock);
    if (sock->socket.netlink_port != 0)
        list_remove(&sock->socket.netlink_ports);
    unlock(&netlink_lock);
}

// Answer a request the guest just sent (by whatever syscall). Returns
// req_len: as on Linux, sending a request succeeds whatever its answer is.
static int netlink_stub_reply(struct fd *fd, const void *req, size_t req_len) {
    static int logged_answer, logged_refuse, logged_overflow;
    netlink_autobind(fd);
    struct netlink_emit_ctx ctx = {.fd = fd};
    struct netlink_stub_req last = {0};
    netlink_stub_answer(fd->socket.protocol, req, req_len, netlink_stub_emit, &ctx, &last);

    lock(&fd->lock);
    // A dump that did not fit the queue still has to end: the reader is
    // owed an NLMSG_DONE, handed over when it finds the queue empty.
    fd->socket.netlink_owe_done = ctx.overflow && last.valid;
    fd->socket.netlink_owe_seq = last.seq;
    unlock(&fd->lock);

    if (ctx.overflow)
        netlink_stub_log_once(&logged_overflow, "reply queue full, dump cut short", last.type, last.seq);
    else if (ctx.refused)
        netlink_stub_log_once(&logged_refuse, "request refused with NLMSG_ERROR (not available on this host)", last.type, last.seq);
    else if (ctx.count > 0)
        netlink_stub_log_once(&logged_answer, "answered from the host's interfaces", last.type, last.seq);
    TRACE("NETLINK_STUB request type=%u seq=%u flags=%#x -> %u datagram(s)%s%s\n",
          last.type, last.seq, last.flags, ctx.count,
          ctx.refused ? " (refused)" : "", ctx.overflow ? " (queue full)" : "");
    return (int) req_len;
}


// [STAGE-0 PROBE] sendmsg/recvmsg on a netlink fd. Go's netlinkrib uses
// sendmsg/recvmsg (not send/recv) and passes a sockaddr_nl as msg_name, which
// the generic path rejects in sockaddr_read() -> EINVAL. These two shims
// bypass sockaddr handling entirely and move payload only.
// The guest's struct iovec: pointer-sized base and len.
#ifdef GUEST_64BIT
typedef struct iovec64_ guest_iovec_t;
#else
typedef struct iovec_ guest_iovec_t;
#endif

static int netlink_stub_sendmsg(struct fd *sock, addr_t msghdr_addr) {
    addr_t iov_addr; uint64_t iovlen;
#ifdef GUEST_64BIT
    struct msghdr64_ m;
    if (user_get(msghdr_addr, m)) return _EFAULT;
    iov_addr = (addr_t) m.msg_iov; iovlen = m.msg_iovlen;
#else
    struct msghdr_ m;
    if (user_get(msghdr_addr, m)) return _EFAULT;
    iov_addr = m.msg_iov; iovlen = m.msg_iovlen;
#endif
    char req[4096]; size_t total = 0;
    for (uint64_t i = 0; i < iovlen && total < sizeof(req); i++) {
        guest_iovec_t iv;
        if (user_get(iov_addr + i * sizeof(iv), iv)) return _EFAULT;
        size_t n = (size_t) iv.len;
        if (n > sizeof(req) - total) n = sizeof(req) - total;
        if (n && user_read((addr_t) iv.base, req + total, n)) return _EFAULT;
        total += n;
    }
    int r = netlink_stub_reply(sock, req, total);
    return r < 0 ? r : (int) total;
}

static int64_t monotonic_ms(void);

// How much of a receive is served from the stack rather than the heap.
#define SOCK_BOUNCE_STACK 2048

// The host fd's O_NONBLOCK, from the cache in struct fd. A receive asks for
// it on every call to decide whether it may wait; reading it with fcntl each
// time doubled the cost of a receive that had data waiting (one host syscall
// for the fcntl, one for the recv).
static bool sock_host_nonblock(struct fd *sock) {
    signed char cached = __atomic_load_n(&sock->host_nonblock_cache, __ATOMIC_RELAXED);
    if (cached >= 0)
        return cached != 0;
    int fl = fcntl(sock->real_fd, F_GETFL, 0);
    bool nonblock = fl >= 0 && (fl & O_NONBLOCK);
    __atomic_store_n(&sock->host_nonblock_cache, (signed char) (nonblock ? 1 : 0), __ATOMIC_RELAXED);
    return nonblock;
}

// Take (or with MSG_PEEK_, look at) the next reply datagram. Returns its
// full length, which may exceed `cap`, or a negative errno. Never blocks
// without bound:
//   * a queued datagram is returned at once;
//   * an empty queue with a dump still owed its end yields that NLMSG_DONE;
//   * an empty queue is _EAGAIN for a non-blocking reader;
//   * a blocking reader waits in 1 s polls, checking for guest signals
//     between them (_EINTR), until something is queued or SO_RCVTIMEO runs
//     out.
// A reply is for the port of the socket: who gets it looks whether it is. One
// message to a datagram.
static ssize_t netlink_to_port(struct fd *sock, char *buf, ssize_t n) {
    uint32_t port = sock->socket.netlink_port;
    if (port != 0 && n >= (ssize_t) sizeof(struct nlmsghdr_))
        memcpy(buf + offsetof(struct nlmsghdr_, nlmsg_pid), &port, sizeof(port));
    return n;
}

static ssize_t netlink_stub_dequeue(struct fd *sock, int guest_flags, char *buf, size_t cap) {
    static int logged_owed, logged_wait;
    int host_flags = MSG_DONTWAIT | ((guest_flags & MSG_PEEK_) ? MSG_PEEK : 0);
    bool nonblock = (guest_flags & MSG_DONTWAIT_) || (sock->flags & O_NONBLOCK_) ||
                    sock_host_nonblock(sock);
    long timeout_ms = sock->socket.netlink_rcvtimeo_ms;
    int64_t start_ms = monotonic_ms();
    for (;;) {
        ssize_t n = recv(sock->real_fd, buf, cap, host_flags);
        if (n >= 0)
            return netlink_to_port(sock, buf, n);
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return errno_map();

        lock(&sock->lock);
        bool owed = sock->socket.netlink_owe_done;
        uint32_t seq = sock->socket.netlink_owe_seq;
        if (owed && !(guest_flags & MSG_PEEK_))
            sock->socket.netlink_owe_done = false;
        unlock(&sock->lock);
        if (owed && cap >= 20) {
            netlink_stub_log_once(&logged_owed, "empty queue with a dump unfinished: NLMSG_DONE synthesized", NLMSG_DONE_, seq);
            return netlink_to_port(sock, buf, netlink_stub_done(buf, seq));
        }
        if (nonblock)
            return _EAGAIN;

        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            bool pending = !!(current->pending & ~current->blocked);
            unlock(&current->sighand->lock);
            if (pending)
                return _EINTR;
        }
        int64_t waited = monotonic_ms() - start_ms;
        if (timeout_ms > 0 && waited >= timeout_ms)
            return _EAGAIN;
        if (waited >= 3000)
            netlink_stub_log_once(&logged_wait, "blocking read with nothing queued for 3s (no event is ever delivered)",
                                  0, sock->socket.netlink_groups);
        int poll_ms = 1000;
        if (timeout_ms > 0 && timeout_ms - waited < poll_ms)
            poll_ms = (int) (timeout_ms - waited);
        struct pollfd pfd = {.fd = sock->real_fd, .events = POLLIN};
        current->blocking = true;
        poll(&pfd, 1, poll_ms);
        current->blocking = false;
    }
}

static int netlink_stub_recvmsg(struct fd *sock, addr_t msghdr_addr, int flags) {
    addr_t iov_addr, name_addr; uint64_t iovlen; uint32_t namelen;
#ifdef GUEST_64BIT
    struct msghdr64_ m;
    if (user_get(msghdr_addr, m)) return _EFAULT;
    iov_addr = (addr_t) m.msg_iov; iovlen = m.msg_iovlen;
    name_addr = (addr_t) m.msg_name; namelen = m.msg_namelen;
#else
    struct msghdr_ m;
    if (user_get(msghdr_addr, m)) return _EFAULT;
    iov_addr = m.msg_iov; iovlen = m.msg_iovlen;
    name_addr = m.msg_name; namelen = m.msg_namelen;
#endif
    char buf[NETLINK_STUB_DGRAM_MAX * 2];
    ssize_t n = netlink_stub_dequeue(sock, flags, buf, sizeof(buf));
    if (n < 0) return (int) n;
    size_t have_total = (size_t) n < sizeof(buf) ? (size_t) n : sizeof(buf);

    size_t off = 0;
    for (uint64_t i = 0; i < iovlen && off < have_total; i++) {
        guest_iovec_t iv;
        if (user_get(iov_addr + i * sizeof(iv), iv)) return _EFAULT;
        size_t want = (size_t) iv.len, have = have_total - off;
        if (want > have) want = have;
        if (want && user_write((addr_t) iv.base, buf + off, want)) return _EFAULT;
        off += want;
    }
    if (name_addr != 0 && namelen >= sizeof(struct sockaddr_nl_)) {
        struct sockaddr_nl_ nl = { .nl_family = AF_NETLINK_, .nl_pad = 0,
                                   .nl_pid = 0, .nl_groups = 0 };
        if (user_write(name_addr, &nl, sizeof(nl))) return _EFAULT;
        m.msg_namelen = sizeof(nl);
    } else {
        m.msg_namelen = 0;
    }
    // Written back as Linux does: who it came from, no ancillary data, and
    // MSG_TRUNC when the datagram did not fit.
    m.msg_controllen = 0;
    m.msg_flags = off < (size_t) n ? MSG_TRUNC_ : 0;
    if (user_put(msghdr_addr, m)) return _EFAULT;
    TRACE("NETLINK_STUB recvmsg flags=%#x -> %zd bytes (%zu copied)\n", flags, n, off);
    // With MSG_TRUNC the caller asks for the real length of the datagram.
    return (flags & MSG_TRUNC_) ? (int) n : (int) off;
}

static fd_t netlink_stub_socket(dword_t type, dword_t protocol) {
    int sv[2];
    if (host_socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0)
        return errno_map();
    struct fd *fd = adhoc_fd_create(&socket_fdops);
    if (fd == NULL) {
        close(sv[0]);
        close(sv[1]);
        return _ENOMEM;
    }
    fd->stat.mode = S_IFSOCK | 0666;
    fd->real_fd = sv[0];
    fd->socket.domain = AF_NETLINK_;
    fd->socket.type = type & SOCKET_TYPE_MASK;
    fd->socket.protocol = protocol;
    fd->socket.netlink_peer_fd = sv[1];
    fd->socket.netlink_groups = 0;
    fd->socket.netlink_port = 0;
    fd->socket.netlink_owe_done = false;
    fd->socket.netlink_owe_seq = 0;
    fd->socket.netlink_rcvtimeo_ms = 0;
    netns_created(fd);
    // A full link + address dump is queued in one go, one message per
    // datagram, and a host AF_UNIX datagram socket holds only a few
    // kilobytes by default. Give the queue room; if the host refuses, the
    // dump is cut short and ended properly (netlink_owe_done).
    int space = 512 * 1024;
    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &space, sizeof(space));
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &space, sizeof(space));
    TRACE("NETLINK_STUB socket(AF_NETLINK, %d, %d) -> stub fd\n", type, protocol);
    // [T-ish-host-fd-double-close] A failed f_install() has closed fd, and
    // sock_close() with it both sv[0] (real_fd) and sv[1] (netlink_peer_fd).
    return f_install(fd, type & ~SOCKET_TYPE_MASK);
}

static bool fd_is_netlink_stub(struct fd *fd) {
    return fd != NULL && fd->ops == &socket_fdops &&
           fd->socket.domain == AF_NETLINK_;
}

static lock_t peer_lock = LOCK_INITIALIZER;
// AF_LOCAL stream peers find each other through a token connect() writes
// ahead of the data and accept() reads back. connect() must not wait for that
// accept(): Linux completes it on the listener's backlog alone, and a server
// that serves one connection at a time (officecli's resident mode) deadlocked
// with a client stuck in connect(). Tokens rather than fd pointers, so an
// accept() after the client closed finds nothing instead of a freed fd.
static struct list unix_pending_connects = {&unix_pending_connects, &unix_pending_connects};
static uint64_t unix_next_token;

// Wait (peer_lock held) until accept() has paired a socket whose connect()
// is still pending, for the few users that need the peer itself.
// The other side may never call accept(): a signal ends the wait, and so does
// a socket that has nobody at its other end any more.
static int unix_wait_for_peer(struct fd *sock) {
    while (sock->socket.unix_peer == NULL && sock->socket.unix_connect_token != 0) {
        struct timespec look = {.tv_nsec = 100000000};
        int err = wait_for(&sock->socket.unix_got_peer, &peer_lock, &look);
        if (err == _EINTR)
            return err;
        struct pollfd end = {.fd = sock->real_fd, .events = POLLIN | POLLOUT};
        if (err == _ETIMEDOUT && poll(&end, 1, 0) > 0 && end.revents & (POLLHUP | POLLERR | POLLNVAL))
            break;
    }
    return 0;
}
// With peer_lock held: this one is tied to no other, nor waits to be.
static void unix_forget_peer(struct fd *sock) {
    if (sock->socket.unix_peer != NULL)
        sock->socket.unix_peer->socket.unix_peer = NULL;
    sock->socket.unix_peer = NULL;
    if (sock->socket.unix_connect_token != 0)
        list_remove(&sock->socket.unix_pending);
    sock->socket.unix_connect_token = 0;
}

// [T-ish-host-fd-double-close] Owns sock_fd from here on: on any failure it is
// already closed (f_install() closes the fd it could not install, and with it
// real_fd). Callers used to close() it again, which closes whatever the app
// opened under that number in between.
static struct fd *sock_fd_new(int sock_fd, int domain, int type, int protocol) {
    struct fd *fd = adhoc_fd_create(&socket_fdops);
    if (fd == NULL) {
        close(sock_fd);
        return NULL;
    }
    fd->stat.mode = S_IFSOCK | 0666;
    fd->real_fd = sock_fd;
    fd->socket.domain = domain;
    fd->socket.type = type & SOCKET_TYPE_MASK;
    fd->socket.protocol = protocol;
    fd->socket.netlink_peer_fd = -1; // [STAGE-0 PROBE] only netlink sets this
    fd->socket.policy_receives = false;
    fd->socket.mark = 0;
    fd->socket.redirects = NULL;
    if (domain == AF_LOCAL_) {
        cond_init(&fd->socket.unix_got_peer);
        list_init(&fd->socket.unix_scm);
    }
    netns_created(fd);
    fd->socket.vsock = domain == AF_VSOCK_ ? vsock_new() : NULL;
    if (domain == AF_VSOCK_ && fd->socket.vsock == NULL) {
        fd_close(fd);
        return NULL;
    }
    return fd;
}
static fd_t sock_fd_create(int sock_fd, int domain, int type, int protocol) {
    struct fd *fd = sock_fd_new(sock_fd, domain, type, protocol);
    return fd == NULL ? _ENOMEM : f_install(fd, type & ~SOCKET_TYPE_MASK);
}

int_t sys_socket(dword_t domain, dword_t type, dword_t protocol) {
    STRACE("socket(%d, %d, %d)", domain, type, protocol);
    // [STAGE-0 PROBE] AF_NETLINK has no host equivalent (Darwin uses PF_ROUTE),
    // so it never reaches sock_family_to_real -- it is served entirely by the
    // stub above. On unless ISH_NETLINK_STUB=0.
    // As a kernel built without auditing: a program that could open this one
    // took the refusal of its record for a failure (PAM, so su and login).
    if (domain == AF_NETLINK_ && protocol == NETLINK_AUDIT_)
        return _EPROTONOSUPPORT;
    if (domain == AF_NETLINK_ && ish_netlink_stub_enabled())
        return netlink_stub_socket(type, protocol);
    if (domain == AF_VSOCK_) {
        if (protocol != 0 && protocol != AF_VSOCK_)
            return _EPROTONOSUPPORT;
        if ((type & SOCKET_TYPE_MASK) != SOCK_STREAM_)
            return _ESOCKTNOSUPPORT;
        // Until it listens or is connected, a socket that is neither: any call
        // for data fails.
        int sock = host_socket(AF_UNIX, SOCK_STREAM, 0);
        return sock < 0 ? errno_map() : sock_fd_create(sock, domain, type, protocol);
    }
    int real_domain = sock_family_to_real(domain);
    if (real_domain < 0)
        return _EAFNOSUPPORT;
    int real_type = sock_type_to_real(type, protocol);
    if (real_type < 0)
        return _EINVAL;

    // this hack makes mtr work
    if (type == SOCK_RAW_ && protocol == IPPROTO_RAW)
        protocol = IPPROTO_ICMP;

#if defined(__linux__)
    // Darwin's ICMP datagram sockets give what a raw one does, header and all;
    // Linux's take the header off and put in an id of their own, so ping saw
    // no reply. A raw one then, or the refusal that has ping ask for the other.
    if ((type & SOCKET_TYPE_MASK) == SOCK_RAW_ && domain == AF_INET_ && protocol == IPPROTO_ICMP &&
            !xnet_icmp_possible()) {
        int raw = host_socket(AF_INET, SOCK_RAW, protocol);
        return raw < 0 ? errno_map() : sock_fd_create(raw, domain, type, protocol);
    }
#endif
    int sock = host_socket(real_domain, real_type, protocol);
    if (sock < 0 && domain == AF_INET_ && protocol == IPPROTO_ICMP && xnet_icmp_possible()) {
        // This host lets nobody have one (Linux's ping_group_range), but ping
        // may go through the entry, which needs only UDP (fs/xnet.h).
        sock = host_socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0)
            return errno_map();
        fd_t f = sock_fd_create(sock, domain, type, protocol);
        if (f >= 0) {
            struct fd *fd = f_get_retained(f);
            if (fd != NULL) {
                xnet_icmp_created(fd);
                fd_close(fd);
            }
        }
        return f;
    }
    if (sock < 0)
        return errno_map();

#if defined(__APPLE__) || defined(_WIN32)
    // (type carries SOCK_CLOEXEC/SOCK_NONBLOCK too)
    if (domain == AF_INET_ && (type & SOCKET_TYPE_MASK) == SOCK_DGRAM_) {
        // in some cases, such as ICMP, datagram sockets on mac can default to
        // including the IP header like raw sockets
        int one = 1;
        setsockopt(sock, IPPROTO_IP, IP_STRIPHDR, &one, sizeof(one));
    }
#endif

    return sock_fd_create(sock, domain, type, protocol);
}

static void inode_release_if_exist(struct inode_data *inode) {
    if (inode != NULL)
        inode_release(inode);
}

// With a reference: for FD_HELD.
static struct fd *sock_getfd(fd_t sock_fd) {
    struct fd *sock = f_get_retained(sock_fd);
    if (sock != NULL && sock->ops != &socket_fdops) {
        fd_close(sock);
        return NULL;
    }
    return sock;
}

// Whether fs/xnet.c looks at this socket's datagrams: an IPv4/IPv6 datagram
// socket while the switch is on, or one that already sent through the
// entry's relay. Otherwise one flag load and the socket's own host calls.
static inline bool sock_xudp_send(struct fd *sock) {
    if (netns_apart(sock))
        return false;
    if ((sock->socket.type != SOCK_DGRAM_ &&
            !(sock->socket.type == SOCK_RAW_ && sock->socket.protocol == IPPROTO_ICMP)) ||
            (sock->socket.domain != AF_INET_ && sock->socket.domain != AF_INET6_))
        return false;
    xnet_follow();
    return (atomic_load_explicit(&xnet_on, memory_order_relaxed) ||
             __atomic_load_n(&sock->socket.xudp, __ATOMIC_ACQUIRE) != NULL);
}

// Datagrams in a network of its own (fs/netns.h): only from who is in there,
// with the address they have there. msg_name may be absent.
static ssize_t sock_apart_recvmsg(struct fd *sock, struct msghdr *msg, int flags) {
    void *name = msg->msg_name;
    const socklen_t room = name != NULL ? msg->msg_namelen : 0;
    const size_t control = msg->msg_controllen;
    for (;;) {
        struct sockaddr_storage from;
        msg->msg_name = &from;
        msg->msg_namelen = sizeof(from);
        msg->msg_controllen = control;
        ssize_t res = recvmsg(sock->real_fd, msg, flags);
        socklen_t len = msg->msg_namelen;
        msg->msg_name = name;
        msg->msg_namelen = room;
        if (res < 0) {
            msg->msg_controllen = control;      // the caller waits, and asks again
            return res;
        }
        if (len > 0 && !netns_from(sock, &from, &len)) {
            char byte;
            if (flags & MSG_PEEK)               // it is still there
                recv(sock->real_fd, &byte, 1, MSG_DONTWAIT);
            continue;
        }
        if (name != NULL)
            memcpy(name, &from, room < len ? room : len);
        msg->msg_namelen = len;
        return res;
    }
}

// Destination policy (fs/netpolicy.h): the app's rule table decides whether
// this connect / send / bind / join may go ahead, and where to, and who may
// connect or send here. While the policy is off this is one atomic load. 0 to go
// on, or EPERM or what the app says.
static int sock_policy_addr(struct fd *sock, int op, int family, void *addr, uint16_t *port, bool *redirected) {
    struct ish_netpolicy_query q = {.op = op, .family = family, .port = port != NULL ? ntohs(*port) : 0};
    const size_t size = family == 4 ? 4 : 16;
    memcpy(q.addr, addr, size);
    if (sock->socket.type == SOCK_STREAM_)
        q.proto = ISH_NETPOL_PROTO_TCP;
    else if (sock->socket.type == SOCK_DGRAM_ &&
            (sock->socket.protocol == 0 || sock->socket.protocol == IPPROTO_UDP))
        q.proto = ISH_NETPOL_PROTO_UDP;
    else
        q.proto = ISH_NETPOL_PROTO_OTHER;
    q.tgid = current->tgid;
    q.process = (uint64_t) (uintptr_t) current->group;
    memcpy(q.comm, current->comm, sizeof(q.comm));
    q.uid = current->euid;
    q.mark = __atomic_load_n(&sock->socket.mark, __ATOMIC_RELAXED);
    q.netns = ns_current(NS_NET)->number;
    q.host_fd = sock->real_fd;
    char cgroup[MAX_PATH] = "/";
    if (current->cgroup != NULL) {
        struct cgroup *group = cgroup_of(current);
        if (cgroup_path(group, &cgroup_root, cgroup, sizeof(cgroup)) < 0)
            strcpy(cgroup, "/");
        cgroup_release(group);
    }
    q.cgroup = cgroup;
    int err = ish_netpolicy_decide(&q);
    if (err == 0 && q.redirect && redirected != NULL) {
        memcpy(addr, q.to_addr, size);
        *port = htons(q.to_port);
        *redirected = true;
    }
    return err;
}

struct sock_redirects {
    unsigned next;
    struct { struct sockaddr_in6 meant, sent; } last[8];    // or sockaddr_in
};
static socklen_t inet_size(const void *addr) {
    int family = ((const struct sockaddr *) addr)->sa_family;
    return family == AF_INET ? sizeof(struct sockaddr_in) : family == AF_INET6 ? sizeof(struct sockaddr_in6) : 0;
}
static bool same_place(const void *a, const void *b) {
    if (((const struct sockaddr *) a)->sa_family != ((const struct sockaddr *) b)->sa_family)
        return false;
    if (((const struct sockaddr *) a)->sa_family == AF_INET) {
        const struct sockaddr_in *x = a, *y = b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *x = a, *y = b;
    return x->sin6_port == y->sin6_port && memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
}
static int sock_redirected(struct fd *sock, const void *meant, const void *sent) {
    if (same_place(meant, sent))
        return 0;
    lock(&sock->lock);
    struct sock_redirects *redirects = sock->socket.redirects;
    if (redirects == NULL)
        redirects = calloc(1, sizeof(*redirects));
    if (redirects != NULL) {
        unsigned i = 0;
        while (i < 8 && !(redirects->last[i].sent.sin6_family != 0 && same_place(&redirects->last[i].sent, sent)))
            i++;
        if (i == 8)
            i = redirects->next++ % 8;
        memcpy(&redirects->last[i].meant, meant, inet_size(meant));
        memcpy(&redirects->last[i].sent, sent, inet_size(sent));
        __atomic_store_n(&sock->socket.redirects, redirects, __ATOMIC_RELEASE);
    }
    unlock(&sock->lock);
    return redirects == NULL ? _ENOMEM : 0;
}
// Who answers from elsewhere has the address that the guest gave. *len is the
// address's, which stays as it is: the family does.
static void sock_restore_peer(struct fd *sock, void *addr, socklen_t len) {
    if (__atomic_load_n(&sock->socket.redirects, __ATOMIC_ACQUIRE) == NULL || len < sizeof(struct sockaddr_in) || len < inet_size(addr) || inet_size(addr) == 0)
        return;
    lock(&sock->lock);
    for (int i = 0; i < 8; i++) {
        if (sock->socket.redirects->last[i].sent.sin6_family != 0 && same_place(&sock->socket.redirects->last[i].sent, addr)) {
            memcpy(addr, &sock->socket.redirects->last[i].meant, inet_size(addr));
            break;
        }
    }
    unlock(&sock->lock);
}

// The same for a host sockaddr as sockaddr_read() leaves it, which it may change.
// Anything that is not IPv4 or IPv6 (AF_LOCAL) is not the policy's business.
static int sock_policy(struct fd *sock, int op, void *host_sockaddr) {
    if (!ish_netpolicy_on() || inet_size(host_sockaddr) == 0)
        return 0;
    struct sockaddr_in6 meant;
    memcpy(&meant, host_sockaddr, inet_size(host_sockaddr));
    bool redirected = false;
    int err;
    if (((struct sockaddr *) host_sockaddr)->sa_family == AF_INET) {
        struct sockaddr_in *in = host_sockaddr;
        err = sock_policy_addr(sock, op, 4, &in->sin_addr, &in->sin_port, &redirected);
    } else {
        struct sockaddr_in6 *in6 = host_sockaddr;
        err = sock_policy_addr(sock, op, 6, &in6->sin6_addr, &in6->sin6_port, &redirected);
    }
    return err == 0 && redirected ? sock_redirected(sock, &meant, host_sockaddr) : err;
}
static int sock_policy_join(struct fd *sock, int family, const void *group) {
    if (netns_apart(sock))
        return _ENODEV;
    uint8_t addr[16];
    memcpy(addr, group, family == 4 ? 4 : 16);
    return sock_policy_addr(sock, ISH_NETPOL_OP_JOIN, family, addr, NULL, NULL);
}

// Whether it matters who a datagram is from: they are looked at, or what was sent
// went elsewhere.
static inline bool sock_filters_datagrams(struct fd *sock) {
    return sock->socket.type == SOCK_DGRAM_ && (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_) &&
        ((sock->socket.policy_receives && ish_netpolicy_on()) || __atomic_load_n(&sock->socket.redirects, __ATOMIC_ACQUIRE) != NULL);
}

// Receiving goes through fs/xnet.c only once the socket has used the relay.
static ssize_t sock_plain_recvmsg(struct fd *sock, struct msghdr *msg, int flags) {
    if (sock->socket.type != SOCK_STREAM_ && netns_apart(sock))
        return sock_apart_recvmsg(sock, msg, flags);
    if (__atomic_load_n(&sock->socket.xudp, __ATOMIC_ACQUIRE) != NULL) {
        ssize_t res;
        if (xnet_udp_recvmsg(sock, msg, flags, &res))
            return res;
    }
    return recvmsg(sock->real_fd, msg, flags);
}

// msg_name and msg_namelen work as in recvmsg(), and may be absent.
static ssize_t sock_host_recvmsg(struct fd *sock, struct msghdr *msg, int flags) {
    if (!sock_filters_datagrams(sock))
        return sock_plain_recvmsg(sock, msg, flags);
    void *name = msg->msg_name;
    const socklen_t room = name != NULL ? msg->msg_namelen : 0;
    const size_t control = msg->msg_controllen;
    for (;;) {
        struct sockaddr_storage from;
        msg->msg_name = &from;
        msg->msg_namelen = sizeof(from);
        msg->msg_controllen = control;
        ssize_t res = sock_plain_recvmsg(sock, msg, flags);
        socklen_t len = msg->msg_namelen;
        msg->msg_name = name;
        msg->msg_namelen = room;
        if (res < 0) {
            msg->msg_controllen = control;      // the caller waits, and asks again
            return res;
        }
        if (len > sizeof(from))
            len = sizeof(from);
        if (sock->socket.policy_receives && len > 0 && sock_policy(sock, ISH_NETPOL_OP_RECEIVE, &from) < 0) {
            char byte;
            if (flags & MSG_PEEK)               // it is still there
                recv(sock->real_fd, &byte, 1, MSG_DONTWAIT);
            continue;
        }
        sock_restore_peer(sock, &from, len);
        if (name != NULL)
            memcpy(name, &from, room < len ? room : len);
        msg->msg_namelen = len;
        return res;
    }
}

// A message of a Unix socket may have descriptors with it (sys_sendmsg()). Who
// reads it without asking for them does not get them, nor does the next one who
// asks: they are closed.
static void scm_free(struct scm *scm);
static ssize_t unix_host_recv(struct fd *sock, void *buf, size_t len, int flags,
        void *addr, socklen_t *addr_len) {
    struct iovec iov = {buf, len};
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    struct msghdr msg = {.msg_name = addr, .msg_namelen = addr_len != NULL ? *addr_len : 0,
            .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf, .msg_controllen = sizeof(control.buf)};
    ssize_t res = recvmsg(sock->real_fd, &msg, flags);
    if (res < 0)
        return res;
    if (addr_len != NULL)
        *addr_len = msg.msg_namelen;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg != NULL && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
        int placeholder;
        memcpy(&placeholder, CMSG_DATA(cmsg), sizeof(placeholder));
        close(placeholder);
        struct scm *scm = NULL;
        lock(&sock->lock);
        if (!(flags & MSG_PEEK) && !list_empty(&sock->socket.unix_scm)) {
            scm = list_first_entry(&sock->socket.unix_scm, struct scm, queue);
            list_remove(&scm->queue);
        }
        unlock(&sock->lock);
        if (scm != NULL)
            scm_free(scm);
    }
    return res;
}

static ssize_t sock_host_recvfrom(struct fd *sock, void *buf, size_t len, int flags,
        void *addr, socklen_t *addr_len) {
    if ((sock->socket.type != SOCK_STREAM_ && netns_apart(sock)) || sock_filters_datagrams(sock)) {
        struct iovec iov = {buf, len};
        struct msghdr msg = {.msg_name = addr, .msg_namelen = addr_len != NULL ? *addr_len : 0,
                .msg_iov = &iov, .msg_iovlen = 1};
        ssize_t res = sock_host_recvmsg(sock, &msg, flags);
        if (res >= 0 && addr_len != NULL)
            *addr_len = msg.msg_namelen;
        return res;
    }
    if (__atomic_load_n(&sock->socket.xudp, __ATOMIC_ACQUIRE) != NULL) {
        struct iovec iov = {buf, len};
        struct msghdr msg = {.msg_name = addr, .msg_namelen = addr_len != NULL ? *addr_len : 0,
                .msg_iov = &iov, .msg_iovlen = 1};
        ssize_t res;
        if (xnet_udp_recvmsg(sock, &msg, flags, &res)) {
            if (res >= 0 && addr_len != NULL)
                *addr_len = msg.msg_namelen;
            return res;
        }
    }
    if (sock->socket.domain == AF_LOCAL_)
        return unix_host_recv(sock, buf, len, flags, addr, addr_len);
    return recvfrom(sock->real_fd, buf, len, flags, addr, addr_len);
}

// Whether fs/xnet.c forwards this socket's connection (see fs/xnet.h). Only
// then does it have a say in anything else the socket does.
static inline bool sock_xnet(struct fd *sock) {
    return __atomic_load_n(&sock->socket.xnet, __ATOMIC_ACQUIRE) != NULL;
}

// Before data moves on a forwarded socket: wait for its connection to be up,
// or say why not. 0 to go on.
static inline int sock_xnet_gate(struct fd *sock, int guest_flags) {
    if (!sock_xnet(sock))
        return 0;
    return xnet_io_gate(sock, guest_flags & MSG_DONTWAIT_);
}

static uint32_t unix_socket_next_id() {
    static uint32_t next_id = 0;
    static lock_t next_id_lock = LOCK_INITIALIZER;
    lock(&next_id_lock);
    uint32_t id = ++next_id;
    unlock(&next_id_lock);
    return id;
}

static int unix_socket_get(const char *path_raw, struct fd *bind_fd, uint32_t *socket_id) {
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    bool readonly;
    struct mount *mount = find_mount_to_write(path, &readonly);
    struct statbuf stat;
    err = mount->fs->stat(mount, path, &stat);

    // If bind was called, there are some funny semantics.
    if (bind_fd != NULL) {
        // If the file exists, fail.
        if (err == 0) {
            err = _EADDRINUSE;
            goto out;
        }
        // If the file can't be found, try to create it as a socket.
        if (readonly) {
            err = _EROFS;
            goto out;
        }
        if (err < 0) {
            mode_t_ mode = 0777;
            struct fs_info *fs = current->fs;
            lock(&fs->lock);
            mode &= ~fs->umask;
            unlock(&fs->lock);
            err = generic_mknodat(AT_PWD, path_raw, S_IFSOCK | mode, 0);
            if (err == _EEXIST)
                err = _EADDRINUSE;  // a link to nowhere
            if (err < 0)
                goto out;
            err = mount->fs->stat(mount, path, &stat);
            if (err < 0)
                goto out;
        }
    }

    // If something other than bind was called, just do the obvious thing and
    // fail if stat failed.
    if (bind_fd == NULL && err < 0)
        goto out;

    if (bind_fd == NULL && (err = access_check(&stat, AC_W)) < 0)
        goto out;
    if (!S_ISSOCK(stat.mode)) {
        err = _ENOTSOCK;
        goto out;
    }

    // Look up the socket ID for the inode number.
    struct inode_data *inode = inode_get(mount, stat.inode);
    if (inode == NULL) {
        err = _ENOMEM;
        goto out;
    }
    lock(&inode->lock);
    if (inode->socket_id == 0)
        inode->socket_id = unix_socket_next_id();
    unlock(&inode->lock);
    *socket_id = inode->socket_id;

    mount_release(mount);
    if (bind_fd != NULL)
        bind_fd->socket.unix_name_inode = inode;
    else
        inode_release(inode);
    return 0;

out:
    mount_release(mount);
    return err;
}

// Dan Bernstein's simple and decently effective hash function
static uint32_t str_hash(const char *str) {
    uint32_t hash = 5381;
    for (int i = 0; str[i] != '\0'; i++) {
        hash = 33 * hash ^ str[i];
    }
    return hash;
}

// The abstract socket namespace is a lot simpler than it sounds: if the first
// byte of the path is a null byte, then it gets looked up in this hashtable
// instead of the filesystem.

struct unix_abstract {
    unsigned refcount;
    uint32_t hash;
    uint32_t socket_id;
    struct net_ns *net;     // whose name it is; the sockets that have it keep that
    struct list links;
};
#define ABSTRACT_HASH_SIZE 1024
static struct list abstract_hash[ABSTRACT_HASH_SIZE];
static lock_t unix_abstract_lock = LOCK_INITIALIZER;

static int unix_abstract_get(const char *name, struct fd *bind_fd, uint32_t *socket_id) {
    uint32_t hash = str_hash(name);
    lock(&unix_abstract_lock);
    struct unix_abstract *sock_tmp;
    struct unix_abstract *sock = NULL;
    struct list *bucket = &abstract_hash[hash % ABSTRACT_HASH_SIZE];
    if (list_null(bucket))
        list_init(bucket);
    list_for_each_entry(bucket, sock_tmp, links) {
        if (sock_tmp->hash == hash && sock_tmp->net == (struct net_ns *) ns_current(NS_NET)) {
            sock = sock_tmp;
            break;
        }
    }

    if (bind_fd != NULL && sock != NULL) {
        unlock(&unix_abstract_lock);
        return _EADDRINUSE;
    }
    if (bind_fd == NULL && sock == NULL) {
        unlock(&unix_abstract_lock);
        return _ECONNREFUSED;
    }

    if (sock == NULL) {
        sock = malloc(sizeof(struct unix_abstract));
        sock->refcount = 0;
        sock->hash = hash;
        sock->socket_id = unix_socket_next_id();
        sock->net = (struct net_ns *) ns_current(NS_NET);
        list_add(bucket, &sock->links);
    }

    sock->refcount++;
    unlock(&unix_abstract_lock);
    *socket_id = sock->socket_id;
    if (bind_fd != NULL)
        bind_fd->socket.unix_name_abstract = sock;
    return 0;
}

static void unix_abstract_release(struct unix_abstract *name) {
    lock(&unix_abstract_lock);
    if (--name->refcount == 0) {
        list_remove(&name->links);
        free(name);
    }
    unlock(&unix_abstract_lock);
}

const char *sock_tmp_prefix = "/tmp/ishsock";

static int sockaddr_read_bind(addr_t sockaddr_addr, void *sockaddr, uint_t *sockaddr_len, struct fd *bind_fd) {
    // Make sure we can read things without overflowing buffers
    if (*sockaddr_len < 2)
        return _EINVAL;
    if (*sockaddr_len > sizeof(struct sockaddr_max_))
        return _EINVAL;

    if (user_read(sockaddr_addr, sockaddr, *sockaddr_len))
        return _EFAULT;
    struct sockaddr *real_addr = sockaddr;
    struct sockaddr_ *fake_addr = sockaddr;
    real_addr->sa_family = sock_family_to_real(fake_addr->family);

    switch (real_addr->sa_family) {
        // Linux ignores what follows the address (traceroute hands over its
        // 28-byte union for an AF_INET socket); the host wants the exact size.
        case PF_INET:
            if (*sockaddr_len < sizeof(struct sockaddr_in))
                return _EINVAL;
            *sockaddr_len = sizeof(struct sockaddr_in);
            break;
        case PF_INET6:
            if (*sockaddr_len < sizeof(struct sockaddr_in6))
                return _EINVAL;
            *sockaddr_len = sizeof(struct sockaddr_in6);
            break;

        case PF_LOCAL: {
            // First pull out the path, being careful to not overflow anything.
            char path[SOCKADDR_DATA_MAX + 1];
            size_t path_size = *sockaddr_len - offsetof(struct sockaddr_, data);
            memcpy(path, fake_addr->data, path_size);
            path[path_size] = '\0';

            uint32_t socket_id;
            int err;
            if (path_size == 0) {
                return _ENOENT;
            } else if (path[0] != '\0') {
                STRACE(" unix socket %s", path);
                err = unix_socket_get(path, bind_fd, &socket_id);
            } else {
                STRACE(" unix abstract socket %s", path + 1);
                err = unix_abstract_get(path + 1, bind_fd, &socket_id);
            }
            if (err < 0)
                return err;
            if (bind_fd != NULL) {
                bind_fd->socket.unix_name_len = path_size;
                memcpy(bind_fd->socket.unix_name, path, path_size);
            }

            struct sockaddr_un *real_addr_un = sockaddr;
            size_t path_len = sprintf(real_addr_un->sun_path, "%s%d.%u", sock_tmp_prefix, getpid(), socket_id);
            // The call to real bind will fail if the backing socket already
            // exists from a previous run or something. We already checked that
            // the fake file doesn't exist in unix_socket_get, so try a simple
            // solution.
            if (bind_fd != NULL)
                unlink(real_addr_un->sun_path);
            *sockaddr_len = offsetof(struct sockaddr_un, sun_path) + path_len;
            break;
        }
        default:
            return _EINVAL;
    }
    return 0;
}

static int sockaddr_read(addr_t sockaddr_addr, void *sockaddr, uint_t *sockaddr_len) {
    struct inode_data *inode = NULL;
    int err = sockaddr_read_bind(sockaddr_addr, sockaddr, sockaddr_len, NULL);
    inode_release_if_exist(inode);
    return err;
}

// How much room the guest says it has for an address: a negative number is an
// error, and more than the largest one is as good as that, as on Linux. The
// address itself goes into a buffer of ours that always has the full size.
typedef char sockaddr_buf[sizeof(struct sockaddr_storage)] __attribute__((aligned(8)));
static int sockaddr_room(addr_t len_addr, dword_t *room) {
    if (user_get(len_addr, *room))
        return _EFAULT;
    if ((int_t) *room < 0)
        return _EINVAL;
    if (*room > sizeof(sockaddr_buf))
        *room = sizeof(sockaddr_buf);
    return 0;
}

static int sockaddr_write(addr_t sockaddr_addr, void *sockaddr, uint_t buffer_len, uint_t *sockaddr_len) {
    // no address: recvmsg/recvfrom on a connected stream socket, where
    // Darwin leaves the buffer as it was and says 0. Linux says 0 too; the
    // buffer used to be decoded anyway and its stale family was EINVAL
    // (Python's socket.recv_fds, which always passes a name buffer)
    if (*sockaddr_len == 0)
        return 0;
    struct sockaddr *real_addr = sockaddr;
    struct sockaddr_ *fake_addr = sockaddr;
    fake_addr->family = sock_family_from_real(real_addr->sa_family);
    switch (fake_addr->family) {
        case PF_LOCAL_: {
            // Most callers of sockaddr_write use it to return a peer name, and
            // since we don't know the peer name in this case, just return the
            // default peer name, which is the null address.
            static struct sockaddr_ unix_domain_null = {.family = PF_LOCAL_};
            sockaddr = &unix_domain_null;
            // the family alone: more is an abstract name made of NULs
            *sockaddr_len = sizeof(unix_domain_null.family);
            break;
        }
        case PF_INET_:
        case PF_INET6_:
            break;
        default:
            return _EINVAL;
    }

    if (buffer_len > *sockaddr_len)
        buffer_len = *sockaddr_len;
    // The address is supposed to be truncated if the specified length is too
    // short, instead of returning an error.
    if (user_write(sockaddr_addr, sockaddr, buffer_len))
        return _EFAULT;
    return 0;
}

// Linux says EINVAL to whatever is wrong with one.
static int vsock_read_name(addr_t sockaddr_addr, uint_t len, struct sockaddr_vm_ *vm) {
    if (len < sizeof(*vm))
        return _EINVAL;
    if (user_get(sockaddr_addr, *vm))
        return _EFAULT;
    return vm->family == AF_VSOCK_ ? 0 : _EINVAL;
}
static int vsock_write_name(struct fd *sock, bool peer, addr_t sockaddr_addr, addr_t len_addr, dword_t room) {
    struct sockaddr_vm_ vm;
    int err = vsock_name(sock, peer, &vm);
    if (err < 0)
        return err;
    dword_t len = sizeof(vm);
    if (user_write(sockaddr_addr, &vm, room < len ? room : len) || user_put(len_addr, len))
        return _EFAULT;
    return 0;
}

int_t sys_bind(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("bind(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (fd_is_netlink_stub(sock))
        return netlink_bind(sock, sockaddr_addr, sockaddr_len);
    if (sock->socket.domain == AF_VSOCK_) {
        struct sockaddr_vm_ vm;
        int err = vsock_read_name(sockaddr_addr, sockaddr_len, &vm);
        return err < 0 ? err : vsock_bind(sock, &vm);
    }
    struct sockaddr_max_ sockaddr;
    struct inode_data *inode = NULL;
    int err = sockaddr_read_bind(sockaddr_addr, &sockaddr, &sockaddr_len, sock);
    if (err < 0)
        return err;
    // An inet address holds no inode or abstract name, so nothing to release.
    err = sock_policy(sock, ISH_NETPOL_OP_BIND, &sockaddr);
    if (err < 0)
        return err;

    if (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_)
        sock->socket.policy_receives = ((struct sockaddr_in *) &sockaddr)->sin_port != 0;    // (at the same place in both)
    if (netns_apart(sock)) {
        err = netns_bind(sock, &sockaddr);
        if (err >= 0)
            sockrestart_bound(sock);
        return err;
    }

    err = bind(sock->real_fd, (void *) &sockaddr, sockaddr_len);
    if (err < 0) {
        // sockaddr_read_bind() already stashed the freshly-retained inode (and/or
        // abstract socket) into sock->socket on success. When the real bind() then
        // fails (e.g. AF_UNIX bind on the sandboxed /tmp returns EPERM), we must
        // release those references AND clear the pointers — otherwise the socket
        // fd's destructor releases them a second time on close(), corrupting the
        // libmalloc freelist ("BUG IN CLIENT OF LIBMALLOC: memory corruption of
        // free block"). Clearing here makes the cleanup idempotent.
        inode_release_if_exist(sock->socket.unix_name_inode);
        sock->socket.unix_name_inode = NULL;
        if (sock->socket.unix_name_abstract != NULL) {
            unix_abstract_release(sock->socket.unix_name_abstract);
            sock->socket.unix_name_abstract = NULL;
        }
        return errno_map();
    }
    sockrestart_bound(sock);
    // On success the inode reference set by sockaddr_read_bind() stays on the fd
    // and is released by the socket destructor. Do NOT overwrite it with the
    // always-NULL local `inode` (doing so leaked the reference on every bind).
    (void) inode;
    return 0;
}

static void fill_cred(struct ucred_ *cred) {
    cred->pid = current->tgid; // Linux's ucred.pid is the process, not the thread
    cred->uid = current->euid;
    cred->gid = current->egid;
}

int_t sys_connect(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("connect(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (sock->socket.domain == AF_VSOCK_) {
        struct sockaddr_vm_ vm;
        int err = vsock_read_name(sockaddr_addr, sockaddr_len, &vm);
        return err < 0 ? err : vsock_guest_connect(sock, &vm);
    }
    if (fd_is_netlink_stub(sock))
        return netlink_connect(sock, sockaddr_addr, sockaddr_len);
    // connect(AF_UNSPEC) dissolves a connected datagram socket. sockaddr_read
    // refuses the family (iSH answers EINVAL, as it always has), but a peer
    // that fs/xnet.c keeps instead of the host socket has to go.
    if (__atomic_load_n(&sock->socket.xudp, __ATOMIC_ACQUIRE) != NULL && sockaddr_len >= 2) {
        uint16_t family;
        if (user_get(sockaddr_addr, family) == 0 && family == AF_UNSPEC) {
            struct sockaddr unspec = {.sa_family = AF_UNSPEC};
            int err = xnet_udp_connect(sock, &unspec, sizeof(unspec));
            if (err != XNET_PASS)
                return err;
        }
    }
    struct sockaddr_max_ sockaddr;
    int err = sockaddr_read(sockaddr_addr, &sockaddr, &sockaddr_len);
    if (err < 0)
        return err;
    // Before forwarding: a destination the policy refuses is refused
    // whatever route would carry it.
    err = sock_policy(sock, ISH_NETPOL_OP_CONNECT, &sockaddr);
    if (err < 0)
        return err;
    // A socket that connects is not one to put back (fs/sockrestart.h).
    sockrestart_connected(sock);

    const bool apart = netns_apart(sock);
    if (apart) {
        err = netns_to(sock, &sockaddr, &sockaddr_len, true);
        if (err < 0)
            return err;
        goto direct;
    }

    // Transparent forwarding (fs/xnet.h). Off by default; then this is one
    // load of a flag and one of a NULL pointer.
    if (sock_xnet(sock)) {
        err = xnet_reconnect(sock);
        if (err != XNET_PASS)
            return err;
    }
    if (sock->socket.type == SOCK_STREAM_)
        xnet_follow();
    if (atomic_load_explicit(&xnet_on, memory_order_relaxed) && sock->socket.type == SOCK_STREAM_ &&
            (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_)) {
        err = xnet_connect(sock, (void *) &sockaddr, sockaddr_len);
        if (err != XNET_PASS)
            return err;
    }
    if (sock_xudp_send(sock)) {
        err = xnet_udp_connect(sock, (void *) &sockaddr, sockaddr_len);
        if (err != XNET_PASS)
            return err;
    }

direct:
    err = connect(sock->real_fd, (void *) &sockaddr, sockaddr_len);
    if (err < 0) {
        int ce = errno;
        // The guest's name was there, or sockaddr_read() had failed: only the
        // host's socket behind it has gone with who listened.
        if (ce == ENOENT && sock->socket.domain == AF_LOCAL_)
            ce = ECONNREFUSED;
        // Darwin says EISCONN also when a non-blocking connect has failed.
        // Linux gives the error then, and programs ask that way (hiredis:
        // redis-cli took a refused connection for an open one).
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        if (ce == EISCONN && getpeername(sock->real_fd, (void *) &peer, &peer_len) < 0) {
            int pending = 0;
            socklen_t pending_len = sizeof(pending);
            getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, (void *) &pending, &pending_len);
            ce = pending != 0 ? pending : ECONNABORTED;
        }
        // Log connect failures except the routine nonblock in-progress case,
        // so VPN / routing issues are visible in user-shared logs. Refused and
        // unreachable are routine too (no IPv6 route, nobody on that port):
        // the program goes on to the next address: log the first few.
        bool routine = ce == ENETUNREACH || ce == EHOSTUNREACH || ce == ECONNREFUSED;
        int diag = ish_netdiag();
        // (EISCONN with a peer: the program's second connect() on a
        // nonblocking socket, asking whether the first one completed, as
        // APR's ab does for every connection; Linux answers the same)
        if (ce != EINPROGRESS && ce != EALREADY && ce != EISCONN && diag > 0) {
            if (routine && diag < 2)
                printk_first(8, "NETDIAG connect(pid=%d comm=%s fd=%d) errno=%d\n",
                             current->pid, current->comm, sock_fd, ce);
            else
                printk("NETDIAG connect(pid=%d comm=%s fd=%d) errno=%d\n",
                       current->pid, current->comm, sock_fd, ce);
        }
        errno = ce;
        return errno_map();
    }

    if (sock->socket.domain == AF_LOCAL_) {
        fill_cred(&sock->socket.unix_cred);
        lock(&peer_lock);
        unix_forget_peer(sock);     // a datagram socket may connect again, one of a pair, too
        // Send our token to the other end so accept() can set up the peer
        // pointers; do not wait for it. Nobody accepts a datagram socket: to
        // the other end the token would be a message.
        if (sock->socket.type != SOCK_DGRAM_) {
            uint64_t token = ++unix_next_token;
            ssize_t res = write(sock->real_fd, &token, sizeof(token));
            if (res == sizeof(token)) {
                sock->socket.unix_connect_token = token;
                list_add_tail(&unix_pending_connects, &sock->socket.unix_pending);
            }
        }
        unlock(&peer_lock);
    }

    return err;
}

int_t sys_listen(fd_t sock_fd, int_t backlog) {
    STRACE("listen(%d, %d)", sock_fd, backlog);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (sock->socket.domain == AF_VSOCK_) {
        int err = vsock_listen(sock, backlog);
        if (err == 0)
            sock->socket.listening = true;
        return err;
    }
    // Linux keeps SYNs waiting when the accept queue is full; Darwin drops a
    // queued, not yet accepted connection to make room and resets it, so a
    // guest client sees ECONNRESET from a server that only asked for the
    // customary backlog of 5 (python's socketserver) under 8 concurrent
    // clients. Queue at least SOMAXCONN on the host; the kernel caps larger
    // values itself.
    if (backlog >= 0 && backlog < 128)
        backlog = 128;
    int err = listen(sock->real_fd, backlog);
    if (err < 0)
        return errno_map();
    sockrestart_begin_listen(sock, backlog);
    sock->socket.listening = true;
    return err;
}

int_t sys_accept(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("accept(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    const bool vsock = sock->socket.domain == AF_VSOCK_;
    struct vsock *vsock_made = NULL;
    dword_t sockaddr_len, room = 0;
    if (sockaddr_addr != 0) {
        int err = sockaddr_room(sockaddr_len_addr, &room);
        if (err < 0)
            return err;
    }

    sockaddr_buf sockaddr = {};
    int client;
    const bool apart = netns_apart(sock);
    const bool policy = ish_netpolicy_on() && (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_);
    const bool wants_name = sockaddr_addr != 0 || apart || policy;
accept_next:
    sockaddr_len = sizeof(sockaddr);
    do {
        sockrestart_begin_listen_wait(sock);
        errno = 0;
        client = vsock ? vsock_accept(sock, &vsock_made) : host_accept(sock->real_fd,
                wants_name ? (void *) sockaddr : NULL,
                wants_name ? &sockaddr_len : NULL);
        sockrestart_end_listen_wait(sock);
    } while (sockrestart_should_restart_listen_wait() && errno == EINTR);
    if (client < 0)
        return errno_map();
    // Darwin hands the listener's O_NONBLOCK to the accepted socket; Linux
    // does not. It also made the token read below give up before the token
    // had come, and the guest then got those 8 bytes ahead of its data.
    int client_flags = fcntl(client, F_GETFL);
    if (client_flags >= 0 && (client_flags & O_NONBLOCK))
        fcntl(client, F_SETFL, client_flags & ~O_NONBLOCK);
    if ((apart && !netns_from(sock, sockaddr, &sockaddr_len)) || (policy && sock_policy(sock, ISH_NETPOL_OP_ACCEPT, sockaddr) < 0)) {
        // another program of the host's that tried this port, or who may not
        struct linger reset = {.l_onoff = 1, .l_linger = 0};
        setsockopt(client, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
        close(client);
        goto accept_next;
    }
    sockaddr_buf peer;
    memcpy(peer, sockaddr, sizeof(peer));

    if (sockaddr_addr != 0 && !vsock) {
        // [T-ish-host-fd-double-close] Neither failure may leak the accepted
        // host socket, and the first used to hand the HOST fd number to the
        // guest as if it were the result.
        int err = sockaddr_write(sockaddr_addr, sockaddr, room, &sockaddr_len);
        if (err >= 0 && user_put(sockaddr_len_addr, sockaddr_len))
            err = _EFAULT;
        if (err < 0) {
            close(client);
            return err;
        }
    }

    struct fd *made = sock_fd_new(client,
            sock->socket.domain, sock->socket.type, sock->socket.protocol);
    if (made == NULL) {
        free(vsock_made);
        return _ENOMEM;
    }
    netns_accepted(made, sock, peer);
    if (vsock) {
        free(made->socket.vsock);
        made->socket.vsock = vsock_made;
        int err = sockaddr_addr != 0 ? vsock_write_name(made, true, sockaddr_addr, sockaddr_len_addr, room) : 0;
        if (err < 0) {
            fd_close(made);
            return err;
        }
    }
    // held: once it has a number, another thread may close it
    FD_HELD client_fd = fd_retain(made);
    fd_t client_f = f_install(made, 0);
    // [T-ish-host-fd-double-close] client is closed already; going on used to
    // f_get() the negative number below and write through the NULL fd.
    if (client_f < 0)
        return client_f;

    if (sock->socket.domain == AF_LOCAL_) {
        // [T-ish-unix-accept-token-deadlock] Read the token before taking
        // peer_lock: the connecting side writes it with peer_lock held, so
        // waiting for it under the lock deadlocked whenever accept() got to
        // the read first (on Windows, where connect() only finishes once the
        // server accepts, about a third of the time). The client writes the
        // token and joins unix_pending_connects under one hold of the lock,
        // so once the token is here the lock finds it listed.
        uint64_t token;
        ssize_t res;
        do {
            res = read(client, &token, sizeof(token));
        } while (res < 0 && errno == EINTR);
        lock(&peer_lock);
        fill_cred(&client_fd->socket.unix_cred);
        struct fd *peer;
        if (res == sizeof(token)) {
            list_for_each_entry(&unix_pending_connects, peer, socket.unix_pending) {
                if (peer->socket.unix_connect_token != token)
                    continue;
                list_remove(&peer->socket.unix_pending);
                peer->socket.unix_connect_token = 0;
                client_fd->socket.unix_peer = peer;
                peer->socket.unix_peer = client_fd;
                notify(&peer->socket.unix_got_peer);
                break;
            }
        }
        unlock(&peer_lock);
    }

    return client_f;
}

int_t sys_accept4(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr, int_t flags) {
    STRACE("accept4(%d, 0x%x, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr, flags);
    if (flags & ~(SOCK_NONBLOCK_ | SOCK_CLOEXEC_))
        return _EINVAL;
    int_t client_f = sys_accept(sock_fd, sockaddr_addr, sockaddr_len_addr);
    if (client_f < 0)
        return client_f;
    FD_HELD client_fd = f_get_retained(client_f);
    if (client_fd != NULL) {
        if (flags & SOCK_NONBLOCK_)
            fd_setflags(client_fd, O_NONBLOCK_);
        if (flags & SOCK_CLOEXEC_) {
            lock(&current->files->lock);
            bit_set(client_f, current->files->cloexec);
            unlock(&current->files->lock);
        }
    }
    return client_f;
}

// getsockname/getpeername's answer for a forwarded socket, written the way
// the host's answer is.
static int sock_xnet_write_addr(addr_t sockaddr_addr, addr_t sockaddr_len_addr, dword_t buffer_len,
        struct sockaddr_storage *addr, socklen_t len) {
    uint_t out_len = len;
    int err = sockaddr_write(sockaddr_addr, addr, buffer_len, &out_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, out_len))
        return _EFAULT;
    return 0;
}

static void copy_unix_name(char *sockaddr, dword_t *sockaddr_len, struct fd *sock) {
    struct sockaddr_ *fake_addr = (void *) sockaddr;
    fake_addr->family = PF_LOCAL_;

    size_t data_len = *sockaddr_len - offsetof(struct sockaddr_, data);
    size_t name_len = sock->socket.unix_name_len;
    if (name_len > data_len)
        name_len = data_len;
    memset(fake_addr->data, 0, data_len);
    memcpy(fake_addr->data, sock->socket.unix_name, name_len);
    *sockaddr_len = offsetof(struct sockaddr_, data) + name_len;
}

int_t sys_getsockname(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("getsockname(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t room;
    int err = sockaddr_room(sockaddr_len_addr, &room);
    if (err < 0)
        return err;
    if (sock->socket.domain == AF_VSOCK_)
        return vsock_write_name(sock, false, sockaddr_addr, sockaddr_len_addr, room);
    sockaddr_buf sockaddr = {};
    dword_t sockaddr_len = sizeof(sockaddr);

    // [STAGE-0 PROBE] netlink: report a sockaddr_nl. Go's netlinkrib calls
    // getsockname() to learn the pid the kernel assigned, then matches it
    // against nlmsg_pid on replies. Reporting the backing AF_UNIX address
    // here is what made it fail with EINVAL. The replies say the same.
    if (fd_is_netlink_stub(sock)) {
        struct sockaddr_nl_ nl = { .nl_family = AF_NETLINK_, .nl_pad = 0,
                                   .nl_pid = sock->socket.netlink_port, .nl_groups = 0 };
        dword_t out_len = sizeof(nl);
        if (room < out_len)
            out_len = room;
        if (user_write(sockaddr_addr, &nl, out_len))
            return _EFAULT;
        if (user_put(sockaddr_len_addr, out_len))
            return _EFAULT;
        TRACE("NETLINK_STUB getsockname -> nl_pid=%u\n", nl.nl_pid);
        return 0;
    }

    // if this is a unix socket, return the same string passed to bind
    if (sock->socket.domain == PF_LOCAL_) {
        copy_unix_name(sockaddr, &sockaddr_len, sock);
        if (user_write(sockaddr_addr, sockaddr, room))
            return _EFAULT;
        if (user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
        return 0;
    }

    if (sock_xnet(sock)) {
        struct sockaddr_storage xaddr;
        socklen_t xlen;
        int xres = xnet_getsockname(sock, &xaddr, &xlen);
        if (xres != XNET_PASS)
            return sock_xnet_write_addr(sockaddr_addr, sockaddr_len_addr, room, &xaddr, xlen);
    }

    int res = 0;
    if (netns_apart(sock))
        netns_getsockname(sock, sockaddr, &sockaddr_len);
    else if ((res = getsockname(sock->real_fd, (void *) sockaddr, &sockaddr_len)) < 0)
        return errno_map();

    err = sockaddr_write(sockaddr_addr, sockaddr, room, &sockaddr_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    return res;
}

int_t sys_getpeername(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("getpeername(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t room;
    int err = sockaddr_room(sockaddr_len_addr, &room);
    if (err < 0)
        return err;
    if (sock->socket.domain == AF_VSOCK_)
        return vsock_write_name(sock, true, sockaddr_addr, sockaddr_len_addr, room);

    // TODO if this is a unix socket, return the same string the peer passed to
    // bind once the peer pointer is available

    if (sock_xnet(sock)) {
        struct sockaddr_storage xaddr;
        socklen_t xlen;
        int xres = xnet_getpeername(sock, &xaddr, &xlen);
        if (xres < 0)
            return xres;
        if (xres != XNET_PASS) {
            sock_restore_peer(sock, &xaddr, xlen);
            return sock_xnet_write_addr(sockaddr_addr, sockaddr_len_addr, room, &xaddr, xlen);
        }
    }
    if (__atomic_load_n(&sock->socket.xudp, __ATOMIC_ACQUIRE) != NULL) {
        struct sockaddr_storage xaddr;
        socklen_t xlen;
        if (xnet_udp_getpeername(sock, &xaddr, &xlen) != XNET_PASS) {
            sock_restore_peer(sock, &xaddr, xlen);
            return sock_xnet_write_addr(sockaddr_addr, sockaddr_len_addr, room, &xaddr, xlen);
        }
    }

    sockaddr_buf sockaddr = {};
    dword_t sockaddr_len = sizeof(sockaddr);
    int res = 0;
    if (netns_apart(sock)) {
        err = netns_getpeername(sock, sockaddr, &sockaddr_len);
        if (err < 0)
            return err;
    } else if ((res = getpeername(sock->real_fd, (void *) sockaddr, &sockaddr_len)) < 0) {
        return errno_map();
    }
    sock_restore_peer(sock, sockaddr, sockaddr_len);

    err = sockaddr_write(sockaddr_addr, sockaddr, room, &sockaddr_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    return res;
}

int_t sys_socketpair(dword_t domain, dword_t type, dword_t protocol, addr_t sockets_addr) {
    STRACE("socketpair(%d, %d, %d, 0x%x)", domain, type, protocol, sockets_addr);
    int real_domain = sock_family_to_real(domain);
    if (real_domain < 0)
        return _EAFNOSUPPORT;
    int real_type = sock_type_to_real(type, protocol);
    if (real_type < 0)
        return _EINVAL;

    int sockets[2];
    int err = host_socketpair(real_domain, real_type, protocol, sockets);
    if (err < 0)
        return errno_map();

    // peer_lock is taken only to link the two ends. It was held across both
    // sock_fd_create() calls, and the failure path's sys_close() takes it
    // again in sock_close(): a socketpair() at RLIMIT_NOFILE hung its thread
    // on a non-recursive mutex, and with it every later unix socket call in
    // any guest process.
    // [T-ish-host-fd-double-close] Each host end is closed exactly once: by
    // sock_fd_create() when it fails, by sys_close() once it is installed,
    // and here only while it has no guest fd yet.
    int fake_sockets[2];
    err = fake_sockets[0] = sock_fd_create(sockets[0], domain, type, protocol);
    if (fake_sockets[0] < 0) {
        close(sockets[1]);
        return err;
    }
    err = fake_sockets[1] = sock_fd_create(sockets[1], domain, type, protocol);
    if (fake_sockets[1] < 0) {
        sys_close(fake_sockets[0]);
        return err;
    }
    struct fd *sock1 = f_get_retained(fake_sockets[0]);
    struct fd *sock2 = f_get_retained(fake_sockets[1]);
    if (sock1 != NULL && sock2 != NULL) {
        lock(&peer_lock);
        sock1->socket.unix_peer = sock2;
        sock2->socket.unix_peer = sock1;
        // SO_PEERCRED on either end names the process that made the pair
        fill_cred(&sock1->socket.unix_cred);
        fill_cred(&sock2->socket.unix_cred);
        unlock(&peer_lock);
    }
    if (sock1 != NULL)
        fd_close(sock1);
    if (sock2 != NULL)
        fd_close(sock2);

    if (user_put(sockets_addr, fake_sockets)) {
        sys_close(fake_sockets[1]);
        sys_close(fake_sockets[0]);
        return _EFAULT;
    }
    STRACE(" [%d, %d]", fake_sockets[0], fake_sockets[1]);
    return 0;
}

// No call moves more than this, as on Linux.
#define SOCK_MAX_COUNT 0x7ffff000
int_t sys_sendto(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, dword_t sockaddr_len) {
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int gate = sock_xnet_gate(sock, flags);
    if (gate < 0)
        return gate;
    // Same bounce buffer as the receive path: off the stack for an ordinary
    // send, the heap only for a big one. The EFAULT exit used to leak it.
    char stackbuf[SOCK_BOUNCE_STACK];
    char *heapbuf = NULL;
    char *buffer = stackbuf;
    if (len > SOCK_MAX_COUNT)
        len = SOCK_MAX_COUNT;
    // a message is sent whole or not at all, and none is that long
    if (len > USER_SPAN_SMALL && sock->socket.type != SOCK_STREAM_)
        return _EMSGSIZE;
    len = user_span(buffer_addr, len);
    if ((size_t) len + 1 > sizeof(stackbuf)) {
        heapbuf = malloc((size_t) len + 1);
        if (heapbuf == NULL)
            return _ENOMEM;
        buffer = heapbuf;
    }
    if (user_read(buffer_addr, buffer, len)) {
        free(heapbuf);
        return _EFAULT;
    }
    buffer[len] = '\0';
    STRACE("sendto(%d, \"%.100s\", %d, %d, 0x%x, %d)", sock_fd, buffer, len, flags, sockaddr_addr, sockaddr_len);
    // A netlink request is answered as it is sent; the replies are queued
    // for the guest's following read.
    if (fd_is_netlink_stub(sock)) {
        int nl = netlink_stub_reply(sock, buffer, len);
        free(heapbuf);
        return nl;
    }
    int real_flags = sock_flags_to_real(flags);
    int err = _EINVAL;
    if (real_flags < 0)
        goto error;
    struct sockaddr_max_ sockaddr;
    if (sockaddr_addr) {
        err = sockaddr_read(sockaddr_addr, &sockaddr, &sockaddr_len);
        if (err < 0)
            goto error;
        err = sock_policy(sock, ISH_NETPOL_OP_SEND, &sockaddr);
        if (err >= 0 && netns_apart(sock))
            err = netns_to(sock, &sockaddr, &sockaddr_len, false);
        if (err < 0)
            goto error;
    }

    if (sock_xudp_send(sock)) {
        struct iovec iov = {buffer, len};
        struct msghdr msg = {.msg_name = sockaddr_addr ? (void *) &sockaddr : NULL,
                .msg_namelen = sockaddr_addr ? sockaddr_len : 0, .msg_iov = &iov, .msg_iovlen = 1};
        ssize_t xres;
        if (xnet_udp_sendmsg(sock, &msg, real_flags, &xres)) {
            int saved = errno;
            free(heapbuf);
            errno = saved;
            if (xres < 0)
                return errno_map();
            return xres;
        }
    }
    ssize_t res = sendto(sock->real_fd, buffer, len, real_flags,
            sockaddr_addr ? (void *) &sockaddr : NULL, sockaddr_len);
    free(heapbuf);
    if (res < 0)
        return errno_map();
    return res;

error:
    free(heapbuf);
    return err;
}

// Read a socket timeout option as milliseconds. Returns 0 if unset or error.
static int64_t sock_get_timeout_ms(int real_fd, int optname) {
    struct timeval tv = {0, 0};
    socklen_t len = sizeof(tv);
    if (getsockopt(real_fd, SOL_SOCKET, optname, &tv, &len) < 0)
        return 0;
    return (int64_t)tv.tv_sec * 1000 + (int64_t)tv.tv_usec / 1000;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

// Wait for a socket fd to become ready (readable or writable), with a
// bounded per-poll timeout so guest signals can interrupt even if the host
// thread is briefly suspended (iOS). Honors SO_RCVTIMEO / SO_SNDTIMEO as
// an overall deadline when set.
//
// Returns 0 when ready, _EINTR on guest signal, _EAGAIN on timeout expiry,
// or a negative errno on poll() error.
static int sock_wait_for(int real_fd, short events, int timeout_opt) {
    int64_t timeout_ms = sock_get_timeout_ms(real_fd, timeout_opt);
    int64_t start_ms = monotonic_ms();
    int64_t deadline_ms = (timeout_ms > 0) ? (start_ms + timeout_ms) : 0;
    bool slow_logged = false;
    for (;;) {
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            bool pending = !!(current->pending & ~current->blocked);
            unlock(&current->sighand->lock);
            if (pending)
                return _EINTR;
        }

        int poll_ms = 1000;
        if (deadline_ms > 0) {
            int64_t remaining = deadline_ms - monotonic_ms();
            if (remaining <= 0) {
                if (ish_netdiag() >= 2)
                    printk("NETDIAG sock_wait(pid=%d comm=%s fd=%d ev=%#x) deadline-expired after %lldms\n",
                           current->pid, current->comm, real_fd, events, (long long) timeout_ms);
                return _EAGAIN;
            }
            if (remaining < poll_ms)
                poll_ms = (int)remaining;
        }

        struct pollfd pfd = { .fd = real_fd, .events = events };
        current->blocking = true;
        int pr = poll(&pfd, 1, poll_ms);
        int saved_errno = errno;
        current->blocking = false;

        if (pr > 0)
            return 0;
        if (pr == 0) {
            // Log once if we're stuck > 3 seconds without any ready event
            if (!slow_logged && (monotonic_ms() - start_ms) >= 3000 && ish_netdiag() >= 2) {
                printk("NETDIAG sock_wait(pid=%d comm=%s fd=%d ev=%#x) no-event for 3s (timeout_opt_ms=%ld)\n",
                       current->pid, current->comm, real_fd, events, timeout_ms);
                slow_logged = true;
            }
            continue;
        }
        if (saved_errno == EINTR)
            continue;
        errno = saved_errno;
        if (ish_netdiag() >= 1)
            printk("NETDIAG sock_wait(pid=%d comm=%s fd=%d ev=%#x) poll err=%d\n",
                   current->pid, current->comm, real_fd, events, saved_errno);
        return errno_map();
    }
}

static int sock_wait_readable(int real_fd) {
    return sock_wait_for(real_fd, POLLIN, SO_RCVTIMEO);
}

int_t sys_recvfrom(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("recvfrom(%d, 0x%x, %d, %d, 0x%x, 0x%x)", sock_fd, buffer_addr, len, flags, sockaddr_addr, sockaddr_len_addr);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int gate = sock_xnet_gate(sock, flags);
    if (gate < 0)
        return gate;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;
    if (len > SOCK_MAX_COUNT)
        len = SOCK_MAX_COUNT;
    len = user_span(buffer_addr, len);
    dword_t room = 0;
    if (sockaddr_len_addr != 0) {
        int err = sockaddr_room(sockaddr_len_addr, &room);
        if (err < 0)
            return err;
    }

    // recv()/recvfrom() on a netlink fd: the same bounded read as recvmsg,
    // and the peer is reported as a sockaddr_nl (the generic path would
    // hand back the host socketpair's AF_UNIX address).
    if (fd_is_netlink_stub(sock)) {
        char nlbuf[NETLINK_STUB_DGRAM_MAX * 2];
        ssize_t n = netlink_stub_dequeue(sock, flags, nlbuf, sizeof(nlbuf));
        if (n < 0)
            return (int) n;
        size_t copy = (size_t) n < sizeof(nlbuf) ? (size_t) n : sizeof(nlbuf);
        if (copy > len)
            copy = len;
        if (copy && user_write(buffer_addr, nlbuf, copy))
            return _EFAULT;
        if (sockaddr_addr != 0 && sockaddr_len_addr != 0) {
            struct sockaddr_nl_ nl = { .nl_family = AF_NETLINK_ };
            if (room >= sizeof(nl) && user_write(sockaddr_addr, &nl, sizeof(nl)))
                return _EFAULT;
            uint_t out_len = sizeof(nl);
            if (user_put(sockaddr_len_addr, out_len))
                return _EFAULT;
        }
        return (flags & MSG_TRUNC_) ? (int) n : (int) copy;
    }

    // A receive used to malloc/free its bounce buffer on every call. Most
    // receives are small (a 64-byte ping, an HTTP header, a redis reply), so
    // they are served from the stack instead; only a large one still asks
    // the allocator. free(NULL) at the end is a no-op, so the exits below
    // need no new branch.
    char stackbuf[SOCK_BOUNCE_STACK];
    char *heapbuf = NULL;
    char *buffer = stackbuf;
    if (len > sizeof(stackbuf)) {
        heapbuf = malloc(len);
        if (heapbuf == NULL)
            return _ENOMEM;
        buffer = heapbuf;
    }
    sockaddr_buf sockaddr = {};
    dword_t sockaddr_len = sizeof(sockaddr);

    // Determine whether this call should wait for data:
    //   * guest flags MSG_DONTWAIT → never wait (explicit)
    //   * fd has O_NONBLOCK set   → never wait (fd-level nonblock)
    //
    // The second case is critical: musl's res_msend creates UDP sockets
    // with SOCK_NONBLOCK and then calls recv(fd, buf, len, 0). It relies
    // on the kernel returning EAGAIN immediately on empty buffer to
    // terminate its "drain all pending responses" loop. If we wait when
    // the fd itself is nonblock, musl loops forever and DNS resolution
    // appears to hang. We check both the iSH-level fd flags and the host
    // fd's real flags, in case they diverge (e.g. set via fcntl only).
    bool host_nonblock = sock_host_nonblock(sock);
    bool guest_nonblock = (sock->flags & O_NONBLOCK_) != 0;
    bool should_wait = !(real_flags & MSG_DONTWAIT) && !guest_nonblock && !host_nonblock;

    // Try a nonblock recvfrom first (fast path — no host syscall overhead
    // when data is already buffered). Only if it returns EAGAIN and we
    // should wait do we fall back to the bounded-poll wait.
    ssize_t res;
    if (should_wait) {
        // Diagnostic: a blocking recv is exceptional for most network
        // programs (Node, Go, Python asyncio all use nonblock). Log it so
        // we can see the guest/host fd state in user-shared logs.
        if (ish_netdiag() >= 2)
            printk("NETDIAG recvfrom-block(pid=%d comm=%s fd=%d real=%d len=%u gflags=%#x hflags=%#x sflags=%#x)\n",
                   current->pid, current->comm, sock_fd, sock->real_fd,
                   (unsigned)len, (unsigned)flags,
                   host_nonblock ? O_NONBLOCK : 0, sock->flags);
        for (;;) {
            res = sock_host_recvfrom(sock, buffer, len, real_flags | MSG_DONTWAIT,
                    sockaddr_addr != 0 ? (void *) sockaddr : NULL,
                    sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
            if (res >= 0)
                break;
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                free(heapbuf);
                return errno_map();
            }
            // EAGAIN: no data yet. Wait (bounded) for readability or a
            // guest signal, then retry.
            int wr = sock_wait_readable(sock->real_fd);
            if (wr < 0) {
                free(heapbuf);
                return wr;
            }
        }
    } else {
        res = sock_host_recvfrom(sock, buffer, len, real_flags,
                sockaddr_addr != 0 ? (void *) sockaddr : NULL,
                sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
        if (res < 0) {
            free(heapbuf);
            return errno_map();
        }
    }

    // Only the bytes that arrived. Copying `len` wrote the untouched tail of
    // the bounce buffer over guest memory past the data, and made every short
    // read on a big buffer (a 64 KB recv that returns 100 bytes - what Node
    // and Go do on every socket) copy the whole 64 KB.
    size_t got = (size_t) res;
    if (got > len)
        got = len;                      // MSG_TRUNC_ reports the full datagram
    if (got > 0 && user_write(buffer_addr, buffer, got)) {
        free(heapbuf);
        return _EFAULT;
    }
    free(heapbuf);
    // a connected stream says no address
    if (sockaddr_addr != 0 && sockaddr_len != 0) {
        int err = sockaddr_write(sockaddr_addr, sockaddr, room, &sockaddr_len);
        if (err < 0)
            return err;
    }
    if (sockaddr_len_addr != 0)
        if (user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
    return res;
}

int_t sys_send(fd_t sock_fd, addr_t buf, dword_t len, int_t flags) {
    return sys_sendto(sock_fd, buf, len, flags, 0, 0);
}

int_t sys_recv(fd_t sock_fd, addr_t buf, dword_t len, int_t flags) {
    return sys_recvfrom(sock_fd, buf, len, flags, 0, 0);
}

int_t sys_shutdown(fd_t sock_fd, dword_t how) {
    STRACE("shutdown(%d, %d)", sock_fd, how);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int err = shutdown(sock->real_fd, how);
    if (err < 0)
        return errno_map();
    return 0;
}

#define DEFAULT_TCP_CONGESTION "cubic"

// SO_BINDTODEVICE names an interface; Darwin binds by index and per family
// (IP_BOUND_IF, IPV6_BOUND_IF). The guest's interface names and indexes are
// the host's (fs/netlink.c), except the loopback, which it calls "lo". An
// empty name unbinds, an unknown one is ENODEV, as on Linux.
// What is set on a host socket is recorded too, to be set again on the socket
// that takes its place after iOS took it back (fs/sockrestart.h).
static int host_setsockopt(struct fd *sock, int level, int name, const void *value, socklen_t length) {
    int err = setsockopt(sock->real_fd, level, name, value, length);
    if (err == 0)
        sockrestart_option(sock, level, name, value, length);
    return err;
}

static int sock_bind_to_device(struct fd *sock, const char *value, dword_t value_len) {
    char name[IF_NAMESIZE] = {};
    memcpy(name, value, value_len < sizeof(name) - 1 ? value_len : sizeof(name) - 1);
#if defined(__APPLE__)
    unsigned index = 0;
    if (name[0] != '\0') {
        index = if_nametoindex(strcmp(name, "lo") == 0 ? "lo0" : name);
        if (index == 0)
            return _ENODEV;
    }
    int err = 0;
    if (sock->socket.domain == AF_INET_)
        err = host_setsockopt(sock, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
    else if (sock->socket.domain == AF_INET6_)
        err = host_setsockopt(sock, IPPROTO_IPV6, IPV6_BOUND_IF, &index, sizeof(index));
#else
    int err = host_setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, name, strlen(name));
    // Who is not root may bind a socket that is not bound yet, but not unbind one.
    // That it was not bound is all most callers mean.
    if (err < 0 && errno == EPERM && name[0] == '\0')
        err = 0;
#endif
    if (err < 0)
        return errno_map();
    return 0;
}

// Linux takes three shapes for these: a bare interface address
// (IP_MULTICAST_IF only), struct ip_mreq {group, interface address} and
// struct ip_mreqn {group, interface address, interface index}, whose index
// wins over the address. Darwin reads an 8-byte IP_MULTICAST_IF as a bare
// address - the group's, not the interface's - and does not promise to look
// at the index of an ip_mreqn, so each is restated in the host's terms: the
// index through IP_MULTICAST_IFINDEX and MCAST_JOIN_GROUP, an address
// through the plain options.
static int sock_set_ip_multicast(struct fd *sock, dword_t option, const char *value, dword_t value_len) {
#if defined(__APPLE__)
    struct {
        struct in_addr group;
        struct in_addr address;
        int32_t index;
    } req = {};
    if (value_len >= sizeof(req))
        memcpy(&req, value, sizeof(req));
    else if (value_len >= 8)
        memcpy(&req, value, 8);
    else if (option == IP_MULTICAST_IF_ && value_len >= sizeof(struct in_addr))
        memcpy(&req.address, value, sizeof(req.address));
    else
        return _EINVAL;

    int err;
    if (option == IP_MULTICAST_IF_) {
        if (req.index != 0)
            err = host_setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IFINDEX, &req.index, sizeof(req.index));
        else
            err = host_setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &req.address, sizeof(req.address));
    } else if (req.index != 0) {
        struct group_req gr = {.gr_interface = req.index};
        struct sockaddr_in *group = (struct sockaddr_in *) &gr.gr_group;
        group->sin_len = sizeof(*group);
        group->sin_family = AF_INET;
        group->sin_addr = req.group;
        err = host_setsockopt(sock, IPPROTO_IP,
                option == IP_ADD_MEMBERSHIP_ ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &gr, sizeof(gr));
    } else {
        struct ip_mreq mreq = {.imr_multiaddr = req.group, .imr_interface = req.address};
        err = host_setsockopt(sock, IPPROTO_IP,
                option == IP_ADD_MEMBERSHIP_ ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    }
#else
    // same numbers and structures as the guest
    int err = host_setsockopt(sock, IPPROTO_IP, option, value, value_len);
#endif
    if (err < 0)
        return errno_map();
    return 0;
}

// No option is longer; the host is not told of more, and the guest is not asked for it.
#define SOCKOPT_MAX 4096
int_t sys_setsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, dword_t value_len) {
    STRACE("setsockopt(%d, %d, %d, 0x%x, %d)", sock_fd, level, option, value_addr, value_len);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if ((int_t) value_len < 0)
        return _EINVAL;
    if (value_len > SOCKOPT_MAX)
        value_len = SOCKOPT_MAX;
    char value[SOCKOPT_MAX + 1];
    if (user_read(value_addr, value, value_len))
        return _EFAULT;
    value[value_len] = '\0';

    // SO_PASSCRED: kept by ish (Darwin has no per-message credentials), and
    // used by sendmsg/recvmsg on local sockets. Crashpad, Chromium's crash
    // handler, sets it on its socketpair and stops at once if it fails.
    if (level == SOL_SOCKET_ && option == SO_PASSCRED_) {
        if (value_len < sizeof(int32_t))
            return _EINVAL;
        int32_t on;
        memcpy(&on, value, sizeof(on));
        sock->socket.unix_passcred = on != 0;
        return 0;
    }

    // A netlink fd is a host socketpair: buffer sizes and SOL_NETLINK
    // options (iproute2 sets SO_SNDBUF/SO_RCVBUF and gives up if they fail)
    // mean nothing to it, so they are accepted and dropped. The receive
    // timeout is kept, for the bounded read to honour (netlink_stub_dequeue).
    // Both of Linux's numbers for it are taken: 20 is what a 64-bit guest's
    // libc uses, 66 the newer 64-bit-time one.
    if (fd_is_netlink_stub(sock)) {
        if (level == SOL_SOCKET_ && (option == 20 || option == SO_RCVTIMEO_) && value_len >= 16) {
            int64_t sec, usec;
            memcpy(&sec, value, 8);
            memcpy(&usec, value + 8, 8);
            if (sec < 0 || usec < 0 || usec >= 1000000)
                return _EDOM;
            sock->socket.netlink_rcvtimeo_ms = (long) (sec * 1000 + usec / 1000);
            // A timeout below a millisecond is still a timeout.
            if (sock->socket.netlink_rcvtimeo_ms == 0 && (sec != 0 || usec != 0))
                sock->socket.netlink_rcvtimeo_ms = 1;
        }
        return 0;
    }

    // SO_RCVTIMEO/SO_SNDTIMEO (20/21 as a 64-bit libc numbers them, 66/67
    // the 64-bit-time ones): the guest's timeval, 16 bytes of two 64-bit
    // fields or 8 of two 32-bit ones, set on the host socket, whose waits
    // (sock_wait_for) and blocking calls then give up with EAGAIN as Linux
    // does. Rust's std sets it for every TcpStream read timeout (ureq,
    // nushell's http) and fails the connection when it cannot.
    if (level == SOL_SOCKET_ && (option == 20 || option == 21 || option == SO_RCVTIMEO_ || option == SO_SNDTIMEO_)) {
        int64_t sec, usec;
        if (value_len >= 16) {
            memcpy(&sec, value, 8);
            memcpy(&usec, value + 8, 8);
        } else if (value_len >= 8) {
            int32_t sec32, usec32;
            memcpy(&sec32, value, 4);
            memcpy(&usec32, value + 4, 4);
            sec = sec32;
            usec = usec32;
        } else {
            return _EINVAL;
        }
        if (sec < 0 || usec < 0 || usec >= 1000000)
            return _EDOM;
        struct timeval tv = {.tv_sec = (time_t) sec, .tv_usec = (__typeof__(((struct timeval *) 0)->tv_usec)) usec};
        int opt = option == 20 || option == SO_RCVTIMEO_ ? SO_RCVTIMEO : SO_SNDTIMEO;
        if (setsockopt(sock->real_fd, SOL_SOCKET, opt, &tv, sizeof(tv)) < 0)
            return errno_map();
        return 0;
    }
    // Its buffer sizes and the time to connect: the host has its own.
    if (level == AF_VSOCK_)
        return sock->socket.domain == AF_VSOCK_ ? 0 : _ENOPROTOOPT;
    // ICMP6_FILTER can only be set on real SOCK_RAW
    if (level == IPPROTO_ICMPV6 && option == ICMP6_FILTER_)
        return 0;
    if (level == IPPROTO_IPV6 && option == IPV6_V6ONLY_ && netns_apart(sock)) {
        int on;
        if (value_len < sizeof(on))
            return _EINVAL;
        memcpy(&on, value, sizeof(on));
        sock->socket.net_v6_only = on != 0;     // (all of it is IPv4 to the host)
        return sock->socket.net_port != NULL ? _EINVAL : 0;
    }
    // IP_MTU_DISCOVER has no equivalent on Darwin
    if (level == IPPROTO_IP && option == IP_MTU_DISCOVER_)
        return 0;
    // Hosts have no packet marks, or only for root; this one is for the policy.
    if (level == SOL_SOCKET_ && option == SO_MARK_) {
        uint32_t mark;
        if (value_len < sizeof(mark))
            return _EINVAL;
        if (!root_in(sock->socket.net->ns.user))
            return _EPERM;
        memcpy(&mark, value, sizeof(mark));
        __atomic_store_n(&sock->socket.mark, mark, __ATOMIC_RELAXED);
        return 0;
    }
    if (level == SOL_SOCKET_ && option == SO_BINDTODEVICE_)
        return sock_bind_to_device(sock, value, value_len);
    // Joining a group is asked of the policy with the group's address
    // (struct ip_mreq / ip_mreqn and struct ipv6_mreq start with it). Setting
    // IP(V6)_MULTICAST_IF/TTL/HOPS/LOOP is not: the JDK sets
    // IPV6_MULTICAST_HOPS on every IPv6 datagram socket, and a datagram to a
    // group is asked of the policy when it is sent.
    if (ish_netpolicy_on()) {
        int err = 0;
        if (level == IPPROTO_IP && option == IP_ADD_MEMBERSHIP_ && value_len >= 4)
            err = sock_policy_join(sock, 4, value);
        else if (level == IPPROTO_IPV6 && option == IPV6_ADD_MEMBERSHIP_ && value_len >= 16)
            err = sock_policy_join(sock, 6, value);
        if (err < 0)
            return err;
    }
    if (level == IPPROTO_IP && (option == IP_MULTICAST_IF_ ||
                option == IP_ADD_MEMBERSHIP_ || option == IP_DROP_MEMBERSHIP_))
        return sock_set_ip_multicast(sock, option, value, value_len);
#if defined(__APPLE__)
    // TCP_USER_TIMEOUT (milliseconds, 0 = the default) bounds how long sent
    // data, or a SYN, may go unacknowledged. Darwin splits that in two, both
    // in seconds. BIND's dig and nslookup set it on every TCP query socket
    // and abort if it fails.
    if (level == IPPROTO_TCP && option == TCP_USER_TIMEOUT_) {
        if (value_len < sizeof(uint32_t))
            return _EINVAL;
        uint32_t ms;
        memcpy(&ms, value, sizeof(ms));
        if ((int32_t) ms < 0)
            return _EINVAL;
        int secs = (int) ((ms + 999) / 1000);
        if (host_setsockopt(sock, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &secs, sizeof(secs)) < 0 ||
                host_setsockopt(sock, IPPROTO_TCP, TCP_CONNECTIONTIMEOUT, &secs, sizeof(secs)) < 0)
            return errno_map();
        return 0;
    }
#endif
    // TCP_CONGESTION also has no equivalent on Darwin
#if defined(__APPLE__)
    if (level == IPPROTO_TCP && option == TCP_CONGESTION_) {
        if (strcmp(value, DEFAULT_TCP_CONGESTION) == 0)
            return 0;
        return _ENOENT;
    }
#endif

    // An option we do not know is ENOPROTOOPT, as on Linux: callers probe
    // with it (the JDK opens every datagram socket by setting
    // IP_MULTICAST_ALL and tolerates only ENOPROTOOPT; EINVAL broke
    // java.net.DatagramSocket).
    int real_opt = sock_opt_to_real(option, level);
    if (real_opt < 0)
        return _ENOPROTOOPT;
    int real_level = sock_level_to_real(level);
    if (real_level < 0)
        return _EINVAL;

    // 0 means the option is not implemented, but things rely on it, so we
    // should just ignore attempts to set it.
    if (real_opt == 0) {
        if (level == IPPROTO_TCP && option == TCP_CORK_ && value_len >= sizeof(int32_t)) {
            int32_t on;
            memcpy(&on, value, sizeof(on));
            sock->socket.cork = on != 0;
        }
        return 0;
    }

    int err = host_setsockopt(sock, real_level, real_opt, value, value_len);
#if defined(__APPLE__)
    // Darwin takes a TCP_MAXSEG only up to the current MSS, 512 before
    // connect(); Linux takes 88..32767 at any time and clamps later. A value
    // Linux would take is accepted and the host keeps its own MSS.
    if (err < 0 && errno == EINVAL && level == IPPROTO_TCP && option == TCP_MAXSEG_ &&
            value_len >= sizeof(int32_t)) {
        int32_t mss;
        memcpy(&mss, value, sizeof(mss));
        if (mss >= 88 && mss <= 32767)
            err = 0;
    }
#endif
    if (err < 0)
        return errno_map();
#if defined(__APPLE__)
    // On Linux, datagram sockets that all set SO_REUSEADDR share a port; BSD
    // wants SO_REUSEPORT for that. Without it a guest mDNS responder cannot
    // bind 5353 next to mDNSResponder (EADDRINUSE).
    if (level == SOL_SOCKET_ && option == SO_REUSEADDR_ && sock->socket.type == SOCK_DGRAM_ &&
            host_setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, value, value_len) < 0)
        return errno_map();
#endif
    return 0;
}

int_t sys_getsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, addr_t len_addr) {
    STRACE("getsockopt(%d, %d, %d, %#x, %#x)", sock_fd, level, option, value_addr, len_addr);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t value_len;
    if (user_get(len_addr, value_len))
        return _EFAULT;
    if ((int_t) value_len < 0)
        return _EINVAL;
    if (value_len > SOCKOPT_MAX)
        value_len = SOCKOPT_MAX;
    const dword_t value_room = value_len;
    char value[SOCKOPT_MAX] __attribute__((aligned(8))) = {};
    if (user_read(value_addr, value, value_len))
        return _EFAULT;

    if (level == IPPROTO_IPV6 && option == IPV6_V6ONLY_ && netns_apart(sock)) {
        int on = sock->socket.net_v6_only;
        if (value_len > sizeof(on))
            value_len = sizeof(on);
        memcpy(value, &on, value_len);
    } else if (level == SOL_SOCKET_ && (option == SO_DOMAIN_ || option == SO_TYPE_ || option == SO_PROTOCOL_)) {
        dword_t *value_p = (dword_t *) value;
        if (value_len != sizeof(*value_p))
            return _EINVAL;
        if (option == SO_DOMAIN_)
            *value_p = sock->socket.domain;
        else if (option == SO_TYPE_)
            *value_p = sock->socket.type;
        else if (option == SO_PROTOCOL_)
            *value_p = sock->socket.protocol;
    } else if (level == SOL_SOCKET_ && option == SO_MARK_) {
        uint32_t mark = __atomic_load_n(&sock->socket.mark, __ATOMIC_RELAXED);
        if (value_len > sizeof(mark))
            value_len = sizeof(mark);
        memcpy(value, &mark, value_len);
    } else if (level == SOL_SOCKET_ && option == SO_PASSCRED_) {
        if (value_len < sizeof(int32_t))
            return _EINVAL;
        int32_t on = sock->socket.unix_passcred;
        memcpy(value, &on, sizeof(on));
        value_len = sizeof(on);
    } else if (level == SOL_SOCKET_ && option == SO_PEERCRED_) {
        struct ucred_ *cred = (struct ucred_ *) value;
        if (value_len != sizeof(*cred))
            return _EINVAL;
        lock(&peer_lock);
        int err = unix_wait_for_peer(sock);
        if (err < 0) {
            unlock(&peer_lock);
            return err;
        }
        if (sock->socket.domain != AF_LOCAL_ || sock->socket.unix_peer == NULL) {
            cred->pid = 0;
            cred->uid = cred->gid = -1;
        } else {
            *cred = sock->socket.unix_peer->socket.unix_cred;
            cred->pid = pid_nr(cred->pid);
            cred->uid = uid_nr(cred->uid);
            cred->gid = gid_nr(cred->gid);
        }
        unlock(&peer_lock);
    } else if (level == SOL_SOCKET_ && (option == 20 || option == 21 || option == SO_RCVTIMEO_ || option == SO_SNDTIMEO_)) {
        // the host socket's timeout (sys_setsockopt), in the guest's timeval
        struct timeval tv = {0};
        socklen_t tv_len = sizeof(tv);
        int opt = option == 20 || option == SO_RCVTIMEO_ ? SO_RCVTIMEO : SO_SNDTIMEO;
        if (getsockopt(sock->real_fd, SOL_SOCKET, opt, &tv, &tv_len) < 0)
            return errno_map();
        if (value_len >= 16) {
            int64_t sec = tv.tv_sec, usec = tv.tv_usec;
            memcpy(value, &sec, 8);
            memcpy(value + 8, &usec, 8);
            value_len = 16;
        } else if (value_len >= 8) {
            int32_t sec = (int32_t) tv.tv_sec, usec = (int32_t) tv.tv_usec;
            memcpy(value, &sec, 4);
            memcpy(value + 4, &usec, 4);
            value_len = 8;
        } else {
            return _EINVAL;
        }
    } else if (level == SOL_SOCKET_ && option == SO_ERROR_) {
        if (value_len != sizeof(dword_t))
            return _EINVAL;
        int xnet_error;
        if (sock_xnet(sock) && xnet_so_error(sock, &xnet_error)) {
            *(dword_t *) value = -xnet_error;
        } else {
            int real_error;
            socklen_t real_error_len = sizeof(real_error);
            int err = getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &real_error, &real_error_len);
            if (err < 0)
                return errno_map();
            *(dword_t *) value = real_error == 0 ? 0 : -err_map(real_error);
        }
#if defined(__APPLE__)
    } else if (level == IPPROTO_TCP && option == TCP_USER_TIMEOUT_) {
        if (value_len < sizeof(uint32_t))
            return _EINVAL;
        int secs;
        socklen_t secs_len = sizeof(secs);
        if (getsockopt(sock->real_fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, &secs, &secs_len) < 0)
            return errno_map();
        uint32_t ms = secs > 0 ? (uint32_t) secs * 1000 : 0;
        memcpy(value, &ms, sizeof(ms));
        value_len = sizeof(ms);
#endif
    } else if (level == IPPROTO_TCP && option == TCP_CONGESTION_) {
        value_len = strlen(DEFAULT_TCP_CONGESTION);
        memcpy(value, DEFAULT_TCP_CONGESTION, value_len);
#if defined(__APPLE__)
    } else if (level == IPPROTO_TCP && option == TCP_INFO_) {
        // This one's fun. On Linux, the struct is not ABI dependent, so no
        // special handling is needed. On Darwin, the struct is completely
        // different and has a different sockopt name.
        struct tcp_connection_info conn_info;
        socklen_t conn_info_size = sizeof(conn_info);
        int err = getsockopt(sock->real_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &conn_info, &conn_info_size);
        if (err < 0)
            return errno_map();

        // The possible keys for this table are in netinet/tcp_fsm.h, but that
        // header isn't available on iOS, only macOS.
        static const uint8_t tcp_state_table[] = {
            7, // TCPS_CLOSED
            10, // TCPS_LISTEN
            2, // TCPS_SYN_SENT
            3, // TCPS_SYN_RECEIVED
            1, // TCPS_ESTABLISHED
            8, // TCPS_CLOSE_WAIT
            4, // TCPS_FIN_WAIT_1
            11, // TCPS_CLOSING
            9, // TCPS_LAST_ACK
            5, // TCPS_FIN_WAIT_2
            6, // TCPS_TIME_WAIT
        };
        struct tcp_info_ info = {
            .state = tcp_state_table[conn_info.tcpi_state],
            .options = conn_info.tcpi_options,
            .snd_wscale = conn_info.tcpi_snd_wscale,
            .rcv_wscale = conn_info.tcpi_rcv_wscale,

            .rto = conn_info.tcpi_rto * 1000,
            .snd_mss = conn_info.tcpi_maxseg,

            .rtt = conn_info.tcpi_srtt * 1000,
            .rttvar = conn_info.tcpi_rttvar * 1000,
            .snd_ssthresh = conn_info.tcpi_snd_ssthresh,
            .snd_cwnd = conn_info.tcpi_snd_cwnd / conn_info.tcpi_maxseg,

            // https://lkml.org/lkml/2017/4/24/923
            .total_retrans = conn_info.tcpi_txretransmitpackets,
        };
        if (value_len > sizeof(struct tcp_info_))
            value_len = sizeof(struct tcp_info_);
        memcpy(value, &info, value_len);
#endif
    } else if (level == IPPROTO_TCP && option == TCP_CORK_) {
        if (value_len < sizeof(int32_t))
            return _EINVAL;
        int32_t on = sock->socket.cork;
        value_len = sizeof(on);
        memcpy(value, &on, value_len);
    } else {
        int real_opt = sock_opt_to_real(option, level);
        if (real_opt < 0)
            return _ENOPROTOOPT;
        int real_level = sock_level_to_real(level);
        if (real_level < 0)
            return _EINVAL;

        int err = getsockopt(sock->real_fd, real_level, real_opt, value, &value_len);
        if (err < 0)
            return errno_map();
    }

    if (value_len > value_room)
        value_len = value_room;
    if (user_put(len_addr, value_len))
        return _EFAULT;
    if (user_write(value_addr, value, value_len))
        return _EFAULT;
    return 0;
}

// What is in it may be a socket with others in its queue, and so on: one after
// the other, not one inside the other, which a program could make as deep as it
// likes.
static void scm_free(struct scm *scm) {
    static __thread struct scm *left;
    static __thread bool busy;
    scm->next_to_free = left;
    left = scm;
    if (busy)
        return;
    busy = true;
    while ((scm = left) != NULL) {
        left = scm->next_to_free;
        for (unsigned i = 0; i < scm->num_fds; i++)
            fd_close(scm->fds[i]);
        free(scm);
    }
    busy = false;
}
static uint64_t scm_serials;    // with peer_lock held
// Takes back what could not be sent. False if it is not in the queue any more:
// the other end took it with another message, or closed, and it is freed there.
static bool scm_unqueue(struct fd *sock, uint64_t serial) {
    if (serial == 0)
        return true;    // it was in none
    bool found = false;
    lock(&peer_lock);
    struct fd *peer = sock->socket.unix_peer;
    if (peer != NULL) {
        lock(&peer->lock);
        struct scm *scm;
        list_for_each_entry(&peer->socket.unix_scm, scm, queue) {
            if (scm->serial == serial) {
                list_remove(&scm->queue);
                found = true;
                break;
            }
        }
        unlock(&peer->lock);
    }
    unlock(&peer_lock);
    return found;
}

#define MSG_MAXIOV 1024     // Linux's UIO_MAXIOV

// Memory for one piece of a message. All of them together are not more than a
// call moves; what is beyond is cut off, as on Linux.
static int msg_piece_alloc(struct iovec *piece, addr_t base, uint64_t len, size_t *left) {
    piece->iov_len = 0;
    piece->iov_base = NULL;
    if ((int64_t) len < 0)
        return _EINVAL;
    if (len > *left)
        len = *left;
    size_t there = user_span(base, len);
    *left = there < len ? 0 : *left - len;
    len = there;
    piece->iov_base = malloc(len);
    if (piece->iov_base == NULL && len != 0)
        return _ENOMEM;
    piece->iov_len = len;
    return 0;
}

int_t sys_sendmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    int err;
    STRACE("sendmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (fd_is_netlink_stub(sock))
        return netlink_stub_sendmsg(sock, msghdr_addr);
    err = sock_xnet_gate(sock, flags);
    if (err < 0)
        return err;

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr msg;
    struct msghdr_ msg_fake;
#ifdef GUEST_64BIT
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
    if (msg_fake64.msg_iovlen > MSG_MAXIOV)
        return _EMSGSIZE;
    msg_fake.msg_name = (addr_t)msg_fake64.msg_name;
    msg_fake.msg_namelen = msg_fake64.msg_namelen;
    msg_fake.msg_iov = (addr_t)msg_fake64.msg_iov;
    msg_fake.msg_iovlen = (uint_t)msg_fake64.msg_iovlen;
    msg_fake.msg_control = (addr_t)msg_fake64.msg_control;
    msg_fake.msg_controllen = (uint_t)msg_fake64.msg_controllen;
    msg_fake.msg_flags = msg_fake64.msg_flags;
#else
    if (user_get(msghdr_addr, msg_fake))
        return _EFAULT;
    if (msg_fake.msg_iovlen > MSG_MAXIOV)
        return _EMSGSIZE;
#endif

    // msg_name
    struct sockaddr_max_ msg_name;
    if (msg_fake.msg_name != 0) {
        int err = sockaddr_read(msg_fake.msg_name, &msg_name, &msg_fake.msg_namelen);
        if (err < 0)
            return err;
        err = sock_policy(sock, ISH_NETPOL_OP_SEND, &msg_name);
        if (err >= 0 && netns_apart(sock))
            err = netns_to(sock, &msg_name, &msg_fake.msg_namelen, false);
        if (err < 0)
            return err;
        msg.msg_name = &msg_name;
        msg.msg_namelen = msg_fake.msg_namelen;
    } else {
        msg.msg_name = NULL;
    }

    // msg_iovec
#ifdef GUEST_64BIT
    struct iovec64_ msg_iov_fake64[msg_fake.msg_iovlen];
    if (user_read(msg_fake.msg_iov, msg_iov_fake64, sizeof(msg_iov_fake64)))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    memset(msg_iov, 0, sizeof(msg_iov));
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = msg_fake.msg_iovlen;
    size_t left = SOCK_MAX_COUNT;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        err = _EMSGSIZE;        // (as in sys_sendto)
        if ((int64_t) msg_iov_fake64[i].len > USER_SPAN_SMALL && sock->socket.type != SOCK_STREAM_)
            goto out_free_iov;
        err = msg_piece_alloc(&msg_iov[i], (addr_t) msg_iov_fake64[i].base, msg_iov_fake64[i].len, &left);
        if (err < 0)
            goto out_free_iov;
        err = _EFAULT;
        if (user_read((addr_t)msg_iov_fake64[i].base, msg_iov[i].iov_base, msg_iov[i].iov_len))
            goto out_free_iov;
    }
#else
    struct iovec_ msg_iov_fake[msg_fake.msg_iovlen];
    if (user_get(msg_fake.msg_iov, msg_iov_fake))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    memset(msg_iov, 0, sizeof(msg_iov));
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = sizeof(msg_iov) / sizeof(msg_iov[0]);
    size_t left = SOCK_MAX_COUNT;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        err = _EMSGSIZE;        // (as in sys_sendto)
        if ((int64_t) msg_iov_fake[i].len > USER_SPAN_SMALL && sock->socket.type != SOCK_STREAM_)
            goto out_free_iov;
        err = msg_piece_alloc(&msg_iov[i], msg_iov_fake[i].base, msg_iov_fake[i].len, &left);
        if (err < 0)
            goto out_free_iov;
        err = _EFAULT;
        if (user_read(msg_iov_fake[i].base, msg_iov[i].iov_base, msg_iov[i].iov_len))
            goto out_free_iov;
    }
#endif

    // msg_control
    uint8_t msg_control_buf[2048] __attribute__((aligned(8)));
    uint8_t *msg_control = NULL;
    if (msg_fake.msg_control != 0) {
        if (msg_fake.msg_controllen > sizeof(msg_control_buf)) {
            err = _EINVAL;
            goto out_free_iov;
        }
        msg_control = msg_control_buf;
        err = _EFAULT;
        if (user_read(msg_fake.msg_control, msg_control, msg_fake.msg_controllen))
            goto out_free_iov;
    }
    msg.msg_control = NULL;
    msg.msg_controllen = 0;

    struct scm *scm = NULL;
    uint64_t queued = 0;    // its serial, once the other end may take it
    char real_msg_control[CMSG_SPACE(sizeof(int))]; // only used if actually sending an fd
    if (sock->socket.domain == AF_LOCAL_) {
        // figure out how many file descriptors we're sending, and whether
        // credentials were given. Each message must fit what is left of the
        // buffer (Linux's CMSG_OK), and each fd must be open, or nothing is
        // sent.
        uint8_t *mhdr_end = msg_control != NULL && msg_fake.msg_controllen >= sizeof(struct cmsghdr_)
                ? msg_control + msg_fake.msg_controllen : NULL;
        unsigned num_fds = 0;
        bool explicit_cred = false;
        struct ucred_ cred;
        struct cmsghdr_ *cmsg;
        for (cmsg = mhdr_end ? (void *) msg_control : NULL; cmsg != NULL; cmsg = CMSG_NXTHDR_(cmsg, mhdr_end)) {
            err = _EINVAL;
            if (cmsg->len < sizeof(struct cmsghdr_) || cmsg->len > (size_t) (mhdr_end - (uint8_t *) cmsg))
                goto out_free_iov;
            if (cmsg->level != SOL_SOCKET_)
                continue;
            if (cmsg->type == SCM_CREDENTIALS_) {
                // as Linux's __scm_creds: exactly a struct ucred, naming the
                // caller (its tgid and one of its uids and gids) unless root
                if (cmsg->len != sizeof(struct cmsghdr_) + sizeof(struct ucred_))
                    goto out_free_iov;
                memcpy(&cred, cmsg->data, sizeof(cred));
                cred.pid = pid_from(cred.pid);
                cred.uid = uid_from(cred.uid);      // -1 is nobody's
                cred.gid = gid_from(cred.gid);
                err = _EPERM;
                if (!is_root_here() && (cred.pid != current->tgid ||
                        (cred.uid != current->uid && cred.uid != current->euid && cred.uid != current->suid) ||
                        (cred.gid != current->gid && cred.gid != current->egid && cred.gid != current->sgid)))
                    goto out_free_iov;
                explicit_cred = true;
                continue;
            }
            if (cmsg->type != SCM_RIGHTS_)
                goto out_free_iov;
            fd_t *fds = (void *) cmsg->data;
            unsigned n = (unsigned) ((cmsg->len - sizeof(struct cmsghdr_)) / sizeof(fd_t));
            err = _EBADF;
            for (unsigned i = 0; i < n; i++)
                if (f_get(fds[i]) == NULL)
                    goto out_free_iov;
            num_fds += n;
        }
        err = _EINVAL;
        if (num_fds > 253) // *magic*
            goto out_free_iov;

        // as Linux's unix_maybe_add_creds: a message carries the sender's
        // credentials when it gave them, or when either end set SO_PASSCRED
        bool want_cred = explicit_cred || sock->socket.unix_passcred;
        if (!want_cred) {
            lock(&peer_lock);
            struct fd *peer = sock->socket.unix_peer;
            want_cred = peer != NULL && peer->socket.unix_passcred;
            unlock(&peer_lock);
        }

        if (num_fds > 0 || want_cred) {
            // send one (1) real fd and put the rest in a struct scm
            static int real_fd = -1;
            if (real_fd == -1) {
                real_fd = open(".", O_RDONLY | O_CLOEXEC);
                if (real_fd < 0)
                    ERRNO_DIE("no");
            }
            msg.msg_control = real_msg_control;
            msg.msg_controllen = sizeof(real_msg_control);
            struct cmsghdr *real_cmsg = CMSG_FIRSTHDR(&msg);
            real_cmsg->cmsg_level = SOL_SOCKET;
            real_cmsg->cmsg_type = SCM_RIGHTS;
            real_cmsg->cmsg_len = CMSG_LEN(sizeof(real_fd));
            memcpy(CMSG_DATA(real_cmsg), &real_fd, sizeof(real_fd));

            scm = malloc(sizeof(struct scm) + num_fds * sizeof(struct fd *));
            list_init(&scm->queue);
            scm->num_fds = num_fds;
            scm->has_cred = want_cred;
            if (explicit_cred)
                scm->cred = cred;
            else
                fill_cred(&scm->cred);
            unsigned fd_i = 0;
            for (cmsg = mhdr_end ? (void *) msg_control : NULL; cmsg != NULL; cmsg = CMSG_NXTHDR_(cmsg, mhdr_end)) {
                if (cmsg->level != SOL_SOCKET_ || cmsg->type != SCM_RIGHTS_)
                    continue;
                fd_t *fds = (void *) cmsg->data;
                for (unsigned i = 0; i < (unsigned) ((cmsg->len - sizeof(struct cmsghdr_)) / sizeof(fd_t)); i++) {
                    STRACE(" sending fd %d", fds[i]);
                    struct fd *sent = f_get_retained(fds[i]);
                    if (sent == NULL) {     // closed since it was looked at above
                        scm->num_fds = fd_i;
                        scm_free(scm);
                        err = _EBADF;
                        goto out_free_iov;
                    }
                    scm->fds[fd_i++] = sent;
                }
            }
            lock(&peer_lock);
            err = unix_wait_for_peer(sock);
            if (err < 0) {
                unlock(&peer_lock);
                goto out_free_scm;
            }
            struct fd *peer = sock->socket.unix_peer;
            if (peer == NULL) {
                unlock(&peer_lock);
                if (num_fds > 0) {
                    err = _EPIPE;
                    goto out_free_scm;
                }
                // credentials alone, on a socket with no peer to queue them
                // on (an unconnected datagram socket): the data goes without
                scm_free(scm);
                scm = NULL;
                msg.msg_control = NULL;
                msg.msg_controllen = 0;
            } else {
                lock(&peer->lock);
                queued = scm->serial = ++scm_serials;
                list_add_tail(&peer->socket.unix_scm, &scm->queue);
                unlock(&peer->lock);
                unlock(&peer_lock);
            }
        }
    }

    msg.msg_flags = sock_flags_to_real(msg_fake.msg_flags);
    err = _EINVAL;
    if (msg.msg_flags < 0)
        goto out_free_scm;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        goto out_free_scm;

    ssize_t xres;
    if (sock_xudp_send(sock) && xnet_udp_sendmsg(sock, &msg, real_flags, &xres)) {
        if (xres < 0) {
            err = errno_map();
            goto out_free_scm;
        }
        err = (int) xres;
        goto out_free_iov;
    }
    err = sendmsg(sock->real_fd, &msg, real_flags);
    if (err < 0) {
        err = errno_map();
        goto out_free_scm;
    }
    goto out_free_iov;

out_free_scm:
    if (scm != NULL && scm_unqueue(sock, queued))
        scm_free(scm);
out_free_iov:
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++)
        free(msg_iov[i].iov_base);
    return err;
}

// The control messages a datagram socket asks for with IP_PKTINFO or
// IPV6_RECVPKTINFO, restated with Linux's numbers in the guest's cmsghdr:
// the length is as wide as a pointer (a size_t on 64-bit Linux, which musl
// pads a socklen_t up to) and every message is aligned to it. The payloads,
// struct in_pktinfo and struct in6_pktinfo, are laid out alike on both
// sides. Any other host message is dropped. One that does not fit in what is
// left of the guest's buffer ends the list with MSG_CTRUNC, as on Linux.
static int sock_cmsgs_to_guest(struct msghdr *msg, addr_t control, uint_t *control_len, int *flags) {
    const size_t align = sizeof(addr_t);
#define GUEST_CMSG_ALIGN(len) (((len) + align - 1) & ~(align - 1))
    const size_t header = GUEST_CMSG_ALIGN(sizeof(addr_t) + 2 * sizeof(int32_t));
    size_t used = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(msg); c != NULL; c = CMSG_NXTHDR(msg, c)) {
        int32_t type;
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO_HOST)
            type = IP_PKTINFO_;
        else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO_HOST)
            type = IPV6_PKTINFO_;
        else
            continue;
        size_t data_len = c->cmsg_len - CMSG_LEN(0);
        size_t len = header + data_len;
        if (used + len > *control_len) {
            *flags |= MSG_CTRUNC_;
            break;
        }
        uint8_t out[len];
        memset(out, 0, header);
        addr_t out_len = len;
        int32_t level = c->cmsg_level;
        memcpy(out, &out_len, sizeof(out_len));
        memcpy(out + sizeof(addr_t), &level, sizeof(level));
        memcpy(out + sizeof(addr_t) + sizeof(level), &type, sizeof(type));
        memcpy(out + header, CMSG_DATA(c), data_len);
        if (user_write(control + used, out, len))
            return _EFAULT;
        used += GUEST_CMSG_ALIGN(len);
    }
#undef GUEST_CMSG_ALIGN
    if (used > *control_len)
        used = *control_len;
    *control_len = used;
    return 0;
}

int_t sys_recvmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    STRACE("recvmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    FD_HELD sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (fd_is_netlink_stub(sock))
        return netlink_stub_recvmsg(sock, msghdr_addr, flags);
    int gate = sock_xnet_gate(sock, flags);
    if (gate < 0)
        return gate;

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr_ msg_fake;
#ifdef GUEST_64BIT
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
    if (msg_fake64.msg_iovlen > MSG_MAXIOV)
        return _EMSGSIZE;
    msg_fake.msg_name = (addr_t)msg_fake64.msg_name;
    msg_fake.msg_namelen = msg_fake64.msg_namelen;
    msg_fake.msg_iov = (addr_t)msg_fake64.msg_iov;
    msg_fake.msg_iovlen = (uint_t)msg_fake64.msg_iovlen;
    msg_fake.msg_control = (addr_t)msg_fake64.msg_control;
    msg_fake.msg_controllen = (uint_t)msg_fake64.msg_controllen;
    msg_fake.msg_flags = msg_fake64.msg_flags;
#else
    if (user_get(msghdr_addr, msg_fake))
        return _EFAULT;
    if (msg_fake.msg_iovlen > MSG_MAXIOV)
        return _EMSGSIZE;
#endif

    struct msghdr msg;

    // msg_name
    if ((int_t) msg_fake.msg_namelen < 0)
        return _EINVAL;
    sockaddr_buf msg_name = {};
    if (msg_fake.msg_name != 0) {
        msg.msg_name = msg_name;
        msg.msg_namelen = sizeof(msg_name);
    } else {
        msg.msg_name = NULL;
        msg.msg_namelen = 0;
    }

    // only used if needed: room for one (1) fd, or for the control messages
    // of a datagram socket (sock_cmsgs_to_guest)
    char real_msg_control[256] __attribute__((aligned(8))) = {};
    // a local socket always takes the placeholder fd, even when the guest
    // has no room: otherwise the host drops it, the queued struct scm stays,
    // and the next recvmsg with a buffer gets this message's fds
    // A look with MSG_PEEK leaves the message and its fds where they are, so
    // it does not get the placeholder: that comes with the message itself.
    if (sock->socket.domain == AF_LOCAL_ ? !(flags & MSG_PEEK_) : msg_fake.msg_controllen != 0) {
        msg.msg_control = real_msg_control;
        msg.msg_controllen = sizeof(real_msg_control);
    } else {
        msg.msg_control = NULL;
        msg.msg_controllen = 0;
    }

    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;

    // msg_iovec (no initial content)
#ifdef GUEST_64BIT
    struct iovec64_ msg_iov_fake64[msg_fake.msg_iovlen];
    if (user_read(msg_fake.msg_iov, msg_iov_fake64, sizeof(msg_iov_fake64)))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = msg_fake.msg_iovlen;
    addr_t msg_iov_bases[msg_fake.msg_iovlen]; // save guest base addrs for writeback
    size_t left = SOCK_MAX_COUNT;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov_bases[i] = (addr_t)msg_iov_fake64[i].base;
        int err = msg_piece_alloc(&msg_iov[i], (addr_t) msg_iov_fake64[i].base, msg_iov_fake64[i].len, &left);
        if (err < 0) {
            while (i-- > 0)
                free(msg_iov[i].iov_base);
            return err;
        }
    }
#else
    struct iovec_ msg_iov_fake[msg_fake.msg_iovlen];
    if (user_get(msg_fake.msg_iov, msg_iov_fake))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = sizeof(msg_iov) / sizeof(msg_iov[0]);
    size_t left = SOCK_MAX_COUNT;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        int err = msg_piece_alloc(&msg_iov[i], msg_iov_fake[i].base, msg_iov_fake[i].len, &left);
        if (err < 0) {
            while (i-- > 0)
                free(msg_iov[i].iov_base);
            return err;
        }
    }
#endif

    // Same iOS-safe wait pattern as sys_recvfrom: avoid unbounded blocking
    // in host recvmsg() so guest signals can always be delivered. But only
    // wait when the caller actually wants blocking behavior — if the fd is
    // nonblock (SOCK_NONBLOCK set by guest or via fcntl), surface EAGAIN
    // immediately instead of waiting. This is critical for musl's
    // res_msend, which creates nonblock sockets and calls
    // recvmsg(fd, &mh, 0) — it relies on EAGAIN on empty buffer to end its
    // "drain pending responses" loop. Same bug that used to affect
    // sys_recvfrom before 76907b86.
    bool host_nonblock_rm = sock_host_nonblock(sock);
    bool guest_nonblock_rm = (sock->flags & O_NONBLOCK_) != 0;
    bool should_wait_rm = !(real_flags & MSG_DONTWAIT) && !guest_nonblock_rm && !host_nonblock_rm;

    ssize_t res = -1;
    int err = 0;
    if (should_wait_rm) {
        if (ish_netdiag() >= 2)
            printk("NETDIAG recvmsg-block(pid=%d comm=%s fd=%d real=%d gflags=%#x hflags=%#x sflags=%#x)\n",
                   current->pid, current->comm, sock_fd, sock->real_fd,
                   (unsigned)flags, host_nonblock_rm ? O_NONBLOCK : 0, sock->flags);
        for (;;) {
            res = sock_host_recvmsg(sock, &msg, real_flags | MSG_DONTWAIT);
            if (res >= 0)
                break;
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                err = errno_map();
                break;
            }
            int wr = sock_wait_readable(sock->real_fd);
            if (wr < 0) {
                err = wr;
                break;
            }
        }
    } else {
        res = sock_host_recvmsg(sock, &msg, real_flags);
        if (res < 0)
            err = errno_map();
    }
    // don't return err quite yet, there are outstanding mallocs

    // msg_iovec (changed)
    // copy as many bytes as were received, according to the return value
    size_t n = res;
    if (res < 0)
        n = 0;
    bool fault = false;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        size_t chunk_size = msg_iov[i].iov_len;
        if (chunk_size > n)
            chunk_size = n;
        if (chunk_size > 0 && !fault) {
#ifdef GUEST_64BIT
            if (user_write(msg_iov_bases[i], msg_iov[i].iov_base, chunk_size))
#else
            if (user_write(msg_iov_fake[i].base, msg_iov[i].iov_base, chunk_size))
#endif
                fault = true;
        }
        n -= chunk_size;
        free(msg_iov[i].iov_base);
    }
    if (fault) {
        // what came with it is still to be taken off the queue, below
        res = -1;
        err = _EFAULT;
    }

    // msg_control (changed)
    uint_t guest_controllen = msg_fake.msg_controllen;
    msg_fake.msg_controllen = 0;
    int cmsg_flags = 0;
    if (sock->socket.domain != AF_LOCAL_ && res >= 0 && msg_fake.msg_control != 0) {
        msg_fake.msg_controllen = guest_controllen;
        int err = sock_cmsgs_to_guest(&msg, msg_fake.msg_control, &msg_fake.msg_controllen, &cmsg_flags);
        if (err < 0)
            return err;
    }
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    struct scm *scm = NULL;
    if (sock->socket.domain == AF_LOCAL_ && cmsg != NULL &&
            cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
        int dummy_fd = ((int *) CMSG_DATA(cmsg))[0];
        close(dummy_fd);

        lock(&sock->lock);
        // (never empty, as unix_host_recv() takes them out, too: better no
        // fds than a crash)
        if (!list_empty(&sock->socket.unix_scm)) {
            scm = list_first_entry(&sock->socket.unix_scm, struct scm, queue);
            list_remove(&scm->queue);
        }
        unlock(&sock->lock);

        if (res < 0) {
            if (scm != NULL)
                scm_free(scm);
            return err;
        }
    }
    if (sock->socket.domain == AF_LOCAL_ && res >= 0 && (scm != NULL || sock->socket.unix_passcred)) {
        // as Linux's scm_recv: SCM_CREDENTIALS first if this end set
        // SO_PASSCRED (a message sent without any says pid 0, the overflow
        // uid and gid), then as many fds as the rest of the guest's buffer
        // has room for after a header (scm_detach_fds), the others closed;
        // what does not fit sets MSG_CTRUNC. msg_controllen is the space
        // used, up to the buffer.
        size_t used = 0;
        bool have_buf = msg_fake.msg_control != 0;
        if (sock->socket.unix_passcred) {
            struct ucred_ cred = {.pid = 0, .uid = 65534, .gid = 65534};
            if (scm != NULL && scm->has_cred) {
                cred = scm->cred;
            } else {
                // Data written with write()/send() comes without an scm:
                // those paths go round sendmsg. Linux gives the writer's
                // credentials; the peer's, from when the pair was made, are
                // the nearest ish knows.
                lock(&peer_lock);
                if (sock->socket.unix_peer != NULL)
                    cred = sock->socket.unix_peer->socket.unix_cred;
                unlock(&peer_lock);
            }
            uint8_t cred_msg[sizeof(struct cmsghdr_) + sizeof(struct ucred_)] __attribute__((aligned(8)));
            struct cmsghdr_ *c = (void *) cred_msg;
            c->len = sizeof(cred_msg);
            c->level = SOL_SOCKET_;
            c->type = SCM_CREDENTIALS_;
            cred.pid = pid_nr(cred.pid);
            cred.uid = uid_nr(cred.uid);
            cred.gid = gid_nr(cred.gid);
            memcpy(c->data, &cred, sizeof(cred));
            if (have_buf && guest_controllen >= sizeof(cred_msg)) {
                if (user_write(msg_fake.msg_control, cred_msg, sizeof(cred_msg))) {
                    if (scm != NULL)
                        scm_free(scm);
                    return _EFAULT;
                }
                used = CMSG_ALIGN_(sizeof(cred_msg));
                if (used > guest_controllen)
                    used = guest_controllen;
            } else {
                cmsg_flags |= MSG_CTRUNC_;
            }
        }
        if (scm != NULL && scm->num_fds > 0) {
            unsigned fit = 0;
            if (have_buf && guest_controllen >= used + sizeof(struct cmsghdr_))
                fit = (unsigned) ((guest_controllen - used - sizeof(struct cmsghdr_)) / sizeof(fd_t));
            if (fit > scm->num_fds)
                fit = scm->num_fds;
            if (fit < scm->num_fds)
                cmsg_flags |= MSG_CTRUNC_;
            if (fit > 0) {
                uint8_t msg_control[sizeof(struct cmsghdr_) + fit * sizeof(fd_t)] __attribute__((aligned(8)));
                struct cmsghdr_ *c = (void *) msg_control;
                c->len = sizeof(msg_control);
                c->level = SOL_SOCKET_;
                c->type = SCM_RIGHTS_;
                fd_t *fds = (void *) c->data;
                int install_flags = (flags & MSG_CMSG_CLOEXEC_) ? O_CLOEXEC_ : 0;
                for (unsigned i = 0; i < fit; i++) {
                    fds[i] = f_install(scm->fds[i], install_flags);
                    STRACE(" receiving fd %d", fds[i]);
                }
                // the installed ones belong to the table now; scm_free closes the rest
                memmove(scm->fds, scm->fds + fit, (scm->num_fds - fit) * sizeof(scm->fds[0]));
                scm->num_fds -= fit;
                if (user_write(msg_fake.msg_control + used, c, c->len)) {
                    scm_free(scm);
                    return _EFAULT;
                }
                size_t space = CMSG_ALIGN_(sizeof(msg_control));
                used += space < guest_controllen - used ? space : guest_controllen - used;
            }
        }
        msg_fake.msg_controllen = (uint_t) used;
    }
    if (scm != NULL)
        scm_free(scm);

    // by now the iovecs and scm have been freed so we can return
    if (res < 0)
        return err;

    // msg_name (changed)
    if (msg.msg_name != 0) {
        uint_t room = msg_fake.msg_namelen < sizeof(msg_name) ? msg_fake.msg_namelen : sizeof(msg_name);
        int err = msg.msg_namelen == 0 ? 0 : sockaddr_write(msg_fake.msg_name, msg.msg_name, room, &msg.msg_namelen);
        if (err < 0)
            return err;
    }
    msg_fake.msg_namelen = msg.msg_namelen;

    // msg_flags (changed)
    // only the flags recvmsg reports: Darwin echoes MSG_DONTWAIT, which the
    // wait loop above adds; MSG_CTRUNC on a local socket is about ish's own
    // buffer for the placeholder fd, the guest's comes from cmsg_flags
    int out_flags = msg.msg_flags & (MSG_OOB | MSG_TRUNC | MSG_EOR | MSG_CTRUNC);
    if (sock->socket.domain == AF_LOCAL_)
        out_flags &= ~MSG_CTRUNC;
    msg_fake.msg_flags = sock_flags_from_real(out_flags) | cmsg_flags;

    // Write back the updated msghdr to guest memory
#ifdef GUEST_64BIT
    msg_fake64.msg_namelen = msg_fake.msg_namelen;
    msg_fake64.msg_controllen = msg_fake.msg_controllen;
    msg_fake64.msg_flags = msg_fake.msg_flags;
    if (user_put(msghdr_addr, msg_fake64))
        return _EFAULT;
#else
    if (user_put(msghdr_addr, msg_fake))
        return _EFAULT;
#endif
    return res;
}

struct mmsghdr_ {
    struct msghdr_ hdr;
    uint_t len;
};

#ifdef GUEST_64BIT
struct mmsghdr64_ {
    struct msghdr64_ hdr;
    uint32_t len;
    uint32_t _pad;
};
#endif

int_t sys_recvmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags, addr_t timeout_addr) {
    STRACE("recvmmsg(%d, %#x, %d, %d)", sock_fd, msg_vec, vec_len, flags);
    int num_recv = 0;
#ifdef GUEST_64BIT
    size_t mmsghdr_size = sizeof(struct mmsghdr64_);
    size_t len_offset = offsetof(struct mmsghdr64_, len);
#else
    size_t mmsghdr_size = sizeof(struct mmsghdr_);
    size_t len_offset = offsetof(struct mmsghdr_, len);
#endif
    for (unsigned i = 0; i < vec_len; i++) {
        addr_t msghdr = msg_vec + i * mmsghdr_size;
        int_t res = sys_recvmsg(sock_fd, msghdr, flags);
        if (res >= 0) {
            addr_t msg_len_addr = msghdr + len_offset;
            if (user_put(msg_len_addr, res))
                res = _EFAULT;
        }
        if (res < 0) {
            if (num_recv > 0)
                break;
            return res;
        }
        num_recv++;
        if (res == 0)
            break;
    }
    return num_recv;
}

int_t sys_sendmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags) {
    int num_sent = 0;
#ifdef GUEST_64BIT
    size_t mmsghdr_size = sizeof(struct mmsghdr64_);
    size_t len_offset = offsetof(struct mmsghdr64_, len);
#else
    size_t mmsghdr_size = sizeof(struct mmsghdr_);
    size_t len_offset = offsetof(struct mmsghdr_, len);
#endif
    for (unsigned i = 0; i < vec_len; i++) {
        addr_t msghdr = msg_vec + i * mmsghdr_size;
        int_t res = sys_sendmsg(sock_fd, msghdr, flags);
        if (res >= 0) {
            addr_t msg_len_addr = msghdr + len_offset;
            if (user_put(msg_len_addr, res))
                res = _EFAULT;
        }
        if (res < 0) {
            // From the man page:
            // If an error occurs after at least one message has been sent, the
            // call succeeds, and returns the number of messages sent.  The
            // error code is lost.
            if (num_sent > 0)
                break;
            return res;
        }
        num_sent++;
        if (res == 0) {
            // This means the socket is non-blocking and can't be written to anymore.
            break;
        }
    }
    return num_sent;
}

static void sock_translate_err(struct fd *fd, int *err) {
    // on ios, when the device goes to sleep, all connected sockets are killed.
    // reads/writes return ENOTCONN, which I'm pretty sure is a violation of
    // posix. so instead, detect this and return ECONNRESET.
    if (*err == _ENOTCONN) {
        struct sockaddr addr;
        socklen_t len = sizeof(addr);
        if (getpeername(fd->real_fd, &addr, &len) < 0 && errno == EINVAL) {
            *err = _ECONNRESET;
        }
    }
}

// sock_read / sock_write: behave exactly like realfs_read / realfs_write
// (a single host read/write call, with no poll and no flag change), except
// that EINTR is handled specially: if there is a guest signal pending, we
// surface EINTR back to the guest instead of blindly retrying.
//
// The original realfs_read/realfs_write does `while (errno == EINTR) retry`,
// which swallows the SIGUSR1 wake iSH uses to deliver guest signals into
// blocked host syscalls. Combined with iOS occasionally deferring signal
// delivery (thread suspension on backgrounding), this causes indefinite
// hangs on any blocking socket read/write (git HTTPS, nc, telnet, etc.).
//
// We intentionally do NOT poll, do NOT mess with nonblock flags, and do NOT
// switch to recv/send. This minimizes regression risk — the host I/O path
// is byte-for-byte identical to the original implementation for every case
// except "host syscall got EINTR AND guest has a pending signal", which is
// precisely the bug we need to fix.
static ssize_t sock_read(struct fd *fd, void *buf, size_t size) {
    // read() on a netlink fd is recv() with no flags: bounded, never a bare
    // blocking read() of the backing socketpair.
    if (fd_is_netlink_stub(fd)) {
        char nlbuf[NETLINK_STUB_DGRAM_MAX * 2];
        ssize_t n = netlink_stub_dequeue(fd, 0, nlbuf, sizeof(nlbuf));
        if (n < 0)
            return n;
        size_t copy = (size_t) n < sizeof(nlbuf) ? (size_t) n : sizeof(nlbuf);
        if (copy > size)
            copy = size;
        memcpy(buf, nlbuf, copy);
        return (ssize_t) copy;
    }
    int err = sock_xnet_gate(fd, 0);
    if (err < 0)
        return err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res;
        if (__atomic_load_n(&fd->socket.xudp, __ATOMIC_ACQUIRE) != NULL || (fd->socket.type != SOCK_STREAM_ && netns_apart(fd)) || sock_filters_datagrams(fd)) {
            struct iovec iov = {buf, size};
            struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
            res = sock_host_recvmsg(fd, &msg, 0);
        } else if (fd->socket.domain == AF_LOCAL_ && size > 0) {
            res = unix_host_recv(fd, buf, size, 0, NULL, NULL);
        } else {
            res = read(fd->real_fd, buf, size);
        }
        if (res >= 0) { err = (int)res; break; }
        if (errno != EINTR) { err = errno_map(); break; }
        eintr_count++;
        // EINTR: only surface to guest if there is actually a pending signal
        // that the guest wants to handle. Otherwise retry (matches the
        // original realfs_read behavior for spurious EINTR). Data that is
        // already there still wins, as on Linux (realfs_read_ready).
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            bool pending = !!(current->pending & ~current->blocked);
            unlock(&current->sighand->lock);
            if (pending) {
                ssize_t ready = fd->socket.domain == AF_LOCAL_ && size > 0 ?
                        unix_host_recv(fd, buf, size, MSG_DONTWAIT, NULL, NULL) :
                        realfs_read_ready(fd->real_fd, buf, size);
                err = ready >= 0 ? (int) ready : _EINTR;
                break;
            }
        }
        // no guest signal — retry the host read
    }
    if (eintr_count >= 3 && ish_netdiag() >= 1) {
        printk("NETDIAG sock_read-eintr(pid=%d comm=%s fd=%d) count=%d err=%d\n",
               current->pid, current->comm, fd->real_fd, eintr_count, err);
    }
    sock_translate_err(fd, &err);
    return err;
}

static ssize_t sock_write(struct fd *fd, const void *buf, size_t size) {
    // write()/writev() on a netlink fd is a request like any other (busybox
    // `ip` sends its dump requests this way): answer it, do not push the
    // bytes into the socketpair where nobody reads them.
    if (fd_is_netlink_stub(fd))
        return netlink_stub_reply(fd, buf, size);
    int err = sock_xnet_gate(fd, 0);
    if (err < 0)
        return err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res;
        struct iovec iov = {(void *) buf, size};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        if (!sock_xudp_send(fd) || !xnet_udp_sendmsg(fd, &msg, 0, &res))
            res = write(fd->real_fd, buf, size);
        if (res >= 0) { err = (int)res; break; }
        if (errno != EINTR) { err = errno_map(); break; }
        eintr_count++;
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            bool pending = !!(current->pending & ~current->blocked);
            unlock(&current->sighand->lock);
            if (pending) { err = _EINTR; break; }
        }
    }
    if (eintr_count >= 3 && ish_netdiag() >= 1) {
        printk("NETDIAG sock_write-eintr(pid=%d comm=%s fd=%d) count=%d err=%d\n",
               current->pid, current->comm, fd->real_fd, eintr_count, err);
    }
    sock_translate_err(fd, &err);
    return err;
}

static int sock_close(struct fd *fd) {
    // [STAGE-0 PROBE] release the stub's socketpair write end.
    if (fd->socket.netlink_peer_fd >= 0) {
        netlink_closed(fd);
        close(fd->socket.netlink_peer_fd);
        fd->socket.netlink_peer_fd = -1;
    }
    sockrestart_forget(fd);
    vsock_release(fd);
    netns_closed(fd);
    free(fd->socket.redirects);
    if (fd->socket.xnet != NULL)
        xnet_release(fd);
    if (fd->socket.xudp != NULL)
        xnet_udp_release(fd);
    // FIXME next 3 lines should go in a function like release_unix_names
    inode_release_if_exist(fd->socket.unix_name_inode);
    if (fd->socket.unix_name_abstract != NULL)
        unix_abstract_release(fd->socket.unix_name_abstract);
    lock(&peer_lock);
    unix_forget_peer(fd);
    unlock(&peer_lock);
    if (fd->socket.domain == AF_LOCAL_) {
        lock(&fd->lock);
        struct scm *scm, *tmp;
        list_for_each_entry_safe(&fd->socket.unix_scm, scm, tmp, queue) {
            list_remove(&scm->queue);
            scm_free(scm);
        }
        unlock(&fd->lock);
    }
    return realfs_close(fd);
}

// Interface ioctls (SIOCGIF*), answered from the host's getifaddrs(). Java's
// NetworkInterface enumerates IPv4 interfaces with SIOCGIFCONF and then asks
// for each one's flags, netmask, broadcast and index; failing them made Gradle
// stop at "Could not determine a usable wildcard IP for this machine".
#define SIOCGIFNAME_ 0x8910
#define SIOCGIFCONF_ 0x8912
#define SIOCGIFFLAGS_ 0x8913
#define SIOCSIFFLAGS_ 0x8914
#define SIOCGIFADDR_ 0x8915
#define SIOCGIFBRDADDR_ 0x8919
#define SIOCGIFNETMASK_ 0x891b
#define SIOCGIFMTU_ 0x8921
#define SIOCGIFHWADDR_ 0x8927
#define SIOCGIFINDEX_ 0x8933
#define SIOCETHTOOL_ 0x8946
#define SIOCGIFTXQLEN_ 0x8942
struct ifreq_ {
    char name[16];
    union {
        struct sockaddr_ addr;
        int16_t flags;
        int32_t ivalue;
        struct { addr_t mem_start, mem_end; uint16_t base_addr; uint8_t irq, dma, port; } map;
        char pad[24];
    };
};
struct ifconf_ {
    int32_t len;
    addr_t buf;
};
// struct sockaddr_in: family, port, then the address in network order
static void sock_lo_addr(struct sockaddr_ *sa, uint32_t addr) {
    memset(sa, 0, sizeof(*sa));
    sa->family = AF_INET_;
    uint32_t net = htonl(addr);
    memcpy(sa->data + 2, &net, 4);
}
#ifndef _WIN32

static int ifflags_from_host(unsigned host) {
    static const struct { unsigned host; int linux_; } map[] = {
        {IFF_UP, 0x1}, {IFF_BROADCAST, 0x2}, {IFF_DEBUG, 0x4}, {IFF_LOOPBACK, 0x8},
        {IFF_POINTOPOINT, 0x10}, {IFF_NOTRAILERS, 0x20}, {IFF_RUNNING, 0x40}, {IFF_NOARP, 0x80},
        {IFF_PROMISC, 0x100}, {IFF_ALLMULTI, 0x200}, {IFF_MULTICAST, 0x1000},
    };
    int flags = 0;
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (host & map[i].host)
            flags |= map[i].linux_;
    return flags;
}

static void sockaddr_in_to_guest(struct sockaddr_ *out, const struct sockaddr *in) {
    memset(out, 0, sizeof(*out));
    out->family = AF_INET_;
    if (in != NULL && in->sa_family == AF_INET)
        memcpy(out->data, in->sa_data, sizeof(out->data));   // port, then address
}

static int sock_ifconf(struct ifconf_ *ifc) {
    struct ifaddrs *ifas;
    if (getifaddrs(&ifas) < 0)
        return errno_map();
    int32_t used = 0;
    int err = 0;
    for (struct ifaddrs *ifa = ifas; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (ifc->buf != 0) {
            if (used + (int32_t) sizeof(struct ifreq_) > ifc->len)
                break;
            struct ifreq_ req = {};
            // the loopback is "lo" to the guest, as in netlink and /proc/net
            strncpy(req.name, strcmp(ifa->ifa_name, "lo0") == 0 ? "lo" : ifa->ifa_name, sizeof(req.name) - 1);
            sockaddr_in_to_guest(&req.addr, ifa->ifa_addr);
            if (user_write(ifc->buf + used, &req, sizeof(req))) {
                err = _EFAULT;
                break;
            }
        }
        used += sizeof(struct ifreq_);
    }
    freeifaddrs(ifas);
    if (err < 0)
        return err;
    ifc->len = used;
    return 0;
}

static int sock_ifreq(int cmd, struct ifreq_ *req) {
    if (cmd == SIOCGIFNAME_) {   // if_indextoname()
        char host_name[IF_NAMESIZE];
        if (req->ivalue <= 0 || if_indextoname(req->ivalue, host_name) == NULL)
            return _ENODEV;
        strncpy(req->name, strcmp(host_name, "lo0") == 0 ? "lo" : host_name, sizeof(req->name));
        return 0;
    }
    char name[sizeof(req->name) + 1] = {};
    memcpy(name, req->name, sizeof(req->name));
#if defined(__APPLE__)
    if (strcmp(name, "lo") == 0)
        strcpy(name, "lo0");
#endif
    if (cmd == SIOCGIFINDEX_) {
        unsigned index = if_nametoindex(name);
        if (index == 0)
            return _ENODEV;
        req->ivalue = index;
        return 0;
    }
    struct ifaddrs *ifas;
    if (getifaddrs(&ifas) < 0)
        return errno_map();
    int err = _ENODEV;
    for (struct ifaddrs *ifa = ifas; ifa != NULL; ifa = ifa->ifa_next) {
        if (strcmp(ifa->ifa_name, name) != 0 || ifa->ifa_addr == NULL)
            continue;
        int family = ifa->ifa_addr->sa_family;
        if (cmd == SIOCGIFFLAGS_) {   // on every entry; not every interface has an AF_LINK one
            req->flags = ifflags_from_host(ifa->ifa_flags);
            err = 0;
#if defined(__APPLE__)
        } else if (family == AF_LINK) {
            struct sockaddr_dl *dl = (struct sockaddr_dl *) ifa->ifa_addr;
            struct if_data *data = ifa->ifa_data;
            if (cmd == SIOCGIFMTU_ && data != NULL) {
                req->ivalue = data->ifi_mtu;
                err = 0;
            } else if (cmd == SIOCGIFTXQLEN_) {
                req->ivalue = 1000;
                err = 0;
            } else if (cmd == SIOCGIFHWADDR_) {
                memset(&req->addr, 0, sizeof(req->addr));
                req->addr.family = (ifa->ifa_flags & IFF_LOOPBACK) ? 772 : 1;   // ARPHRD_LOOPBACK, ARPHRD_ETHER
                if (dl->sdl_alen == 6)
                    memcpy(req->addr.data, LLADDR(dl), 6);
                err = 0;
            }
#else
        } else if (family == AF_PACKET) {   // Linux: the link entry
            const struct sockaddr_ll *ll = (const struct sockaddr_ll *) (void *) ifa->ifa_addr;
            if (cmd == SIOCGIFMTU_) {
                struct ifreq ifr = {0};
                snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
                int probe = host_socket(AF_INET, SOCK_DGRAM, 0);
                if (probe >= 0 && ioctl(probe, SIOCGIFMTU, &ifr) == 0) {
                    req->ivalue = ifr.ifr_mtu;
                    err = 0;
                }
                if (probe >= 0)
                    close(probe);
            } else if (cmd == SIOCGIFTXQLEN_) {
                req->ivalue = 1000;
                err = 0;
            } else if (cmd == SIOCGIFHWADDR_) {
                memset(&req->addr, 0, sizeof(req->addr));
                req->addr.family = (ifa->ifa_flags & IFF_LOOPBACK) ? 772 : 1;   // ARPHRD_LOOPBACK, ARPHRD_ETHER
                if (ll->sll_halen == 6)
                    memcpy(req->addr.data, ll->sll_addr, 6);
                err = 0;
            }
#endif
        } else if (family == AF_INET) {
            const struct sockaddr *sa = NULL;
            if (cmd == SIOCGIFADDR_)
                sa = ifa->ifa_addr;
            else if (cmd == SIOCGIFNETMASK_)
                sa = ifa->ifa_netmask;
            else if (cmd == SIOCGIFBRDADDR_ && (ifa->ifa_flags & IFF_BROADCAST))
                sa = ifa->ifa_broadaddr;
            if (sa != NULL) {
                sockaddr_in_to_guest(&req->addr, sa);
                err = 0;
            } else if (cmd == SIOCGIFADDR_ || cmd == SIOCGIFNETMASK_ || cmd == SIOCGIFBRDADDR_) {
                err = _EADDRNOTAVAIL;
            }
        }
        if (err == 0)
            break;
    }
    freeifaddrs(ifas);
    return err;
}
#endif

static ssize_t sock_ioctl_size(int cmd) {
    switch (cmd) {
        case SIOCGIFCONF_:
            return sizeof(struct ifconf_);
        case SIOCGIFNAME_: case SIOCGIFFLAGS_: case SIOCGIFADDR_: case SIOCGIFBRDADDR_: case SIOCGIFNETMASK_:
        case SIOCGIFMTU_: case SIOCGIFHWADDR_: case SIOCGIFINDEX_: case SIOCGIFTXQLEN_: case SIOCETHTOOL_: case SIOCSIFFLAGS_:
            return sizeof(struct ifreq_);
    }
    return realfs_ioctl_size(cmd);
}

// With nothing but a loopback: on a host that does not say what it has, and in a
// network namespace.
static int sock_lo_ioctl(int cmd, void *arg) {
    const bool up = net_ns_lo_is_up();
    if (cmd == SIOCGIFCONF_) {
        struct ifconf_ *conf = arg;
        struct ifreq_ lo = {.name = "lo"};
        sock_lo_addr(&lo.addr, 0x7f000001);
        if (!up) {
            conf->len = 0;
            return 0;
        }
        if (conf->buf == 0) {
            conf->len = sizeof(lo);
            return 0;
        }
        if (conf->len < (int32_t) sizeof(lo)) {
            conf->len = 0;
            return 0;
        }
        if (user_write(conf->buf, &lo, sizeof(lo)))
            return _EFAULT;
        conf->len = sizeof(lo);
        return 0;
    }
    if (cmd != SIOCGIFCONF_) {
        struct ifreq_ *req = arg;
        if (cmd == SIOCGIFNAME_) {
            if (req->ivalue != 1)
                return _ENODEV;
            strncpy(req->name, "lo", sizeof(req->name));
            return 0;
        }
        if (strncmp(req->name, "lo", sizeof(req->name)) != 0)
            return _ENODEV;
        if (cmd == SIOCSIFFLAGS_)
            return net_ns_set_lo(req->flags & 0x1);
        if (!up && (cmd == SIOCGIFADDR_ || cmd == SIOCGIFBRDADDR_ || cmd == SIOCGIFNETMASK_))
            return _EADDRNOTAVAIL;
        memset(req->pad, 0, sizeof(req->pad));
        switch (cmd) {
            case SIOCGIFFLAGS_: req->flags = up ? 0x1 | 0x8 | 0x40 : 0x8; break;   // IFF_UP, IFF_LOOPBACK, IFF_RUNNING
            case SIOCGIFADDR_: sock_lo_addr(&req->addr, 0x7f000001); break;
            case SIOCGIFBRDADDR_: sock_lo_addr(&req->addr, 0); break;
            case SIOCGIFNETMASK_: sock_lo_addr(&req->addr, 0xff000000); break;
            case SIOCGIFMTU_: req->ivalue = 65536; break;
            case SIOCGIFHWADDR_: req->addr.family = 772; break;   // ARPHRD_LOOPBACK, all zeroes
            case SIOCGIFINDEX_: req->ivalue = 1; break;
        }
        return 0;
    }
    return _EINVAL;
}
static int sock_ioctl(struct fd *fd, int cmd, void *arg) {
    // No ethtool: the answer for an interface without a driver for it (lo on
    // Linux). psutil's net_if_stats takes this one and stops at any other.
    if (cmd == SIOCETHTOOL_)
        return _EOPNOTSUPP;
#ifdef _WIN32
    const bool lo_only = true;
#else
    const bool lo_only = net_ns_is_apart();
#endif
    if (cmd == SIOCSIFFLAGS_ && !lo_only)
        return _EPERM;      // the host's
    if (lo_only && (cmd == SIOCGIFCONF_ || (sock_ioctl_size(cmd) == sizeof(struct ifreq_) && realfs_ioctl_size(cmd) < 0)))
        return sock_lo_ioctl(cmd, arg);
#ifndef _WIN32
    switch (cmd) {
        case SIOCGIFCONF_:
            return sock_ifconf(arg);
        case SIOCGIFNAME_: case SIOCGIFFLAGS_: case SIOCGIFADDR_: case SIOCGIFBRDADDR_: case SIOCGIFNETMASK_:
        case SIOCGIFMTU_: case SIOCGIFHWADDR_: case SIOCGIFINDEX_: case SIOCGIFTXQLEN_:
            return sock_ifreq(cmd, arg);
    }
#endif
    return realfs_ioctl(fd, cmd, arg);
}

const struct fd_ops socket_fdops = {
    .read = sock_read,
    .write = sock_write,
    .close = sock_close,
    .poll = realfs_poll,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
    .ioctl_size = sock_ioctl_size,
    .ioctl = sock_ioctl,
};

#if defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
static struct socket_call {
    syscall_t func;
    int args;
} socket_calls[] = {
    {NULL},
    {(syscall_t) sys_socket, 3},
    {(syscall_t) sys_bind, 3},
    {(syscall_t) sys_connect, 3},
    {(syscall_t) sys_listen, 2},
    {(syscall_t) sys_accept, 3},
    {(syscall_t) sys_getsockname, 3},
    {(syscall_t) sys_getpeername, 3},
    {(syscall_t) sys_socketpair, 4},
    {(syscall_t) sys_send, 4}, // send
    {(syscall_t) sys_recv, 4}, // recv
    {(syscall_t) sys_sendto, 6},
    {(syscall_t) sys_recvfrom, 6},
    {(syscall_t) sys_shutdown, 2},
    {(syscall_t) sys_setsockopt, 5},
    {(syscall_t) sys_getsockopt, 5},
    {(syscall_t) sys_sendmsg, 3},
    {(syscall_t) sys_recvmsg, 3},
    {(syscall_t) sys_accept4, 4},
    {(syscall_t) sys_recvmmsg, 5},
    {(syscall_t) sys_sendmmsg, 4},
};

int_t sys_socketcall(dword_t call_num, addr_t args_addr) {
    STRACE("%d ", call_num);
    if (call_num < 1 || call_num >= sizeof(socket_calls)/sizeof(socket_calls[0]))
        return _EINVAL;
    struct socket_call call = socket_calls[call_num];
    if (call.func == NULL) {
        FIXME("socketcall %d", call_num);
        return _ENOSYS;
    }

    dword_t args[6];
    if (user_read(args_addr, args, sizeof(dword_t) * call.args))
        return _EFAULT;
    return call.func(args[0], args[1], args[2], args[3], args[4], args[5]);
}
