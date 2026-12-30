// Sockets, on Winsock. They are never blocking there; what blocks here waits
// with nt_poll(), which a signal ends.
#include "platform/nt/nt.h"
#include <iphlpapi.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <netioapi.h>
#include <stdarg.h>
#include <stdio.h>

static INIT_ONCE winsock_once = INIT_ONCE_STATIC_INIT;
static LPFN_WSARECVMSG receive_message;
static LPFN_WSASENDMSG send_message;
static BOOL CALLBACK winsock_start(PINIT_ONCE once, void *a, void **b) {
    (void) once, (void) a, (void) b;
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET s = WSASocketW(AF_INET, SOCK_DGRAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    DWORD got;
    GUID receive = WSAID_WSARECVMSG, send = WSAID_WSASENDMSG;
    WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &receive, sizeof(receive), &receive_message, sizeof(receive_message), &got, NULL, NULL);
    WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &send, sizeof(send), &send_message, sizeof(send_message), &got, NULL, NULL);
    closesocket(s);
    return TRUE;
}
void nt_winsock(void) { InitOnceExecuteOnce(&winsock_once, winsock_start, NULL, NULL); }

int nt_errno_wsa(int error) {
    switch (error) {
    case 0: return 0;
    case WSAEWOULDBLOCK: return EAGAIN;
    case WSAEINPROGRESS: return EINPROGRESS;
    case WSAEALREADY: return EALREADY;
    case WSAENOTSOCK: return ENOTSOCK;
    case WSAEDESTADDRREQ: return EDESTADDRREQ;
    case WSAEMSGSIZE: return EMSGSIZE;
    case WSAEPROTOTYPE: return EPROTOTYPE;
    case WSAENOPROTOOPT: return ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT: return PX_ESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP: return EOPNOTSUPP;
    case WSAEAFNOSUPPORT: return EAFNOSUPPORT;
    case WSAEADDRINUSE: return EADDRINUSE;
    case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
    case WSAENETDOWN: return ENETDOWN;
    case WSAENETUNREACH: return ENETUNREACH;
    case WSAENETRESET: return ENETRESET;
    case WSAECONNABORTED: return ECONNABORTED;
    case WSAECONNRESET: return ECONNRESET;
    case WSAENOBUFS: return ENOBUFS;
    case WSAEISCONN: return EISCONN;
    case WSAENOTCONN: return ENOTCONN;
    case WSAESHUTDOWN: return EPIPE;
    case WSAETIMEDOUT: return ETIMEDOUT;
    case WSAECONNREFUSED: return ECONNREFUSED;
    case WSAEHOSTDOWN: return PX_EHOSTDOWN;
    case WSAEHOSTUNREACH: return EHOSTUNREACH;
    case WSAEACCES: return EACCES;
    case WSAEFAULT: return EFAULT;
    case WSAEINVAL: return EINVAL;
    case WSAEMFILE: return EMFILE;
    case WSAEINTR: return EINTR;
    case WSA_NOT_ENOUGH_MEMORY: return ENOMEM;
    default: return EIO;
    }
}
static int fail_wsa(void) { return fail(nt_errno_wsa(WSAGetLastError())); }

// Addresses: the same but for IPv6's number.
static int to_win(const struct px_sockaddr *addr, px_socklen_t len, SOCKADDR_STORAGE *out) {
    if (addr == NULL || len < 2 || len > sizeof(*out)) {
        errno = EINVAL;
        return -1;
    }
    memset(out, 0, sizeof(*out));
    memcpy(out, addr, len);
    if (addr->sa_family == PX_AF_INET && len >= sizeof(struct sockaddr_in)) {
        memset(((struct sockaddr_in *) out)->sin_zero, 0, 8);
        return sizeof(struct sockaddr_in);
    }
    if (addr->sa_family == PX_AF_INET6 && len >= 24) {
        out->ss_family = AF_INET6;
        return sizeof(struct sockaddr_in6);
    }
    return fail(addr->sa_family == PX_AF_INET || addr->sa_family == PX_AF_INET6 ? EINVAL : EAFNOSUPPORT);
}
static void from_win(const SOCKADDR_STORAGE *in, int in_len, struct px_sockaddr *addr, px_socklen_t *len) {
    if (len == NULL)
        return;
    SOCKADDR_STORAGE copy = *in;
    if (copy.ss_family == AF_INET6)
        copy.ss_family = PX_AF_INET6;
    if (addr != NULL)
        memcpy(addr, &copy, (px_socklen_t) in_len < *len ? (size_t) in_len : *len);
    *len = (px_socklen_t) in_len;
}
// To 0.0.0.0 is to this machine, on Linux.
static void any_to_loopback(SOCKADDR_STORAGE *a) {
    if (a->ss_family == AF_INET && ((struct sockaddr_in *) a)->sin_addr.S_un.S_addr == 0) {
        ((struct sockaddr_in *) a)->sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
    } else if (a->ss_family == AF_INET6) {
        struct in6_addr *in6 = &((struct sockaddr_in6 *) a)->sin6_addr;
        static const uint8_t mapped_any[16] = {[10] = 0xff, 0xff}, mapped_loopback[16] = {[10] = 0xff, 0xff, 127, 0, 0, 1};
        if (IN6_IS_ADDR_UNSPECIFIED(in6))
            *in6 = in6addr_loopback;
        else if (memcmp(in6, mapped_any, 16) == 0)
            memcpy(in6, mapped_loopback, 16);
    }
}
static bool is_loopback(const SOCKADDR_STORAGE *a) {
    if (a->ss_family == AF_INET)
        return (ntohl(((const struct sockaddr_in *) a)->sin_addr.S_un.S_addr) >> 24) == 127;
    const struct in6_addr *in6 = &((const struct sockaddr_in6 *) a)->sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(in6) || (IN6_IS_ADDR_V4MAPPED(in6) && ((const uint8_t *) in6)[12] == 127);
}

static struct nt_ofd *socket_ofd(SOCKET s, int domain, int type, int protocol, int flags) {
    struct nt_ofd *ofd = nt_ofd_new(NT_SOCKET, PX_O_RDWR | flags);
    if (ofd == NULL) {
        closesocket(s);
        return NULL;
    }
    ofd->socket = s;
    ofd->domain = domain;
    ofd->type = type;
    ofd->protocol = protocol;
    DWORD got;
    u_long yes = 1;
    ioctlsocket(s, FIONBIO, &yes);
    // What layered providers wrap: only that can be waited for.
    if (WSAIoctl(s, SIO_BASE_HANDLE, NULL, 0, &ofd->base, sizeof(ofd->base), &got, NULL, NULL) != 0)
        ofd->base = s;
    return ofd;
}

int px_socket(int domain, int type, int protocol) {
    int flags = type & PX_SOCK_NONBLOCK ? PX_O_NONBLOCK : 0;
    type &= 0xf;
    if (domain == PX_AF_UNIX)
        return nt_unix_new(type, flags);
    if (domain != PX_AF_INET && domain != PX_AF_INET6)
        return fail(EAFNOSUPPORT);
    nt_winsock();
    SOCKET s = WSASocketW(domain == PX_AF_INET ? AF_INET : AF_INET6, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET)
        return fail_wsa();
    if (domain == PX_AF_INET6) {
        DWORD no = 0;       // both, as on Linux
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *) &no, sizeof(no));
    }
    if (type == PX_SOCK_DGRAM) {
        // Otherwise a datagram nobody took makes the next read fail. Turned on again by connect().
        BOOL no = FALSE;
        DWORD got;
        WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof(no), NULL, 0, &got, NULL, NULL);
    }
    return nt_fd_new(socket_ofd(s, domain, type, protocol, flags));
}

int px_socket_handle(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    int handle = ofd != NULL && ofd->kind == NT_SOCKET ? (int) ofd->socket : -1;
    nt_put(ofd);
    return handle;
}

void nt_socket_close(struct nt_ofd *ofd) { closesocket(ofd->socket); }

// Winsock has no socketpair(). The two meet over loopback, and whoever else comes to that port first is sent away.
int px_app_pair(int *app, int *fd) {
    nt_winsock();
    const DWORD flags = WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT;
    SOCKET listener = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, flags), a = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, flags), b = INVALID_SOCKET;
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK)}, mine, from;
    int size = sizeof(at), mine_size = sizeof(mine);
    BOOL yes = TRUE;
    bool ok = listener != INVALID_SOCKET && a != INVALID_SOCKET &&
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *) &yes, sizeof(yes)) == 0 &&
        bind(listener, (struct sockaddr *) &at, sizeof(at)) == 0 && getsockname(listener, (struct sockaddr *) &at, &size) == 0 &&
        listen(listener, SOMAXCONN) == 0 && connect(a, (struct sockaddr *) &at, sizeof(at)) == 0 &&
        getsockname(a, (struct sockaddr *) &mine, &mine_size) == 0;
    while (ok) {
        size = sizeof(from);
        b = accept(listener, (struct sockaddr *) &from, &size);
        ok = b != INVALID_SOCKET;
        if (ok && from.sin_port == mine.sin_port && from.sin_addr.S_un.S_addr == mine.sin_addr.S_un.S_addr)
            break;
        if (ok)
            closesocket(b);
    }
    int error = ok ? 0 : nt_errno_wsa(WSAGetLastError());
    if (listener != INVALID_SOCKET)
        closesocket(listener);
    if (ok) {
        setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char *) &yes, sizeof(yes));
        setsockopt(b, IPPROTO_TCP, TCP_NODELAY, (const char *) &yes, sizeof(yes));
        SetHandleInformation((HANDLE) b, HANDLE_FLAG_INHERIT, 0);
        struct nt_ofd *ofd = socket_ofd(b, PX_AF_INET, PX_SOCK_STREAM, 0, 0);
        if (ofd != NULL)
            ofd->connected = true;
        *fd = ofd != NULL ? nt_fd_new(ofd) : -1;
        if (*fd >= 0) {
            *app = (int) a;
            return 0;
        }
        error = errno;
    }
    if (a != INVALID_SOCKET)
        closesocket(a);
    return fail(error);
}
void px_app_close(int app) { closesocket((SOCKET) app); }

// A description that is a socket, of either sort.
static struct nt_ofd *get_socket(int fd) {
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd != NULL && ofd->kind != NT_SOCKET && !(ofd->kind == NT_STREAM && ofd->type != 0)) {
        nt_put(ofd);
        errno = ENOTSOCK;
        return NULL;
    }
    return ofd;
}
static int put_and(struct nt_ofd *ofd, int result) { nt_put(ofd); return result; }

int px_bind(int fd, const struct px_sockaddr *addr, px_socklen_t len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM)
        return put_and(ofd, nt_unix_bind(ofd, (const struct px_sockaddr_un *) addr, len));
    SOCKADDR_STORAGE to;
    int n = to_win(addr, len, &to);
    int result = n < 0 ? -1 : bind(ofd->socket, (struct sockaddr *) &to, n) == 0 ? 0 : fail_wsa();
    return put_and(ofd, result);
}

int px_listen(int fd, int backlog) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM)
        return put_and(ofd, nt_unix_listen(ofd, backlog));
    int result = listen(ofd->socket, backlog < 0 || backlog > 4096 ? SOMAXCONN : backlog);
    if (result != 0 && WSAGetLastError() == WSAEINVAL && ofd->type == PX_SOCK_STREAM && !ofd->connected) {
        // Not bound: Linux picks a port.
        SOCKADDR_STORAGE any = {.ss_family = ofd->domain == PX_AF_INET6 ? AF_INET6 : AF_INET};
        if (bind(ofd->socket, (struct sockaddr *) &any, ofd->domain == PX_AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in)) == 0)
            result = listen(ofd->socket, backlog < 0 || backlog > 4096 ? SOMAXCONN : backlog);
    }
    if (result == 0) {
        ofd->listening = true;
        nt_active(ofd);
    }
    return put_and(ofd, result == 0 ? 0 : fail_wsa());
}

// Waits for events of one socket. False with errno: interrupted, or time is up (EAGAIN).
static bool wait_for_socket(struct nt_ofd *ofd, short events, int64_t timeout_ms) {
    struct nt_poll one = {.ofd = ofd, .events = events};
    int n = nt_poll(&one, 1, timeout_ms > 0 ? timeout_ms * 1000000 : -1, false);
    if (n == 0)
        errno = EAGAIN;
    return n > 0;
}

static int connect_result(struct nt_ofd *ofd) {
    int error = 0, size = sizeof(error);
    getsockopt(ofd->socket, SOL_SOCKET, SO_ERROR, (char *) &error, &size);
    error = nt_errno_wsa(error);
    LONG known = InterlockedExchange(&ofd->connect_error, 0);
    return error != 0 ? error : (int) known;
}

int px_connect(int fd, const struct px_sockaddr *addr, px_socklen_t len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM)
        return put_and(ofd, nt_unix_connect(ofd, (const struct px_sockaddr_un *) addr, len));
    nt_forget_signals(nt_self());
    SOCKADDR_STORAGE to;
    if (ofd->type == PX_SOCK_DGRAM && addr != NULL && addr->sa_family == PX_AF_UNSPEC) {
        SOCKADDR_STORAGE none = {.ss_family = ofd->domain == PX_AF_INET6 ? AF_INET6 : AF_INET};
        connect(ofd->socket, (struct sockaddr *) &none, ofd->domain == PX_AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
        ofd->connected = false;
        return put_and(ofd, 0);
    }
    int n = to_win(addr, len, &to);
    if (n < 0)
        return put_and(ofd, -1);
    any_to_loopback(&to);
    DWORD got;
    if (ofd->type == PX_SOCK_DGRAM) {
        BOOL yes = TRUE;
        WSAIoctl(ofd->socket, SIO_UDP_CONNRESET, &yes, sizeof(yes), NULL, 0, &got, NULL, NULL);
    } else if (!ofd->connecting && is_loopback(&to)) {
        // Windows tries a closed port again for two seconds. On this machine it will not open.
        TCP_INITIAL_RTO_PARAMETERS once = {.Rtt = TCP_INITIAL_RTO_UNSPECIFIED_RTT, .MaxSynRetransmissions = TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
        WSAIoctl(ofd->socket, SIO_TCP_INITIAL_RTO, &once, sizeof(once), NULL, 0, &got, NULL, NULL);
    }
    bool again = ofd->connecting;
    LONG failed = InterlockedExchange(&ofd->connect_error, 0);
    if (again && failed != 0) {     // the attempt before has failed: said now, not tried anew
        ofd->connecting = false;
        return put_and(ofd, fail(failed));
    }
    if (connect(ofd->socket, (struct sockaddr *) &to, n) == 0) {
        ofd->connected = true;
        nt_active(ofd);
        return put_and(ofd, 0);
    }
    int error = WSAGetLastError();
    if (again && error == WSAEINVAL)
        error = WSAEALREADY;
    if (error != WSAEWOULDBLOCK)
        return put_and(ofd, fail(nt_errno_wsa(error)));
    ofd->connecting = true;
    nt_active(ofd);
    if (ofd->flags & PX_O_NONBLOCK)
        return put_and(ofd, fail(EINPROGRESS));
    if (!wait_for_socket(ofd, PX_POLLOUT, ofd->send_timeout))
        return put_and(ofd, errno == EAGAIN ? fail(EINPROGRESS) : -1);
    error = connect_result(ofd);
    ofd->connecting = false;
    ofd->connected = error == 0;
    return put_and(ofd, error == 0 ? 0 : fail(error));
}

int px_accept(int fd, struct px_sockaddr *addr, px_socklen_t *len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM) {
        struct nt_ofd *client = nt_unix_accept(ofd);
        nt_put(ofd);
        if (client == NULL)
            return -1;
        if (addr != NULL && len != NULL) {
            struct px_sockaddr_un none = {.sun_family = PX_AF_UNIX};
            memcpy(addr, &none, *len < 2 ? *len : 2);
            *len = 2;
        }
        return nt_fd_new(client);
    }
    nt_forget_signals(nt_self());
    for (;;) {
        SOCKADDR_STORAGE from;
        int from_len = sizeof(from);
        SOCKET s = accept(ofd->socket, (struct sockaddr *) &from, &from_len);
        if (s != INVALID_SOCKET) {
            nt_active(ofd);
            SetHandleInformation((HANDLE) s, HANDLE_FLAG_INHERIT, 0);
            struct nt_ofd *client = socket_ofd(s, ofd->domain, ofd->type, ofd->protocol, 0);
            nt_put(ofd);
            if (client == NULL)
                return -1;
            client->connected = true;
            from_win(&from, from_len, addr, len);
            return nt_fd_new(client);
        }
        int error = WSAGetLastError();
        if (error == WSAECONNRESET)     // gone before it was taken
            continue;
        if (error != WSAEWOULDBLOCK || (ofd->flags & PX_O_NONBLOCK))
            return put_and(ofd, fail(nt_errno_wsa(error)));
        if (!wait_for_socket(ofd, PX_POLLIN, ofd->receive_timeout))
            return put_and(ofd, -1);
    }
}

int px_getsockname(int fd, struct px_sockaddr *addr, px_socklen_t *len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM)
        return put_and(ofd, nt_unix_name(ofd, false, addr, len));
    SOCKADDR_STORAGE name = {0};
    int n = sizeof(name);
    if (getsockname(ofd->socket, (struct sockaddr *) &name, &n) != 0) {
        if (WSAGetLastError() != WSAEINVAL)
            return put_and(ofd, fail_wsa());
        name.ss_family = ofd->domain == PX_AF_INET6 ? AF_INET6 : AF_INET;     // not bound yet
        n = ofd->domain == PX_AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    }
    from_win(&name, n, addr, len);
    return put_and(ofd, 0);
}
int px_getpeername(int fd, struct px_sockaddr *addr, px_socklen_t *len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    if (ofd->kind == NT_STREAM)
        return put_and(ofd, nt_unix_name(ofd, true, addr, len));
    SOCKADDR_STORAGE name = {0};
    int n = sizeof(name);
    if (getpeername(ofd->socket, (struct sockaddr *) &name, &n) != 0)
        return put_and(ofd, fail_wsa());
    from_win(&name, n, addr, len);
    return put_and(ofd, 0);
}
int px_shutdown(int fd, int how) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    int result = ofd->kind == NT_STREAM ? nt_unix_shutdown(ofd, how) : shutdown(ofd->socket, how) == 0 ? 0 : fail_wsa();
    if (result == 0) {
        if (how != SD_RECEIVE)
            ofd->sent_end = true;
        nt_active(ofd);
    }
    return put_and(ofd, result);
}

// Data

#define BUFFERS 64
static DWORD to_buffers(const struct px_msghdr *msg, WSABUF *buffers, size_t skip, bool writing, size_t *total) {
    DWORD n = 0;
    *total = 0;
    for (size_t i = 0; i < msg->msg_iovlen && n < BUFFERS; i++) {
        struct px_iovec v = msg->msg_iov[i];
        if (skip >= v.iov_len) {
            skip -= v.iov_len;
            continue;
        }
        v.iov_base = (char *) v.iov_base + skip;
        v.iov_len -= skip;
        skip = 0;
        if (v.iov_len > 1u << 30)
            v.iov_len = 1u << 30;
        nt_touch(v.iov_base, v.iov_len, !writing);
        buffers[n++] = (WSABUF) {(ULONG) v.iov_len, v.iov_base};
        *total += v.iov_len;
    }
    return n;
}

// Winsock's control messages to Linux's: the same header, other numbers, IPv4's info another way round.
static size_t control_from_win(const WSABUF *in, char *out, size_t room, int *flags) {
    size_t used = 0;
    WSAMSG msg = {.Control = *in};
    for (WSACMSGHDR *c = WSA_CMSG_FIRSTHDR(&msg); c != NULL; c = WSA_CMSG_NXTHDR(&msg, c)) {
        struct { struct px_cmsghdr header; union { struct px_in_pktinfo v4; struct px_in6_pktinfo v6; int value; char room[32]; }; } o = {0};
        size_t size;
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            const IN_PKTINFO *info = (const IN_PKTINFO *) WSA_CMSG_DATA(c);
            o.header.cmsg_level = 0, o.header.cmsg_type = PX_IP_PKTINFO;
            o.v4.ipi_ifindex = (int) info->ipi_ifindex;
            memcpy(&o.v4.ipi_addr, &info->ipi_addr, 4);
            memcpy(&o.v4.ipi_spec_dst, &info->ipi_addr, 4);
            size = sizeof(o.v4);
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
            const IN6_PKTINFO *info = (const IN6_PKTINFO *) WSA_CMSG_DATA(c);
            o.header.cmsg_level = 41, o.header.cmsg_type = PX_IPV6_PKTINFO;
            memcpy(&o.v6.ipi6_addr, &info->ipi6_addr, 16);
            o.v6.ipi6_ifindex = info->ipi6_ifindex;
            size = sizeof(o.v6);
        } else if (c->cmsg_level == IPPROTO_IP && (c->cmsg_type == IP_TTL || c->cmsg_type == IP_TOS)) {
            o.header.cmsg_level = 0, o.header.cmsg_type = c->cmsg_type == IP_TTL ? PX_IP_TTL : PX_IP_TOS;
            o.value = *(const int *) (void *) WSA_CMSG_DATA(c);
            size = sizeof(int);
        } else {
            continue;
        }
        o.header.cmsg_len = sizeof(o.header) + size;
        size_t space = (o.header.cmsg_len + 7) & ~7ull;
        if (used + space > room) {
            *flags |= PX_MSG_CTRUNC;
            break;
        }
        memcpy(out + used, &o, space);
        used += space;
    }
    return used;
}

ssize_t nt_socket_receive(struct nt_ofd *ofd, struct px_msghdr *msg, int flags) {
    if (flags & ~(PX_MSG_OOB | PX_MSG_PEEK | PX_MSG_DONTWAIT | PX_MSG_WAITALL | PX_MSG_TRUNC | PX_MSG_NOSIGNAL | PX_MSG_DONTROUTE))
        return fail(EOPNOTSUPP);
    bool wait = !(ofd->flags & PX_O_NONBLOCK) && !(flags & PX_MSG_DONTWAIT);
    bool message = ofd->type != PX_SOCK_STREAM && msg->msg_control != NULL && msg->msg_controllen > 0 && receive_message != NULL;
    size_t done = 0;
    size_t room = msg->msg_controllen;
    msg->msg_flags = 0;
    msg->msg_controllen = 0;
    nt_forget_signals(nt_self());
    for (;;) {
        WSABUF buffers[BUFFERS];
        size_t total;
        DWORD count = to_buffers(msg, buffers, done, false, &total), got = 0;
        DWORD how = (flags & PX_MSG_PEEK ? MSG_PEEK : 0) | (flags & PX_MSG_OOB ? MSG_OOB : 0);
        SOCKADDR_STORAGE from = {0};
        int from_len = sizeof(from), result;
        char control[256] __attribute__((aligned(8)));
        WSAMSG win = {.name = (struct sockaddr *) &from, .namelen = sizeof(from), .lpBuffers = buffers, .dwBufferCount = count,
            .Control = {sizeof(control), control}, .dwFlags = how};
        if (count == 0 && ofd->type == PX_SOCK_STREAM)
            return 0;
        if (message)
            result = receive_message(ofd->socket, &win, &got, NULL, NULL);
        else
            result = WSARecvFrom(ofd->socket, buffers, count, &got, &how, (struct sockaddr *) &from, &from_len, NULL, NULL);
        int error = result == 0 ? 0 : WSAGetLastError();
        if (error == WSAEMSGSIZE) {     // the rest of the datagram is gone, as on Linux
            msg->msg_flags |= PX_MSG_TRUNC;
            got = (DWORD) total;
            error = 0;
        }
        if (error == 0) {
            if (message) {
                from_len = win.namelen;
                if (win.dwFlags & MSG_TRUNC)
                    msg->msg_flags |= PX_MSG_TRUNC;
                msg->msg_controllen = control_from_win(&win.Control, msg->msg_control, room, &msg->msg_flags);
            }
            if (msg->msg_name != NULL) {
                if (ofd->type == PX_SOCK_STREAM)
                    msg->msg_namelen = 0;
                else
                    from_win(&from, from_len, msg->msg_name, &msg->msg_namelen);
            }
            done += got;
            nt_active(ofd);
            if ((flags & PX_MSG_WAITALL) && !(flags & PX_MSG_PEEK) && ofd->type == PX_SOCK_STREAM && got > 0 && got == total && done > 0) {
                size_t whole = 0;
                for (size_t i = 0; i < msg->msg_iovlen; i++)
                    whole += msg->msg_iov[i].iov_len;
                if (done < whole)
                    continue;
            } else if ((flags & PX_MSG_WAITALL) && !(flags & PX_MSG_PEEK) && ofd->type == PX_SOCK_STREAM && got > 0) {
                continue;
            }
            return (ssize_t) done;
        }
        if (error == WSAECONNRESET && ofd->type != PX_SOCK_STREAM) {
            if (!ofd->connected)
                continue;
            return fail(ECONNREFUSED);
        }
        if (error == WSAESHUTDOWN)      // shut down for reading: the end
            return (ssize_t) done;
        if (error != WSAEWOULDBLOCK)
            return done > 0 ? (ssize_t) done : fail(nt_errno_wsa(error));
        if (!wait || !wait_for_socket(ofd, flags & PX_MSG_OOB ? PX_POLLPRI : PX_POLLIN, ofd->receive_timeout)) {
            if (!wait)
                errno = EAGAIN;
            if (done > 0)
                return (ssize_t) done;
            nt_active(ofd);     // it was seen empty: edge-triggered waits begin again
            return -1;
        }
    }
}

ssize_t nt_socket_send(struct nt_ofd *ofd, const struct px_msghdr *msg, int flags) {
    bool wait = !(ofd->flags & PX_O_NONBLOCK) && !(flags & PX_MSG_DONTWAIT);
    SOCKADDR_STORAGE to;
    int to_len = 0;
    if (msg->msg_name != NULL && ofd->type != PX_SOCK_STREAM) {
        to_len = to_win(msg->msg_name, msg->msg_namelen, &to);
        if (to_len < 0)
            return -1;
        any_to_loopback(&to);
    }
    size_t done = 0, whole = 0;
    for (size_t i = 0; i < msg->msg_iovlen; i++)
        whole += msg->msg_iov[i].iov_len;
    nt_forget_signals(nt_self());
    for (;;) {
        WSABUF buffers[BUFFERS];
        size_t total;
        DWORD count = to_buffers(msg, buffers, done, true, &total), sent = 0;
        int result = WSASendTo(ofd->socket, buffers, count, &sent, flags & PX_MSG_OOB ? MSG_OOB : 0, to_len ? (struct sockaddr *) &to : NULL, to_len, NULL, NULL);
        int error = result == 0 ? 0 : WSAGetLastError();
        if (error == 0) {
            done += sent;
            nt_active(ofd);
            if (ofd->type != PX_SOCK_STREAM || done >= whole || !wait)
                return (ssize_t) done;
            continue;
        }
        if (error == WSAECONNRESET && ofd->type != PX_SOCK_STREAM) {
            if (!ofd->connected)
                continue;
            return fail(ECONNREFUSED);
        }
        if (error != WSAEWOULDBLOCK)
            return done > 0 ? (ssize_t) done : fail(error == WSAENOTCONN && ofd->type == PX_SOCK_STREAM ? EPIPE :
                error == WSAENOTCONN ? EDESTADDRREQ : nt_errno_wsa(error));
        if (!wait || !wait_for_socket(ofd, PX_POLLOUT, ofd->send_timeout)) {
            if (!wait)
                errno = EAGAIN;
            if (done > 0)
                return (ssize_t) done;
            nt_active(ofd);
            return -1;
        }
    }
}

ssize_t px_recvmsg(int fd, struct px_msghdr *msg, int flags) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    // Nothing yet, or an error: the caller's header stays as it is, with the
    // room for an address and for control data that the next try needs.
    const struct px_msghdr before = *msg;
    ssize_t n;
    if (ofd->kind == NT_SOCKET) {
        n = nt_socket_receive(ofd, msg, flags);
    } else {
        struct nt_received info = {0};
        n = nt_stream_read(ofd, msg->msg_iov, msg->msg_iovlen, flags, &info);
        int saved = errno;
        size_t room = msg->msg_controllen;
        msg->msg_flags = info.flags;
        msg->msg_controllen = 0;
        if (msg->msg_name != NULL) {
            size_t len = ofd->type == PX_SOCK_DGRAM ? info.from_len : 0;
            memcpy(msg->msg_name, &info.from, len < msg->msg_namelen ? len : msg->msg_namelen);
            msg->msg_namelen = (px_socklen_t) len;
        }
        if (info.passed != NULL) {
            struct { struct px_cmsghdr header; int fd; int pad; } c = {{sizeof(struct px_cmsghdr) + sizeof(int), PX_SOL_SOCKET, 1}, 0, 0};
            if (msg->msg_control != NULL && room >= sizeof(c)) {
                c.fd = nt_fd_new(info.passed);
                memcpy(msg->msg_control, &c, sizeof(c));
                msg->msg_controllen = sizeof(c);
            } else {
                nt_put(info.passed);
                msg->msg_flags |= PX_MSG_CTRUNC;
            }
        }
        errno = saved;
    }
    if (n < 0)
        *msg = before;
    nt_put(ofd);
    return n;
}
ssize_t px_sendmsg(int fd, const struct px_msghdr *msg, int flags) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    ssize_t n;
    if (ofd->kind == NT_SOCKET) {
        n = nt_socket_send(ofd, msg, flags);
    } else {
        struct nt_ofd *passed = NULL;
        const struct px_cmsghdr *c = msg->msg_control;
        if (c != NULL && msg->msg_controllen >= sizeof(*c) + sizeof(int) && c->cmsg_level == PX_SOL_SOCKET && c->cmsg_type == 1) {
            int sent_fd;
            memcpy(&sent_fd, c + 1, sizeof(sent_fd));
            passed = nt_get(sent_fd);
            if (passed == NULL) {
                nt_put(ofd);
                return -1;
            }
        }
        n = nt_stream_write(ofd, msg->msg_iov, msg->msg_iovlen, flags, msg->msg_name, msg->msg_name != NULL ? msg->msg_namelen : 0, passed);
        if (n < 0 || (n == 0 && ofd->type != PX_SOCK_DGRAM))
            nt_put(passed);
    }
    nt_put(ofd);
    return n;
}
ssize_t px_recvfrom(int fd, void *buf, size_t size, int flags, struct px_sockaddr *addr, px_socklen_t *len) {
    struct px_iovec iov = {buf, size};
    struct px_msghdr msg = {.msg_name = addr, .msg_namelen = addr != NULL && len != NULL ? *len : 0, .msg_iov = &iov, .msg_iovlen = 1};
    ssize_t n = px_recvmsg(fd, &msg, flags);
    if (n >= 0 && len != NULL && addr != NULL)
        *len = msg.msg_namelen;
    return n;
}
ssize_t px_sendto(int fd, const void *buf, size_t size, int flags, const struct px_sockaddr *addr, px_socklen_t len) {
    struct px_iovec iov = {(void *) buf, size};
    struct px_msghdr msg = {.msg_name = (void *) addr, .msg_namelen = len, .msg_iov = &iov, .msg_iovlen = 1};
    return px_sendmsg(fd, &msg, flags);
}
ssize_t px_recv(int fd, void *buf, size_t size, int flags) { return px_recvfrom(fd, buf, size, flags, NULL, NULL); }
ssize_t px_send(int fd, const void *buf, size_t size, int flags) { return px_sendto(fd, buf, size, flags, NULL, 0); }

// Options

static int win_option(int level, int option, int *win_level) {
    if (level == 0) {
        *win_level = IPPROTO_IP;
        switch (option) {
        case PX_IP_TOS: return IP_TOS;
        case PX_IP_TTL: return IP_TTL;
        case PX_IP_HDRINCL: return IP_HDRINCL;
        case PX_IP_PKTINFO: return IP_PKTINFO;
        case PX_IP_RECVTTL: return IP_RECVTTL;
        case PX_IP_RECVTOS: return IP_RECVTOS;
        case PX_IP_MULTICAST_IF: return IP_MULTICAST_IF;
        case PX_IP_MULTICAST_TTL: return IP_MULTICAST_TTL;
        case PX_IP_MULTICAST_LOOP: return IP_MULTICAST_LOOP;
        case PX_IP_ADD_MEMBERSHIP: return IP_ADD_MEMBERSHIP;
        case PX_IP_DROP_MEMBERSHIP: return IP_DROP_MEMBERSHIP;
        }
    } else if (level == 41) {
        *win_level = IPPROTO_IPV6;
        switch (option) {
        case PX_IPV6_UNICAST_HOPS: return IPV6_UNICAST_HOPS;
        case PX_IPV6_MULTICAST_IF: return IPV6_MULTICAST_IF;
        case PX_IPV6_MULTICAST_HOPS: return IPV6_MULTICAST_HOPS;
        case PX_IPV6_MULTICAST_LOOP: return IPV6_MULTICAST_LOOP;
        case PX_IPV6_JOIN_GROUP: return IPV6_JOIN_GROUP;
        case PX_IPV6_LEAVE_GROUP: return IPV6_LEAVE_GROUP;
        case PX_IPV6_V6ONLY: return IPV6_V6ONLY;
        case PX_IPV6_RECVPKTINFO: return IPV6_PKTINFO;
        case PX_IPV6_TCLASS: return IPV6_TCLASS;
        }
    } else if (level == 6) {
        *win_level = IPPROTO_TCP;
        switch (option) {
        case PX_TCP_NODELAY: return TCP_NODELAY;
        case PX_TCP_KEEPIDLE: return TCP_KEEPIDLE;
        case PX_TCP_KEEPINTVL: return TCP_KEEPINTVL;
        case PX_TCP_KEEPCNT: return TCP_KEEPCNT;
        case PX_TCP_USER_TIMEOUT: return TCP_MAXRTMS;
        }
    } else if (level == PX_SOL_SOCKET) {
        *win_level = SOL_SOCKET;
        switch (option) {
        case PX_SO_BROADCAST: return SO_BROADCAST;
        case PX_SO_SNDBUF: return SO_SNDBUF;
        case PX_SO_RCVBUF: return SO_RCVBUF;
        case PX_SO_KEEPALIVE: return SO_KEEPALIVE;
        case PX_SO_OOBINLINE: return SO_OOBINLINE;
        }
    }
    return -1;
}

static int bind_to_device(struct nt_ofd *ofd, const char *name) {
    DWORD index = 0;
    if (name[0] != '\0' && (index = nt_interface_index(name)) == 0)
        return fail(ENODEV);
    DWORD v4 = htonl(index);
    int result = setsockopt(ofd->socket, IPPROTO_IP, IP_UNICAST_IF, (const char *) &v4, sizeof(v4));
    if (ofd->domain == PX_AF_INET6)
        result = setsockopt(ofd->socket, IPPROTO_IPV6, IPV6_UNICAST_IF, (const char *) &index, sizeof(index));
    return result == 0 ? 0 : fail_wsa();
}

// Joining a group again is EINVAL to Windows, as is an address that is no group.
static int fail_membership(bool joining_a_group) {
    return joining_a_group && WSAGetLastError() == WSAEINVAL ? fail(EADDRINUSE) : fail_wsa();
}

int px_setsockopt(int fd, int level, int option, const void *value, px_socklen_t len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    int number = 0;
    memcpy(&number, value, len < 4 ? len : 4);
    if (level == PX_SOL_SOCKET && (option == PX_SO_RCVTIMEO || option == PX_SO_SNDTIMEO)) {
        const struct px_timeval *tv = value;
        if (len < sizeof(*tv))
            return put_and(ofd, fail(EINVAL));
        int64_t ms = tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000;
        *(option == PX_SO_RCVTIMEO ? &ofd->receive_timeout : &ofd->send_timeout) = ms;
        return put_and(ofd, 0);
    }
    if (ofd->kind == NT_STREAM)     // nothing else means anything to these
        return put_and(ofd, level == PX_SOL_SOCKET ? 0 : fail(EOPNOTSUPP));
    int win_level = 0, win = win_option(level, option, &win_level), result;
    if (level == PX_SOL_SOCKET) {
        switch (option) {
        case PX_SO_REUSEADDR:
        case PX_SO_REUSEPORT: {
            // On Windows this lets others take a port that is in use, TCP's included. What Linux
            // means by it for TCP, a port with old connections, Windows always allows.
            *(option == PX_SO_REUSEADDR ? &ofd->reuse_addr : &ofd->reuse_port) = number != 0;
            BOOL on = ofd->reuse_addr || ofd->reuse_port;
            result = ofd->type == PX_SOCK_STREAM ? 0 : setsockopt(ofd->socket, SOL_SOCKET, SO_REUSEADDR, (const char *) &on, sizeof(on));
            return put_and(ofd, result == 0 ? 0 : fail_wsa());
        }
        case PX_SO_LINGER: {
            const struct px_linger *l = value;
            if (len < sizeof(*l))
                return put_and(ofd, fail(EINVAL));
            struct linger to = {(u_short) (l->l_onoff != 0), (u_short) (l->l_linger > 65535 ? 65535 : l->l_linger)};
            result = setsockopt(ofd->socket, SOL_SOCKET, SO_LINGER, (const char *) &to, sizeof(to));
            return put_and(ofd, result == 0 ? 0 : fail_wsa());
        }
        case 25: {      // SO_BINDTODEVICE
            char name[17] = {0};
            memcpy(name, value, len < 16 ? len : 16);
            return put_and(ofd, bind_to_device(ofd, name));
        }
        }
    }
    if (level == 6 && option == PX_TCP_MAXSEG)      // Windows keeps its own
        return put_and(ofd, number >= 88 && number <= 32767 ? 0 : fail(EINVAL));
    if (level == 6 && option == PX_TCP_USER_TIMEOUT && number == 0)
        return put_and(ofd, 0);
    if (win < 0)
        return put_and(ofd, fail(ENOPROTOOPT));
    if (level == 0 && (option == PX_IP_ADD_MEMBERSHIP || option == PX_IP_DROP_MEMBERSHIP || option == PX_IP_MULTICAST_IF)) {
        // Winsock takes an index for an address, as 0.0.0.x
        struct px_ip_mreqn m = {0};
        if (len == 4)
            memcpy(&m.imr_address, value, 4);
        else
            memcpy(&m, value, len < sizeof(m) ? len : sizeof(m));
        if (m.imr_ifindex != 0)
            *(uint32_t *) &m.imr_address = htonl((u_long) m.imr_ifindex);
        result = option == PX_IP_MULTICAST_IF ? setsockopt(ofd->socket, IPPROTO_IP, win, (const char *) &m.imr_address, 4)
                                              : setsockopt(ofd->socket, IPPROTO_IP, win, (const char *) &m, 8);
        return put_and(ofd, result == 0 ? 0 : fail_membership(option == PX_IP_ADD_MEMBERSHIP && (*(uint32_t *) &m.imr_multiaddr & 0xf0) == 0xe0));
    }
    if (level == 41 && (option == PX_IPV6_JOIN_GROUP || option == PX_IPV6_LEAVE_GROUP)) {
        result = setsockopt(ofd->socket, win_level, win, value, (int) len);
        return put_and(ofd, result == 0 ? 0 : fail_membership(option == PX_IPV6_JOIN_GROUP && len > 0 && *(const uint8_t *) value == 0xff));
    }
    DWORD n = (DWORD) number;       // Linux takes a byte for some of these
    result = setsockopt(ofd->socket, win_level, win, (const char *) &n, sizeof(n));
    return put_and(ofd, result == 0 ? 0 : fail_wsa());
}

int px_getsockopt(int fd, int level, int option, void *value, px_socklen_t *len) {
    struct nt_ofd *ofd = get_socket(fd);
    if (ofd == NULL)
        return -1;
    int number = 0;
    const void *result = &number;
    size_t size = sizeof(number);
    struct px_timeval tv;
    struct px_linger linger_value;
    if (level == PX_SOL_SOCKET && (option == PX_SO_RCVTIMEO || option == PX_SO_SNDTIMEO)) {
        int64_t ms = option == PX_SO_RCVTIMEO ? ofd->receive_timeout : ofd->send_timeout;
        tv = (struct px_timeval) {ms / 1000, ms % 1000 * 1000};
        result = &tv, size = sizeof(tv);
    } else if (level == PX_SOL_SOCKET && option == PX_SO_TYPE) {
        number = ofd->type;
    } else if (level == PX_SOL_SOCKET && option == PX_SO_ACCEPTCONN) {
        number = ofd->kind == NT_SOCKET ? ofd->listening : nt_unix_listening(ofd);
    } else if (ofd->kind == NT_STREAM) {
        if (level != PX_SOL_SOCKET)
            return put_and(ofd, fail(EOPNOTSUPP));
        if (option == PX_SO_SNDBUF || option == PX_SO_RCVBUF)
            number = 208 * 1024;
    } else if (level == PX_SOL_SOCKET && option == PX_SO_ERROR) {
        number = connect_result(ofd);
    } else if (level == PX_SOL_SOCKET && (option == PX_SO_REUSEADDR || option == PX_SO_REUSEPORT)) {
        number = option == PX_SO_REUSEADDR ? ofd->reuse_addr : ofd->reuse_port;
    } else if (level == PX_SOL_SOCKET && option == PX_SO_LINGER) {
        struct linger l = {0};
        int n = sizeof(l);
        getsockopt(ofd->socket, SOL_SOCKET, SO_LINGER, (char *) &l, &n);
        linger_value = (struct px_linger) {l.l_onoff, l.l_linger};
        result = &linger_value, size = sizeof(linger_value);
    } else if (level == 6 && option == PX_TCP_MAXSEG) {
        number = 1460;
    } else {
        int win_level = 0, win = win_option(level, option, &win_level), n = sizeof(number);
        if (win < 0)
            return put_and(ofd, fail(ENOPROTOOPT));
        if (getsockopt(ofd->socket, win_level, win, (char *) &number, &n) != 0)
            return put_and(ofd, fail_wsa());
    }
    memcpy(value, result, size < *len ? size : *len);
    *len = (px_socklen_t) (size < *len ? size : *len);
    return put_and(ofd, 0);
}

// Interfaces, named as Linux names them: Windows' own names are sentences.

struct nic { ULONG index, type; char name[16]; IP_ADAPTER_ADDRESSES *adapter; };
static IP_ADAPTER_ADDRESSES *adapters(ULONG flags) {
    ULONG size = 32 * 1024;
    for (int attempt = 0; attempt < 5; attempt++) {
        IP_ADAPTER_ADDRESSES *list = malloc(size);
        ULONG error = GetAdaptersAddresses(AF_UNSPEC, flags | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, NULL, list, &size);
        if (error == ERROR_SUCCESS)
            return list;
        free(list);
        if (error != ERROR_BUFFER_OVERFLOW)
            break;
    }
    return NULL;
}
static size_t interfaces(IP_ADAPTER_ADDRESSES *list, struct nic *out, size_t room) {
    size_t n = 0;
    int ethernet = 0, wireless = 0, other = 0;
    for (IP_ADAPTER_ADDRESSES *a = list; a != NULL && n < room; a = a->Next) {
        ULONG index = a->IfIndex ? a->IfIndex : a->Ipv6IfIndex;
        out[n] = (struct nic) {.index = index, .type = a->IfType, .adapter = a};
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            strcpy(out[n].name, "lo");
        else if (a->IfType == IF_TYPE_ETHERNET_CSMACD)
            snprintf(out[n].name, 16, "eth%d", ethernet++);
        else if (a->IfType == IF_TYPE_IEEE80211)
            snprintf(out[n].name, 16, "wlan%d", wireless++);
        else
            snprintf(out[n].name, 16, "tun%d", other++);
        n++;
    }
    return n;
}
#define MAX_INTERFACES 128
unsigned nt_interface_index(const char *name) {
    IP_ADAPTER_ADDRESSES *list = adapters(GAA_FLAG_SKIP_DNS_SERVER);
    struct nic all[MAX_INTERFACES];
    size_t n = interfaces(list, all, MAX_INTERFACES);
    unsigned index = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(all[i].name, name) == 0)
            index = all[i].index;
    free(list);
    return index;
}
unsigned px_if_nametoindex(const char *name) {
    unsigned index = nt_interface_index(name);
    if (index == 0)
        errno = ENODEV;
    return index;
}
char *px_if_indextoname(unsigned index, char *name) {
    IP_ADAPTER_ADDRESSES *list = adapters(GAA_FLAG_SKIP_DNS_SERVER);
    struct nic all[MAX_INTERFACES];
    size_t n = interfaces(list, all, MAX_INTERFACES);
    char *result = NULL;
    for (size_t i = 0; i < n; i++)
        if (all[i].index == index)
            result = strcpy(name, all[i].name);
    free(list);
    if (result == NULL)
        errno = ENXIO;
    return result;
}

struct address { struct px_ifaddrs list; char name[16]; SOCKADDR_STORAGE addr, mask, broadcast; uint32_t stats[24]; };
int px_getifaddrs(struct px_ifaddrs **out) {
    nt_winsock();
    IP_ADAPTER_ADDRESSES *list = adapters(GAA_FLAG_SKIP_DNS_SERVER);
    struct nic all[MAX_INTERFACES];
    size_t n = interfaces(list, all, MAX_INTERFACES);
    struct px_ifaddrs *first = NULL, **last = &first;
    for (size_t i = 0; i < n; i++) {
        IP_ADAPTER_ADDRESSES *a = all[i].adapter;
        unsigned flags = 0x1000;        // IFF_MULTICAST
        if (a->OperStatus == IfOperStatusUp)
            flags |= 1 | 64;            // UP, RUNNING
        if (all[i].type == IF_TYPE_SOFTWARE_LOOPBACK)
            flags = (flags & ~0x1000u) | 8;
        else if (all[i].type == IF_TYPE_ETHERNET_CSMACD || all[i].type == IF_TYPE_IEEE80211)
            flags |= 2;                 // BROADCAST
        else
            flags |= 16;                // POINTOPOINT
        struct address *link = calloc(1, sizeof(*link));
        strcpy(link->name, all[i].name);
        struct px_sockaddr_ll *ll = (struct px_sockaddr_ll *) &link->addr;
        ll->sll_family = PX_AF_PACKET;
        ll->sll_ifindex = (int) all[i].index;
        ll->sll_hatype = all[i].type == IF_TYPE_SOFTWARE_LOOPBACK ? 772 : 1;
        ll->sll_halen = (uint8_t) (a->PhysicalAddressLength > 8 ? 8 : a->PhysicalAddressLength);
        memcpy(ll->sll_addr, a->PhysicalAddress, ll->sll_halen);
        MIB_IF_ROW2 row = {.InterfaceIndex = all[i].index};
        if (GetIfEntry2(&row) == NO_ERROR) {
            link->stats[0] = (uint32_t) row.InUcastPkts, link->stats[1] = (uint32_t) row.OutUcastPkts;
            link->stats[2] = (uint32_t) row.InOctets, link->stats[3] = (uint32_t) row.OutOctets;
        }
        link->list = (struct px_ifaddrs) {.ifa_name = link->name, .ifa_flags = flags, .ifa_addr = (struct px_sockaddr *) &link->addr, .ifa_data = link->stats};
        *last = &link->list;
        last = &link->list.ifa_next;
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u != NULL; u = u->Next) {
            if (u->DadState != IpDadStatePreferred && u->DadState != IpDadStateDeprecated)
                continue;
            struct address *each = calloc(1, sizeof(*each));
            strcpy(each->name, all[i].name);
            px_socklen_t len = sizeof(each->addr);
            from_win((const SOCKADDR_STORAGE *) u->Address.lpSockaddr, u->Address.iSockaddrLength, (struct px_sockaddr *) &each->addr, &len);
            each->mask.ss_family = each->addr.ss_family;
            size_t at = each->addr.ss_family == PX_AF_INET ? offsetof(struct sockaddr_in, sin_addr) : offsetof(struct sockaddr_in6, sin6_addr);
            size_t bytes = each->addr.ss_family == PX_AF_INET ? 4 : 16;
            for (size_t bit = 0; bit < u->OnLinkPrefixLength && bit < bytes * 8; bit++)
                ((uint8_t *) &each->mask)[at + bit / 8] |= (uint8_t) (0x80 >> bit % 8);
            each->list = (struct px_ifaddrs) {.ifa_name = each->name, .ifa_flags = flags, .ifa_addr = (struct px_sockaddr *) &each->addr, .ifa_netmask = (struct px_sockaddr *) &each->mask};
            if ((flags & 2) && bytes == 4) {
                each->broadcast = each->addr;
                for (size_t b = 0; b < 4; b++)
                    ((uint8_t *) &each->broadcast)[at + b] |= (uint8_t) ~((uint8_t *) &each->mask)[at + b];
                each->list.ifa_broadaddr = (struct px_sockaddr *) &each->broadcast;
            }
            *last = &each->list;
            last = &each->list.ifa_next;
        }
    }
    free(list);
    *out = first;
    return 0;
}
void px_freeifaddrs(struct px_ifaddrs *list) {
    while (list != NULL) {
        struct px_ifaddrs *next = list->ifa_next;
        free(container(list, struct address, list));
        list = next;
    }
}

size_t px_name_servers(char *out, size_t size) {
    nt_winsock();
    IP_ADAPTER_ADDRESSES *list = adapters(GAA_FLAG_SKIP_UNICAST);
    size_t n = 0;
    if (size > 0)
        out[0] = '\0';
    for (IP_ADAPTER_ADDRESSES *a = list; a != NULL; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        for (IP_ADAPTER_DNS_SERVER_ADDRESS *d = a->FirstDnsServerAddress; d != NULL; d = d->Next) {
            const struct sockaddr *address = d->Address.lpSockaddr;
            char text[64];
            const void *raw = address->sa_family == AF_INET ? (const void *) &((const struct sockaddr_in *) address)->sin_addr : (const void *) &((const struct sockaddr_in6 *) address)->sin6_addr;
            // A link-local one needs its interface, and Windows lists fec0:0:0:ffff::1 where there is none.
            if (address->sa_family == AF_INET6 && (IN6_IS_ADDR_LINKLOCAL((const struct in6_addr *) raw) || IN6_IS_ADDR_SITELOCAL((const struct in6_addr *) raw)))
                continue;
            if (inet_ntop(address->sa_family, raw, text, sizeof(text)) != NULL && n + strlen(text) + 13 < size)
                n += (size_t) snprintf(out + n, size - n, "nameserver %s\n", text);
        }
    }
    free(list);
    return n;
}

const char *px_inet_ntop(int family, const void *addr, char *buf, px_socklen_t size) { return inet_ntop(family == PX_AF_INET6 ? AF_INET6 : family, addr, buf, size); }
int px_inet_pton(int family, const char *text, void *addr) { return inet_pton(family == PX_AF_INET6 ? AF_INET6 : family, text, addr); }
const struct px_in6_addr px_in6addr_any = {0}, px_in6addr_loopback = {{{[15] = 1}}};

int px_ioctl(int fd, unsigned long cmd, ...) {
    va_list args;
    va_start(args, cmd);
    void *arg = va_arg(args, void *);
    va_end(args);
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL)
        return -1;
    int result = 0;
    if (cmd == 0x541b) {        // FIONREAD
        u_long n = 0;
        if (ofd->kind == NT_SOCKET) {
            result = ioctlsocket(ofd->socket, FIONREAD, &n) == 0 ? 0 : fail_wsa();
        } else if (ofd->kind == NT_STREAM) {
            n = (u_long) nt_stream_available(ofd);
        } else if (ofd->kind == NT_FOREIGN) {
            DWORD available = 0;
            if (!PeekNamedPipe(ofd->handle, NULL, 0, NULL, &available, NULL))
                available = 0;
            n = available;
        } else if (ofd->kind == NT_FILE) {
            LARGE_INTEGER size = {0};
            GetFileSizeEx(ofd->handle, &size);
            n = size.QuadPart > ofd->offset ? (u_long) (size.QuadPart - ofd->offset) : 0;
        } else {
            result = fail(ENOTTY);
        }
        if (result == 0)
            *(int *) arg = (int) n;
    } else if (cmd == 0x8921 && ofd->kind == NT_SOCKET) {   // SIOCGIFMTU: struct ifreq, a name and a number
        IP_ADAPTER_ADDRESSES *list = adapters(GAA_FLAG_SKIP_DNS_SERVER);
        struct nic all[MAX_INTERFACES];
        size_t n = interfaces(list, all, MAX_INTERFACES);
        result = fail(ENODEV);
        for (size_t i = 0; i < n; i++) {
            if (strncmp(all[i].name, arg, 16) == 0) {
                *(int *) ((char *) arg + 16) = all[i].adapter->Mtu > 65536 ? 65536 : (int) all[i].adapter->Mtu;
                result = 0;
            }
        }
        free(list);
    } else {
        result = fail(ENOTTY);
    }
    return put_and(ofd, result);
}
