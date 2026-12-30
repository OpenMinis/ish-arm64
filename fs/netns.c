#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "fs/fd.h"
#include "fs/netns.h"
#include "fs/sock.h"
#include "fs/vsock.h"
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/task.h"

static struct net_ns first_net = {
    .ns = {.refcount = 1, .number = 4026531840u, .type = &net_ns_type},
    .outside = true,
    .lock = LOCK_INITIALIZER,
    .lo_up = true,
    .ports = LIST_INITIALIZER(first_net.ports),
    .cid = VSOCK_CID_FIRST,
};

// A port in a namespace, and the host's that stands for it.
struct net_port {
    struct list ports;
    int type;
    uint16_t number, host;
    bool v6, v6_only;
    struct fd *sock;    // NULL: it is closed, but what it sent may still be read
    time_t closed;
};
#define KEPT_SECONDS 10

static struct ns *net_ns_copy(struct ns *UNUSED(old)) {
    struct net_ns *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &net_ns_type);
    lock_init(&new->lock);
    list_init(&new->ports);
    static _Atomic uint32_t last_cid = VSOCK_CID_FIRST;
    new->cid = ++last_cid;
    return &new->ns;
}
static void net_ns_free(struct ns *old) {
    struct net_ns *ns = (struct net_ns *) old;
    vsock_forget(ns);
    struct net_port *port, *tmp;
    list_for_each_entry_safe(&ns->ports, port, tmp, ports)
        free(port);
    free(ns);
}
const struct ns_type net_ns_type = {"net", CLONE_NEWNET_, &first_net.ns, net_ns_copy, net_ns_free};

void net_ns_let_out(struct net_ns *ns) {
    ns->outside = true;
    ns->lo_up = true;
}

static struct net_ns *here(void) {
    return (struct net_ns *) ns_current(NS_NET);
}
bool net_ns_is_apart(void) {
    return !here()->outside;
}
bool net_ns_lo_is_up(void) {
    return here()->lo_up;
}
int net_ns_set_lo(bool up) {
    if (!net_ns_is_apart())
        return _EOPNOTSUPP;     // the host's own
    if (!root_in(here()->ns.user))
        return _EPERM;
    here()->lo_up = up;
    return 0;
}

bool netns_apart(struct fd *sock) {
    return sock->socket.net != NULL && !sock->socket.net->outside &&
        (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_);
}

static bool has_ports(struct fd *sock) {
    return sock->socket.type == SOCK_STREAM_ || sock->socket.type == SOCK_DGRAM_;
}

// ==== Addresses: only the loopback's there ====

struct place { bool v6, any; uint16_t port; };

static int place_of(struct fd *sock, const void *addr, struct place *place) {
    const struct sockaddr_in *in = addr;
    const struct sockaddr_in6 *in6 = addr;
    uint32_t v4;
    if (in->sin_family == AF_INET && sock->socket.domain == AF_INET_) {
        *place = (struct place) {.port = ntohs(in->sin_port)};
        v4 = ntohl(in->sin_addr.s_addr);
    } else if (in->sin_family == AF_INET6 && sock->socket.domain == AF_INET6_) {
        *place = (struct place) {.v6 = true, .port = ntohs(in6->sin6_port)};
        if (IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr) || IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr)) {
            place->any = IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr);
            return 0;
        }
        if (!IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr))
            return _EADDRNOTAVAIL;
        place->v6 = false;
        memcpy(&v4, &in6->sin6_addr.s6_addr[12], 4);
        v4 = ntohl(v4);
    } else {
        return _EAFNOSUPPORT;
    }
    place->any = v4 == INADDR_ANY;
    return place->any || v4 >> 24 == 127 ? 0 : _EADDRNOTAVAIL;
}

// All of it is on the host's 127.0.0.1. An IPv6 socket reaches that, too, so
// that one that listens on :: gets both kinds.
static socklen_t host_place(struct fd *sock, void *addr, uint16_t port) {
    if (sock->socket.domain == AF_INET_) {
        struct sockaddr_in *in = addr;
        memset(in, 0, sizeof(*in));
#ifdef __APPLE__
        in->sin_len = sizeof(*in);
#endif
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return sizeof(*in);
    }
    struct sockaddr_in6 *in6 = addr;
    memset(in6, 0, sizeof(*in6));
#ifdef __APPLE__
    in6->sin6_len = sizeof(*in6);
#endif
    in6->sin6_family = AF_INET6;
    in6->sin6_port = htons(port);
    memcpy(in6->sin6_addr.s6_addr, (uint8_t[16]) {[10] = 0xff, 0xff, 127, 0, 0, 1}, 16);
    return sizeof(*in6);
}

static socklen_t guest_place(struct fd *sock, void *addr, struct place place) {
    socklen_t len = host_place(sock, addr, place.port);
    if (sock->socket.domain == AF_INET_) {
        if (place.any)
            ((struct sockaddr_in *) addr)->sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (place.v6 || place.any) {
        ((struct sockaddr_in6 *) addr)->sin6_addr = place.any ? in6addr_any : in6addr_loopback;
    }
    return len;
}

static uint16_t host_port(const void *addr) {
    const struct sockaddr_in *in = addr;
    return ntohs(in->sin_family == AF_INET ? in->sin_port : ((const struct sockaddr_in6 *) addr)->sin6_port);
}

// ==== Ports. With the namespace's lock ====

static void forget_old(struct net_ns *ns) {
    time_t now = time(NULL);
    struct net_port *port, *tmp;
    list_for_each_entry_safe(&ns->ports, port, tmp, ports) {
        if (port->sock == NULL && now - port->closed > KEPT_SECONDS) {
            list_remove(&port->ports);
            free(port);
        }
    }
}

static struct net_port *by_host(struct net_ns *ns, int type, uint16_t host) {
    struct net_port *port, *old = NULL;
    list_for_each_entry(&ns->ports, port, ports) {
        if (port->type != type || port->host != host)
            continue;
        if (port->sock != NULL)
            return port;
        old = port;
    }
    return old;
}

// Who has the port for connections of this kind.
static struct net_port *by_number(struct net_ns *ns, int type, uint16_t number, bool v6) {
    struct net_port *port, *both = NULL;
    list_for_each_entry(&ns->ports, port, ports) {
        if (port->sock == NULL || port->type != type || port->number != number)
            continue;
        if (port->v6 == v6)
            return port;
        if (port->v6 && !port->v6_only)
            both = port;    // IPv4 at one that listens on ::
    }
    return both;
}

static bool is_taken(struct net_ns *ns, int type, uint16_t number, bool v6, bool v6_only) {
    return by_number(ns, type, number, v6) != NULL || (v6 && !v6_only && by_number(ns, type, number, false) != NULL);
}

static int take_port(struct fd *sock, struct place place) {
    struct net_ns *ns = sock->socket.net;
    struct sockaddr_storage addr;
    socklen_t len = host_place(sock, &addr, 0);
    if (sock->socket.domain == AF_INET6_) {
        int off = 0;
        setsockopt(sock->real_fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    }
    struct net_port *port = calloc(1, sizeof(*port));
    if (port == NULL)
        return _ENOMEM;
    port->type = sock->socket.type;
    port->sock = sock;
    port->v6 = place.v6;
    port->v6_only = sock->socket.net_v6_only || !place.any;
    lock(&ns->lock);
    forget_old(ns);
    int err = _EINVAL;
    if (sock->socket.net_port != NULL)
        goto out;
    err = _EADDRINUSE;
    if (place.port != 0 && is_taken(ns, port->type, place.port, port->v6, port->v6_only))
        goto out;
    if (bind(sock->real_fd, (void *) &addr, len) < 0 || (len = sizeof(addr), getsockname(sock->real_fd, (void *) &addr, &len)) < 0) {
        err = errno_map();
        goto out;
    }
    port->host = host_port(&addr);
    port->number = place.port != 0 ? place.port : port->host;
    while (place.port == 0 && is_taken(ns, port->type, port->number, port->v6, port->v6_only))
        port->number = port->number >= 60999 ? 32768 : port->number + 1;
    list_add(&ns->ports, &port->ports);
    sock->socket.net_port = port;
    place.port = port->number;
    guest_place(sock, &sock->socket.net_near, place);
    port = NULL;
    err = 0;
out:
    unlock(&ns->lock);
    free(port);
    return err;
}

// ==== What the calls do ====

void netns_created(struct fd *sock) {
    sock->socket.net = (struct net_ns *) ns_retain(&here()->ns);
    sock->socket.net_port = NULL;
    sock->socket.net_v6_only = false;
    memset(&sock->socket.net_near, 0, sizeof(sock->socket.net_near));
    memset(&sock->socket.net_far, 0, sizeof(sock->socket.net_far));
}

void netns_accepted(struct fd *sock, struct fd *listener, const void *peer) {
    struct net_ns *mine = sock->socket.net;
    sock->socket.net = (struct net_ns *) ns_retain(&listener->socket.net->ns);
    ns_release(&mine->ns);
    if (!netns_apart(sock))
        return;
    struct place place;
    if (place_of(sock, peer, &place) < 0)
        return;
    guest_place(sock, &sock->socket.net_far, place);
    if (listener->socket.net_port != NULL)
        guest_place(sock, &sock->socket.net_near, (struct place) {.v6 = place.v6, .port = listener->socket.net_port->number});
}

void netns_closed(struct fd *sock) {
    struct net_ns *ns = sock->socket.net;
    if (ns == NULL)
        return;
    if (sock->socket.net_port != NULL) {
        lock(&ns->lock);
        sock->socket.net_port->sock = NULL;
        sock->socket.net_port->closed = time(NULL);
        unlock(&ns->lock);
    }
    sock->socket.net = NULL;
    ns_release(&ns->ns);
}

int netns_bind(struct fd *sock, const void *addr) {
    struct place place;
    int err = place_of(sock, addr, &place);
    if (err < 0)
        return err;
    if (place.port != 0 && place.port < 1024 && !root_in(sock->socket.net->ns.user))
        return _EACCES;
    return has_ports(sock) ? take_port(sock, place) : 0;
}

int netns_to(struct fd *sock, void *addr, socklen_t *len, bool connects) {
    struct net_ns *ns = sock->socket.net;
    struct place place;
    int err = place_of(sock, addr, &place);
    if (err == _EADDRNOTAVAIL || (err >= 0 && !ns->lo_up))
        return _ENETUNREACH;
    if (err < 0)
        return err;
    if (!has_ports(sock)) {
        *len = host_place(sock, addr, place.port);
        return 0;
    }
    if (sock->socket.net_port == NULL) {
        // the other side has to know who this is
        err = take_port(sock, (struct place) {.v6 = place.v6, .any = true});
        if (err < 0 && err != _EINVAL)
            return err;
    }
    lock(&ns->lock);
    struct net_port *port = by_number(ns, sock->socket.type, place.port, place.v6);
    uint16_t host = port != NULL ? port->host : 0;
    unlock(&ns->lock);
    if (host == 0) {
        if (!connects || sock->socket.type == SOCK_STREAM_)
            return _ECONNREFUSED;
        host = 1;       // it may connect: what it sends is refused
    }
    *len = host_place(sock, addr, host);
    if (connects) {
        place.any = false;
        lock(&ns->lock);
        guest_place(sock, &sock->socket.net_far, place);
        if (sock->socket.net_port != NULL)
            guest_place(sock, &sock->socket.net_near, (struct place) {.v6 = place.v6, .port = sock->socket.net_port->number});
        unlock(&ns->lock);
    }
    return 0;
}

bool netns_from(struct fd *sock, void *addr, socklen_t *len) {
    struct net_ns *ns = sock->socket.net;
    if (!has_ports(sock))
        return true;
    lock(&ns->lock);
    struct net_port *port = by_host(ns, sock->socket.type, host_port(addr));
    struct place place = {0};
    if (port != NULL)
        place = (struct place) {.v6 = port->v6, .port = port->number};
    unlock(&ns->lock);
    if (port == NULL)
        return false;
    *len = guest_place(sock, addr, place);
    return true;
}

static int name_out(const struct sockaddr_in6 *name, void *addr, socklen_t *len) {
    socklen_t size = name->sin6_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    memcpy(addr, name, size);
    *len = size;
    return 0;
}

int netns_getsockname(struct fd *sock, void *addr, socklen_t *len) {
    if (sock->socket.net_near.sin6_family != 0)
        return name_out(&sock->socket.net_near, addr, len);
    *len = guest_place(sock, addr, (struct place) {.v6 = true, .any = true});
    return 0;
}

int netns_getpeername(struct fd *sock, void *addr, socklen_t *len) {
    struct sockaddr_storage host;
    socklen_t host_len = sizeof(host);
    if (getpeername(sock->real_fd, (void *) &host, &host_len) < 0)
        return errno_map();
    if (sock->socket.net_far.sin6_family != 0)
        return name_out(&sock->socket.net_far, addr, len);
    memcpy(addr, &host, sizeof(struct sockaddr_in6));
    *len = host_len;
    return 0;
}
