#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include "kernel/calls.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/real.h"

// TRACE() in this file routes to the `verbose` channel (debug.h's default),
// i.e. compiled out unless DEBUG_verbose is set.
#define DEFAULT_CHANNEL verbose
#include "fs/sock.h"
#include "debug.h"

#define SOCKET_TYPE_MASK 0xf

const struct fd_ops socket_fdops;

// ---------------------------------------------------------------------------
// [STAGE-0 PROBE] Minimal AF_NETLINK stub -- NOT a netlink implementation.
//
// Purpose: answer the single question "once netlink stops returning
// EAFNOSUPPORT, where does a netlink-dependent program die next?".
// Go's netlinkrib() (route ip+net, used by tailscale's netmon) does
// socket(AF_NETLINK) -> bind -> sendto(RTM_GET*) -> recvfrom until NLMSG_DONE.
// This stub makes that sequence terminate with an EMPTY dump: every request
// is answered with a bare NLMSG_DONE carrying the caller's seq/pid, which
// reads as "the route table / link list / addr list is empty".
//
// Deliberately NOT implemented: any real RTM_* payload, rtattr encoding,
// multicast group subscription (bind accepts and ignores nl_groups, so no
// event is ever delivered). Darwin has no AF_NETLINK to forward to, so a real
// implementation must synthesize messages from getifaddrs()/PF_ROUTE -- out of
// scope here. See docs: this is throwaway experimental scaffolding.
//
// On by default; ISH_NETLINK_STUB=0 disables it at runtime.
// ---------------------------------------------------------------------------

#define AF_NETLINK_ 16
#define NETLINK_ROUTE_ 0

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

// A netlink fd is backed by a real host socketpair(AF_UNIX, SOCK_DGRAM):
// fd->real_fd is the guest-facing end, netlink_peer_fd the end this stub
// writes replies into. That buys working poll/epoll/read/close/refcounting
// from the existing socket_fdops machinery for free -- only sendto/recvfrom
// semantics are special-cased.
static int netlink_stub_reply(struct fd *fd, const void *req, size_t req_len) {
    // Answer every well-formed request with an empty dump: one NLMSG_DONE
    // echoing the request's seq and pid. A malformed/short request gets the
    // same treatment (seq=0) rather than an error -- keeps the probe simple.
    uint32_t seq = 0, pid = 0;
    if (req != NULL && req_len >= sizeof(struct nlmsghdr_)) {
        const struct nlmsghdr_ *h = req;
        seq = h->nlmsg_seq;
        pid = h->nlmsg_pid;
    }
    struct nlmsghdr_ done = {
        .nlmsg_len = NLMSG_ALIGN_(sizeof(struct nlmsghdr_)),
        .nlmsg_type = NLMSG_DONE_,
        .nlmsg_flags = 0,
        .nlmsg_seq = seq,
        .nlmsg_pid = pid,
    };
    int peer = fd->socket.netlink_peer_fd;
    if (peer < 0)
        return _EINVAL;
    if (write(peer, &done, sizeof(done)) < 0)
        return errno_map();
    {   // [STAGE-0 PROBE] log the request's RTM type so we can see exactly
        // which netlink queries the guest actually issues.
        uint16_t rtm = 0;
        if (req != NULL && req_len >= sizeof(struct nlmsghdr_))
            rtm = ((const struct nlmsghdr_ *) req)->nlmsg_type;
        const char *name = rtm == 18 ? "RTM_GETLINK" : rtm == 22 ? "RTM_GETADDR" :
                           rtm == 26 ? "RTM_GETROUTE" : "other";
        TRACE("NETLINK_STUB reply NLMSG_DONE seq=%u pid=%u req_type=%u(%s) (empty dump)\n",
               seq, pid, rtm, name);
    }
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

static int netlink_stub_recvmsg(struct fd *sock, addr_t msghdr_addr) {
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
    char buf[4096];
    ssize_t n = read(sock->real_fd, buf, sizeof(buf));
    if (n < 0) return errno_map();

    size_t off = 0;
    for (uint64_t i = 0; i < iovlen && off < (size_t) n; i++) {
        guest_iovec_t iv;
        if (user_get(iov_addr + i * sizeof(iv), iv)) return _EFAULT;
        size_t want = (size_t) iv.len, have = (size_t) n - off;
        if (want > have) want = have;
        if (want && user_write((addr_t) iv.base, buf + off, want)) return _EFAULT;
        off += want;
    }
    if (name_addr != 0 && namelen >= sizeof(struct sockaddr_nl_)) {
        struct sockaddr_nl_ nl = { .nl_family = AF_NETLINK_, .nl_pad = 0,
                                   .nl_pid = 0, .nl_groups = 0 };
        if (user_write(name_addr, &nl, sizeof(nl))) return _EFAULT;
    }
    TRACE("NETLINK_STUB recvmsg -> %zd bytes\n", n);
    return (int) off;
}

static fd_t netlink_stub_socket(dword_t type, dword_t protocol) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0)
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
static void unix_wait_for_peer(struct fd *sock) {
    while (sock->socket.unix_peer == NULL && sock->socket.unix_connect_token != 0)
        wait_for_ignore_signals(&sock->socket.unix_got_peer, &peer_lock, NULL);
}

// [T-ish-host-fd-double-close] Owns sock_fd from here on: on any failure it is
// already closed (f_install() closes the fd it could not install, and with it
// real_fd). Callers used to close() it again, which closes whatever the app
// opened under that number in between.
static fd_t sock_fd_create(int sock_fd, int domain, int type, int protocol) {
    struct fd *fd = adhoc_fd_create(&socket_fdops);
    if (fd == NULL) {
        close(sock_fd);
        return _ENOMEM;
    }
    fd->stat.mode = S_IFSOCK | 0666;
    fd->real_fd = sock_fd;
    fd->socket.domain = domain;
    fd->socket.type = type & SOCKET_TYPE_MASK;
    fd->socket.protocol = protocol;
    fd->socket.netlink_peer_fd = -1; // [STAGE-0 PROBE] only netlink sets this
    if (domain == AF_LOCAL_) {
        cond_init(&fd->socket.unix_got_peer);
        list_init(&fd->socket.unix_scm);
    }
    return f_install(fd, type & ~SOCKET_TYPE_MASK);
}

int_t sys_socket(dword_t domain, dword_t type, dword_t protocol) {
    STRACE("socket(%d, %d, %d)", domain, type, protocol);
    // [STAGE-0 PROBE] AF_NETLINK has no host equivalent (Darwin uses PF_ROUTE),
    // so it never reaches sock_family_to_real -- it is served entirely by the
    // stub above. On unless ISH_NETLINK_STUB=0.
    if (domain == AF_NETLINK_ && ish_netlink_stub_enabled())
        return netlink_stub_socket(type, protocol);
    int real_domain = sock_family_to_real(domain);
    if (real_domain < 0)
        return _EAFNOSUPPORT;
    int real_type = sock_type_to_real(type, protocol);
    if (real_type < 0)
        return _EINVAL;

    // this hack makes mtr work
    if (type == SOCK_RAW_ && protocol == IPPROTO_RAW)
        protocol = IPPROTO_ICMP;

    int sock = socket(real_domain, real_type, protocol);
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

static struct fd *sock_getfd(fd_t sock_fd) {
    struct fd *sock = f_get(sock_fd);
    if (sock == NULL || sock->ops != &socket_fdops)
        return NULL;
    return sock;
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
    struct mount *mount = find_mount_and_trim_path(path);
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
        if (err < 0) {
            mode_t_ mode = 0777;
            struct fs_info *fs = current->fs;
            lock(&fs->lock);
            mode &= ~fs->umask;
            unlock(&fs->lock);
            err = mount->fs->mknod(mount, path, S_IFSOCK | mode, 0);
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
        if (sock_tmp->hash == hash) {
            sock = sock_tmp;
            break;
        }
    }

    if (bind_fd != NULL && sock != NULL) {
        unlock(&unix_abstract_lock);
        return _EEXIST;
    }
    if (bind_fd == NULL && sock == NULL) {
        unlock(&unix_abstract_lock);
        return _ENOENT;
    }

    if (sock == NULL) {
        sock = malloc(sizeof(struct unix_abstract));
        sock->refcount = 0;
        sock->hash = hash;
        sock->socket_id = unix_socket_next_id();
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
        case PF_INET:
            if (*sockaddr_len < sizeof(struct sockaddr_in))
                return _EINVAL;
            break;
        case PF_INET6:
            if (*sockaddr_len < sizeof(struct sockaddr_in6))
                return _EINVAL;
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

static int sockaddr_write(addr_t sockaddr_addr, void *sockaddr, uint_t buffer_len, uint_t *sockaddr_len) {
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
            *sockaddr_len = sizeof(unix_domain_null);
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

int_t sys_bind(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("bind(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    // [STAGE-0 PROBE] netlink bind: accept and ignore. A real implementation
    // would record nl_groups to decide which events to multicast; this stub
    // never delivers events, so there is nothing to record.
    if (fd_is_netlink_stub(sock)) {
        TRACE("NETLINK_STUB bind() accepted (nl_groups ignored, no events)\n");
        return 0;
    }
    struct sockaddr_max_ sockaddr;
    struct inode_data *inode = NULL;
    int err = sockaddr_read_bind(sockaddr_addr, &sockaddr, &sockaddr_len, sock);
    if (err < 0)
        return err;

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
    // On success the inode reference set by sockaddr_read_bind() stays on the fd
    // and is released by the socket destructor. Do NOT overwrite it with the
    // always-NULL local `inode` (doing so leaked the reference on every bind).
    (void) inode;
    return 0;
}

static void fill_cred(struct ucred_ *cred) {
    cred->pid = current->pid;
    cred->uid = current->euid;
    cred->gid = current->egid;
}

int_t sys_connect(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("connect(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    struct sockaddr_max_ sockaddr;
    int err = sockaddr_read(sockaddr_addr, &sockaddr, &sockaddr_len);
    if (err < 0)
        return err;

    err = connect(sock->real_fd, (void *) &sockaddr, sockaddr_len);
    if (err < 0) {
        int ce = errno;
        // Log connect failures except the routine nonblock in-progress case,
        // so VPN / routing issues are visible in user-shared logs. Refused and
        // unreachable are routine too (no IPv6 route, nobody on that port):
        // the program goes on to the next address: log the first few.
        bool routine = ce == ENETUNREACH || ce == EHOSTUNREACH || ce == ECONNREFUSED;
        int diag = ish_netdiag();
        if (ce != EINPROGRESS && ce != EALREADY && diag > 0) {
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
        assert(sock->socket.unix_peer == NULL);
        // Send our token to the other end so accept() can set up the peer
        // pointers; do not wait for it.
        lock(&peer_lock);
        uint64_t token = ++unix_next_token;
        ssize_t res = write(sock->real_fd, &token, sizeof(token));
        if (res == sizeof(token)) {
            sock->socket.unix_connect_token = token;
            list_add_tail(&unix_pending_connects, &sock->socket.unix_pending);
        }
        unlock(&peer_lock);
    }

    return err;
}

int_t sys_listen(fd_t sock_fd, int_t backlog) {
    STRACE("listen(%d, %d)", sock_fd, backlog);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int err = listen(sock->real_fd, backlog);
    if (err < 0)
        return errno_map();
    sockrestart_begin_listen(sock);
    return err;
}

int_t sys_accept(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("accept(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t sockaddr_len = 0;
    if (sockaddr_addr != 0) {
        if (user_get(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
    }

    char sockaddr[sockaddr_len];
    int client;
    do {
        sockrestart_begin_listen_wait(sock);
        errno = 0;
        client = accept(sock->real_fd,
                sockaddr_addr != 0 ? (void *) sockaddr : NULL,
                sockaddr_addr != 0 ? &sockaddr_len : NULL);
        sockrestart_end_listen_wait(sock);
    } while (sockrestart_should_restart_listen_wait() && errno == EINTR);
    if (client < 0)
        return errno_map();

    if (sockaddr_addr != 0) {
        // [T-ish-host-fd-double-close] Neither failure may leak the accepted
        // host socket, and the first used to hand the HOST fd number to the
        // guest as if it were the result.
        int err = sockaddr_write(sockaddr_addr, sockaddr, sizeof(sockaddr), &sockaddr_len);
        if (err >= 0 && user_put(sockaddr_len_addr, sockaddr_len))
            err = _EFAULT;
        if (err < 0) {
            close(client);
            return err;
        }
    }

    fd_t client_f = sock_fd_create(client,
            sock->socket.domain, sock->socket.type, sock->socket.protocol);
    // [T-ish-host-fd-double-close] client is closed already; going on used to
    // f_get() the negative number below and write through the NULL fd.
    if (client_f < 0)
        return client_f;

    if (sock->socket.domain == AF_LOCAL_) {
        lock(&peer_lock);
        struct fd *client_fd = f_get(client_f);
        fill_cred(&client_fd->socket.unix_cred);
        uint64_t token;
        ssize_t res = read(client, &token, sizeof(token));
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
    struct fd *client_fd = f_get(client_f);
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
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t sockaddr_len;
    if (user_get(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    char sockaddr[sockaddr_len];

    // [STAGE-0 PROBE] netlink: report a sockaddr_nl. Go's netlinkrib calls
    // getsockname() to learn the pid the kernel assigned, then matches it
    // against nlmsg_pid on replies. Reporting the backing AF_UNIX address
    // here is what made it fail with EINVAL. pid=0 matches the replies the
    // stub emits (it echoes the request's pid, normally 0).
    if (fd_is_netlink_stub(sock)) {
        struct sockaddr_nl_ nl = { .nl_family = AF_NETLINK_, .nl_pad = 0,
                                   .nl_pid = 0, .nl_groups = 0 };
        dword_t out_len = sizeof(nl);
        if (sockaddr_len < out_len)
            out_len = sockaddr_len;
        if (user_write(sockaddr_addr, &nl, out_len))
            return _EFAULT;
        if (user_put(sockaddr_len_addr, out_len))
            return _EFAULT;
        TRACE("NETLINK_STUB getsockname -> nl_pid=0\n");
        return 0;
    }

    // if this is a unix socket, return the same string passed to bind
    if (sock->socket.domain == PF_LOCAL_) {
        copy_unix_name(sockaddr, &sockaddr_len, sock);
        if (user_write(sockaddr_addr, sockaddr, sizeof(sockaddr)))
            return _EFAULT;
        if (user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
        return 0;
    }

    int res = getsockname(sock->real_fd, (void *) sockaddr, &sockaddr_len);
    if (res < 0)
        return errno_map();

    int err = sockaddr_write(sockaddr_addr, sockaddr, sizeof(sockaddr), &sockaddr_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    return res;
}

int_t sys_getpeername(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("getpeername(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t sockaddr_len;
    if (user_get(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;

    // TODO if this is a unix socket, return the same string the peer passed to
    // bind once the peer pointer is available

    char sockaddr[sockaddr_len];
    int res = getpeername(sock->real_fd, (void *) sockaddr, &sockaddr_len);
    if (res < 0)
        return errno_map();

    int err = sockaddr_write(sockaddr_addr, sockaddr, sizeof(sockaddr), &sockaddr_len);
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
    int err = socketpair(real_domain, real_type, protocol, sockets);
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

int_t sys_sendto(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, dword_t sockaddr_len) {
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    char *buffer = malloc(len + 1);
    if (user_read(buffer_addr, buffer, len))
        return _EFAULT;
    buffer[len] = '\0';
    STRACE("sendto(%d, \"%.100s\", %d, %d, 0x%x, %d)", sock_fd, buffer, len, flags, sockaddr_addr, sockaddr_len);
    // [STAGE-0 PROBE] a netlink request is answered synchronously with an
    // empty dump; the reply is queued into the backing socketpair so the
    // guest's following recvfrom/recvmsg picks it up through the normal path.
    if (fd_is_netlink_stub(sock)) {
        int nl = netlink_stub_reply(sock, buffer, len);
        free(buffer);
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
    }

    ssize_t res = sendto(sock->real_fd, buffer, len, real_flags,
            sockaddr_addr ? (void *) &sockaddr : NULL, sockaddr_len);
    free(buffer);
    if (res < 0)
        return errno_map();
    return res;

error:
    free(buffer);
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
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;
    uint_t sockaddr_len = 0;
    if (sockaddr_len_addr != 0)
        if (user_get(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;

    char *buffer = malloc(len);
    char sockaddr[sockaddr_len];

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
    int host_flags = fcntl(sock->real_fd, F_GETFL, 0);
    bool host_nonblock = (host_flags >= 0) && (host_flags & O_NONBLOCK);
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
                   host_flags, sock->flags);
        for (;;) {
            res = recvfrom(sock->real_fd, buffer, len, real_flags | MSG_DONTWAIT,
                    sockaddr_addr != 0 ? (void *) sockaddr : NULL,
                    sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
            if (res >= 0)
                break;
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                free(buffer);
                return errno_map();
            }
            // EAGAIN: no data yet. Wait (bounded) for readability or a
            // guest signal, then retry.
            int wr = sock_wait_readable(sock->real_fd);
            if (wr < 0) {
                free(buffer);
                return wr;
            }
        }
    } else {
        res = recvfrom(sock->real_fd, buffer, len, real_flags,
                sockaddr_addr != 0 ? (void *) sockaddr : NULL,
                sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
        if (res < 0) {
            free(buffer);
            return errno_map();
        }
    }

    if (user_write(buffer_addr, buffer, len)) {
        free(buffer);
        return _EFAULT;
    }
    free(buffer);
    if (sockaddr_addr != 0) {
        int err = sockaddr_write(sockaddr_addr, sockaddr, sizeof(sockaddr), &sockaddr_len);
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
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    int err = shutdown(sock->real_fd, how);
    if (err < 0)
        return errno_map();
    return 0;
}

#define DEFAULT_TCP_CONGESTION "cubic"

int_t sys_setsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, dword_t value_len) {
    STRACE("setsockopt(%d, %d, %d, 0x%x, %d)", sock_fd, level, option, value_addr, value_len);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    char value[value_len];
    if (user_read(value_addr, value, value_len))
        return _EFAULT;

    // ICMP6_FILTER can only be set on real SOCK_RAW
    if (level == IPPROTO_ICMPV6 && option == ICMP6_FILTER_)
        return 0;
    // IP_MTU_DISCOVER has no equivalent on Darwin
    if (level == IPPROTO_IP && option == IP_MTU_DISCOVER_)
        return 0;
    // Multicast. IP_MULTICAST_ALL is Linux's alone, and JDK 17 sets it on every
    // datagram socket and gives up when that fails (no DatagramSocket at
    // all, so no Gradle daemon). The default it changes (deliver to every
    // socket on the group) only matters with several groups on one port:
    // accepted and ignored. Loop, TTL and the interface take each host's own
    // types and are left at its defaults (loop on, TTL 1, any interface).
    // Joining and leaving a group: struct ip_mreq is the same everywhere
    // (Linux's ip_mreqn begins with it).
    if (level == IPPROTO_IP) {
        switch (option) {
            case IP_MULTICAST_ALL_:
            case IP_MULTICAST_LOOP_:
            case IP_MULTICAST_TTL_:
            case IP_MULTICAST_IF_:
                return 0;
            case IP_ADD_MEMBERSHIP_:
            case IP_DROP_MEMBERSHIP_:
                if (value_len < 8)
                    return _EINVAL;
                if (setsockopt(sock->real_fd, IPPROTO_IP,
                               option == IP_ADD_MEMBERSHIP_ ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, value, 8) < 0)
                    return errno_map();
                return 0;
        }
    }
    // [STAGE-0 PROBE] SO_BINDTODEVICE: bind this socket to a named interface.
    // iSH has no interface model at all (/proc/net/dev is hardcoded dummy
    // data), and Darwin's nearest equivalent is IP_BOUND_IF, which takes an
    // ifindex rather than a name. Go's netns code sets this on every outbound
    // dial, so rejecting it makes ALL dials fail with EINVAL. Accept and
    // ignore: with a single host network path there is nothing to choose
    // between, so unbound behaviour is what the caller wanted anyway.
    if (level == SOL_SOCKET_ && option == SO_BINDTODEVICE_) {
        // Prefix is deliberately NOT "NETLINK_STUB": this has nothing to do
        // with netlink and is NOT covered by ISH_NETLINK_STUB, so the old
        // name implied that disabling the stub would disable this too.
        // TRACE, not printk: Go sets this on EVERY outbound dial, and the
        // unconditional form produced ~512KB of log in a single proxy test.
        TRACE("SOCKOPT SO_BINDTODEVICE ignored (no iface model)\n");
        return 0;
    }
    // TCP_CONGESTION also has no equivalent on Darwin
#if defined(__APPLE__)
    if (level == IPPROTO_TCP && option == TCP_CONGESTION_) {
        if (strncmp(value, DEFAULT_TCP_CONGESTION, sizeof(value)) == 0)
            return 0;
        return _ENOENT;
    }
#endif

    int real_opt = sock_opt_to_real(option, level);
    if (real_opt < 0)
        return _EINVAL;
    int real_level = sock_level_to_real(level);
    if (real_level < 0)
        return _EINVAL;

    // 0 means the option is not implemented, but things rely on it, so we
    // should just ignore attempts to set it.
    if (real_opt == 0)
        return 0;

    int err = setsockopt(sock->real_fd, real_level, real_opt, value, value_len);
    if (err < 0)
        return errno_map();
    return 0;
}

int_t sys_getsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, addr_t len_addr) {
    STRACE("getsockopt(%d, %d, %d, %#x, %#x)", sock_fd, level, option, value_addr, len_addr);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    dword_t value_len;
    if (user_get(len_addr, value_len))
        return _EFAULT;
    char value[value_len];
    if (user_read(value_addr, value, value_len))
        return _EFAULT;

    if (level == SOL_SOCKET_ && (option == SO_DOMAIN_ || option == SO_TYPE_ || option == SO_PROTOCOL_)) {
        dword_t *value_p = (dword_t *) value;
        if (value_len != sizeof(*value_p))
            return _EINVAL;
        if (option == SO_DOMAIN_)
            *value_p = sock->socket.domain;
        else if (option == SO_TYPE_)
            *value_p = sock->socket.type;
        else if (option == SO_PROTOCOL_)
            *value_p = sock->socket.protocol;
    } else if (level == SOL_SOCKET_ && option == SO_PEERCRED_) {
        struct ucred_ *cred = (struct ucred_ *) value;
        if (value_len != sizeof(*cred))
            return _EINVAL;
        lock(&peer_lock);
        unix_wait_for_peer(sock);
        if (sock->socket.domain != AF_LOCAL_ || sock->socket.unix_peer == NULL) {
            cred->pid = 0;
            cred->uid = cred->gid = -1;
        } else {
            *cred = sock->socket.unix_peer->socket.unix_cred;
        }
        unlock(&peer_lock);
    } else if (level == SOL_SOCKET_ && option == SO_ERROR_) {
        if (value_len != sizeof(dword_t))
            return _EINVAL;
        int real_error;
        socklen_t real_error_len = sizeof(real_error);
        int err = getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &real_error, &real_error_len);
        if (err < 0)
            return errno_map();
        *(dword_t *) value = real_error == 0 ? 0 : -err_map(real_error);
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
    } else {
        int real_opt = sock_opt_to_real(option, level);
        if (real_opt < 0)
            return _EINVAL;
        int real_level = sock_level_to_real(level);
        if (real_level < 0)
            return _EINVAL;

        int err = getsockopt(sock->real_fd, real_level, real_opt, value, &value_len);
        if (err < 0)
            return errno_map();
    }

    if (user_put(len_addr, value_len))
        return _EFAULT;
    if (user_put(value_addr, value))
        return _EFAULT;
    return 0;
}

static void scm_free(struct scm *scm) {
    for (unsigned i = 0; i < scm->num_fds; i++)
        fd_close(scm->fds[i]);
    free(scm);
}

int_t sys_sendmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    int err;
    STRACE("sendmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (fd_is_netlink_stub(sock))
        return netlink_stub_sendmsg(sock, msghdr_addr);

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr msg;
    struct msghdr_ msg_fake;
#ifdef GUEST_64BIT
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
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
#endif

    // msg_name
    struct sockaddr_max_ msg_name;
    if (msg_fake.msg_name != 0) {
        int err = sockaddr_read(msg_fake.msg_name, &msg_name, &msg_fake.msg_namelen);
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
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov[i].iov_len = (size_t)msg_iov_fake64[i].len;
        msg_iov[i].iov_base = malloc(msg_iov[i].iov_len);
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
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov[i].iov_len = msg_iov_fake[i].len;
        msg_iov[i].iov_base = malloc(msg_iov_fake[i].len);
        err = _EFAULT;
        if (user_read(msg_iov_fake[i].base, msg_iov[i].iov_base, msg_iov_fake[i].len))
            goto out_free_iov;
    }
#endif

    // msg_control
    uint8_t msg_control_buf[2048];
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
    char real_msg_control[CMSG_SPACE(sizeof(int))]; // only used if actually sending an fd
    if (sock->socket.domain == AF_LOCAL_ && msg_control != NULL && msg_fake.msg_controllen >= sizeof(struct cmsghdr_)) {
        // figure out how many file descriptors we're sending
        uint8_t *mhdr_end = msg_control + msg_fake.msg_controllen;
        unsigned num_fds = 0;
        struct cmsghdr_ *cmsg;
        for (cmsg = (void *) msg_control; cmsg != NULL; cmsg = CMSG_NXTHDR_(cmsg, mhdr_end)) {
            if (cmsg->level != SOL_SOCKET_)
                continue;
            if (cmsg->type != SCM_RIGHTS_)
                return _EINVAL;
            num_fds += (cmsg->len - sizeof(struct cmsghdr_)) / sizeof(fd_t);
        }
        if (num_fds > 253) // *magic*
            return _EINVAL;

        if (num_fds > 0) {
            // send one (1) real fd and put the rest in a struct scm
            static int real_fd = -1;
            if (real_fd == -1) {
                real_fd = open(".", O_RDONLY);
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
            unsigned fd_i = 0;
            for (cmsg = (void *) msg_control; cmsg != NULL; cmsg = CMSG_NXTHDR_(cmsg, mhdr_end)) {
                if (cmsg->level != SOL_SOCKET_)
                    continue;
                fd_t *fds = (void *) cmsg->data;
                for (unsigned i = 0; i < (cmsg->len - sizeof(struct cmsghdr_)) / sizeof(fd_t); i++) {
                    STRACE(" sending fd %d", fds[i]);
                    scm->fds[fd_i++] = fd_retain(f_get(fds[i]));
                }
            }
            lock(&peer_lock);
            unix_wait_for_peer(sock);
            struct fd *peer = sock->socket.unix_peer;
            if (peer == NULL) {
                unlock(&peer_lock);
                err = _EPIPE;
                goto out_free_scm;
            }
            lock(&peer->lock);
            list_add_tail(&peer->socket.unix_scm, &scm->queue);
            unlock(&peer->lock);
            unlock(&peer_lock);
        }
    }

    msg.msg_flags = sock_flags_to_real(msg_fake.msg_flags);
    err = _EINVAL;
    if (msg.msg_flags < 0)
        goto out_free_scm;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        goto out_free_scm;

    err = sendmsg(sock->real_fd, &msg, real_flags);
    if (err < 0) {
        err = errno_map();
        goto out_free_scm;
    }
    goto out_free_iov;

out_free_scm:
    if (scm != NULL) {
        lock(&peer_lock);
        struct fd *peer = sock->socket.unix_peer;
        if (peer != NULL) {
            lock(&peer->lock);
            list_remove_safe(&scm->queue);
            unlock(&peer->lock);
        }
        unlock(&peer_lock);
        scm_free(scm);
    }
out_free_iov:
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++)
        free(msg_iov[i].iov_base);
    return err;
}

int_t sys_recvmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    STRACE("recvmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    struct fd *sock = sock_getfd(sock_fd);
    if (sock == NULL)
        return _EBADF;
    if (fd_is_netlink_stub(sock))
        return netlink_stub_recvmsg(sock, msghdr_addr);

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr_ msg_fake;
#ifdef GUEST_64BIT
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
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
#endif

    struct msghdr msg;

    // msg_name
    char msg_name[msg_fake.msg_namelen];
    if (msg_fake.msg_name != 0) {
        msg.msg_name = msg_name;
        msg.msg_namelen = sizeof(msg_name);
    } else {
        msg.msg_name = NULL;
        msg.msg_namelen = 0;
    }

    char real_msg_control[CMSG_SPACE(sizeof(int))] = {}; // only used if needed
    if (msg_fake.msg_controllen != 0) {
        // msg_control, include room for one (1) fd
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
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov_bases[i] = (addr_t)msg_iov_fake64[i].base;
        msg_iov[i].iov_len = (size_t)msg_iov_fake64[i].len;
        msg_iov[i].iov_base = malloc(msg_iov[i].iov_len);
    }
#else
    struct iovec_ msg_iov_fake[msg_fake.msg_iovlen];
    if (user_get(msg_fake.msg_iov, msg_iov_fake))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = sizeof(msg_iov) / sizeof(msg_iov[0]);
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov[i].iov_len = msg_iov_fake[i].len;
        msg_iov[i].iov_base = malloc(msg_iov_fake[i].len);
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
    int host_flags_rm = fcntl(sock->real_fd, F_GETFL, 0);
    bool host_nonblock_rm = (host_flags_rm >= 0) && (host_flags_rm & O_NONBLOCK);
    bool guest_nonblock_rm = (sock->flags & O_NONBLOCK_) != 0;
    bool should_wait_rm = !(real_flags & MSG_DONTWAIT) && !guest_nonblock_rm && !host_nonblock_rm;

    ssize_t res = -1;
    int err = 0;
    if (should_wait_rm) {
        if (ish_netdiag() >= 2)
            printk("NETDIAG recvmsg-block(pid=%d comm=%s fd=%d real=%d gflags=%#x hflags=%#x sflags=%#x)\n",
                   current->pid, current->comm, sock_fd, sock->real_fd,
                   (unsigned)flags, host_flags_rm, sock->flags);
        for (;;) {
            res = recvmsg(sock->real_fd, &msg, real_flags | MSG_DONTWAIT);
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
        res = recvmsg(sock->real_fd, &msg, real_flags);
        if (res < 0)
            err = errno_map();
    }
    // don't return err quite yet, there are outstanding mallocs

    // msg_iovec (changed)
    // copy as many bytes as were received, according to the return value
    size_t n = res;
    if (res < 0)
        n = 0;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        size_t chunk_size = msg_iov[i].iov_len;
        if (chunk_size > n)
            chunk_size = n;
        if (chunk_size > 0) {
#ifdef GUEST_64BIT
            if (user_write(msg_iov_bases[i], msg_iov[i].iov_base, chunk_size))
#else
            if (user_write(msg_iov_fake[i].base, msg_iov[i].iov_base, chunk_size))
#endif
                return _EFAULT;
        }
        n -= chunk_size;
        free(msg_iov[i].iov_base);
    }

    // msg_control (changed)
    msg_fake.msg_controllen = 0;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (sock->socket.domain == AF_LOCAL_ && cmsg != NULL &&
            cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
        int dummy_fd = ((int *) CMSG_DATA(cmsg))[0];
        close(dummy_fd);

        lock(&sock->lock);
        assert(!list_empty(&sock->socket.unix_scm));
        struct scm *scm = list_first_entry(&sock->socket.unix_scm, struct scm, queue);
        list_remove(&scm->queue);
        unlock(&sock->lock);

        if (res < 0) {
            scm_free(scm);
            return err;
        }

        uint8_t msg_control[sizeof(struct cmsghdr_) + scm->num_fds * sizeof(fd_t)];
        struct cmsghdr_ *cmsg = (void *) msg_control;
        cmsg->len = sizeof(msg_control);
        cmsg->level = SOL_SOCKET_;
        cmsg->type = SCM_RIGHTS_;
        fd_t *fds = (void *) cmsg->data;
        for (unsigned i = 0; i < scm->num_fds; i++) {
            fds[i] = f_install(scm->fds[i], 0);
            STRACE(" receiving fd %d", fds[i]);
        }
        if (user_write(msg_fake.msg_control, cmsg, cmsg->len))
            return _EFAULT;
        msg_fake.msg_controllen = msg.msg_controllen;
    }

    // by now the iovecs and scm have been freed so we can return
    if (res < 0)
        return err;

    // msg_name (changed)
    if (msg.msg_name != 0) {
        int err = sockaddr_write(msg_fake.msg_name, msg.msg_name, sizeof(msg_name), &msg.msg_namelen);
        if (err < 0)
            return err;
    }
    msg_fake.msg_namelen = msg.msg_namelen;

    // msg_flags (changed)
    msg_fake.msg_flags = sock_flags_from_real(msg.msg_flags);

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
    int err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res = read(fd->real_fd, buf, size);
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
                ssize_t ready = realfs_read_ready(fd->real_fd, buf, size);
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
    // a netlink request written with write() (busybox ip) gets the same
    // empty reply as one sent with send/sendmsg, or the reader waits forever
    if (fd_is_netlink_stub(fd))
        return netlink_stub_reply(fd, buf, size);
    int err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res = write(fd->real_fd, buf, size);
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
        close(fd->socket.netlink_peer_fd);
        fd->socket.netlink_peer_fd = -1;
    }
    sockrestart_end_listen(fd);
    // FIXME next 3 lines should go in a function like release_unix_names
    inode_release_if_exist(fd->socket.unix_name_inode);
    if (fd->socket.unix_name_abstract != NULL)
        unix_abstract_release(fd->socket.unix_name_abstract);
    lock(&peer_lock);
    struct fd *peer = fd->socket.unix_peer;
    if (peer != NULL)
        peer->socket.unix_peer = NULL;
    if (fd->socket.unix_connect_token != 0)
        list_remove(&fd->socket.unix_pending);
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

// Interfaces through ioctl (SIOCGIFCONF and friends): there is one, lo,
// 127.0.0.1/8, up. Programs that list interfaces before they do anything
// (the JDK's NetworkInterface, ifconfig) otherwise fail at the first call.
#define SIOCGIFCONF_ 0x8912
#define SIOCGIFFLAGS_ 0x8913
#define SIOCGIFADDR_ 0x8915
#define SIOCGIFBRDADDR_ 0x8919
#define SIOCGIFNETMASK_ 0x891b
#define SIOCGIFMTU_ 0x8921
#define SIOCGIFHWADDR_ 0x8927
#define SIOCGIFINDEX_ 0x8933
struct ifreq_ {
    char name[16];
    union {
        struct sockaddr_ addr;
        uint16_t flags;
        int32_t ivalue;
        char pad[24];
    };
};
struct ifconf_ {
    int32_t len;
    int32_t pad;
    addr_t buf;
};
// struct sockaddr_in: family, port, then the address in network order
static void sock_lo_addr(struct sockaddr_ *sa, uint32_t addr) {
    memset(sa, 0, sizeof(*sa));
    sa->family = AF_INET_;
    uint32_t net = htonl(addr);
    memcpy(sa->data + 2, &net, 4);
}

static ssize_t sock_ioctl_size(int cmd) {
    switch (cmd) {
        case SIOCGIFCONF_: return sizeof(struct ifconf_);
        case SIOCGIFFLAGS_: case SIOCGIFADDR_: case SIOCGIFBRDADDR_: case SIOCGIFNETMASK_:
        case SIOCGIFMTU_: case SIOCGIFHWADDR_: case SIOCGIFINDEX_:
            return sizeof(struct ifreq_);
    }
    return realfs_ioctl_size(cmd);
}

static int sock_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd == SIOCGIFCONF_) {
        struct ifconf_ *conf = arg;
        struct ifreq_ lo = {.name = "lo"};
        sock_lo_addr(&lo.addr, 0x7f000001);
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
    if (sock_ioctl_size(cmd) == sizeof(struct ifreq_) && realfs_ioctl_size(cmd) < 0) {
        struct ifreq_ *req = arg;
        if (strncmp(req->name, "lo", sizeof(req->name)) != 0)
            return _ENODEV;
        memset(req->pad, 0, sizeof(req->pad));
        switch (cmd) {
            case SIOCGIFFLAGS_: req->flags = 0x1 | 0x8 | 0x40; break;   // IFF_UP, IFF_LOOPBACK, IFF_RUNNING
            case SIOCGIFADDR_: sock_lo_addr(&req->addr, 0x7f000001); break;
            case SIOCGIFBRDADDR_: sock_lo_addr(&req->addr, 0); break;
            case SIOCGIFNETMASK_: sock_lo_addr(&req->addr, 0xff000000); break;
            case SIOCGIFMTU_: req->ivalue = 65536; break;
            case SIOCGIFHWADDR_: req->addr.family = 772; break;   // ARPHRD_LOOPBACK, all zeroes
            case SIOCGIFINDEX_: req->ivalue = 1; break;
        }
        return 0;
    }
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
