#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "fs/devices.h"
#include "fs/fd.h"
#include "fs/netns.h"
#include "fs/poll.h"
#include "fs/sock.h"
#include "fs/vsock.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "util/hostfd.h"
#include "util/list.h"
#include "util/sync.h"

// A connection is a Unix socket of the host's: both ends of a pair in a guest, or
// with the host, one that its program has the other end of. One that listens has a
// pair of its own, on which a byte comes for each connection that waits: so that
// waiting for one is waiting for something to read.

#define IOCTL_VM_SOCKETS_GET_LOCAL_CID_ 0x7b9
#define LAST_RESERVED_PORT 1023
#define VSOCK_BACKLOG 128

struct address { uint32_t cid, port; };
struct vsock {
    struct address here, there;
    bool connected;
    // Bound: in `names`, with the namespace, which the socket keeps.
    struct net_ns *ns;
    struct list links;
    int bell;       // of the listener's pair the end that says somebody waits; -1 until it listens
    unsigned backlog, count;
    struct { int fd; struct address from, to; } *waiting;
};

static struct list names = LIST_INITIALIZER(names);
static lock_t names_lock = LOCK_INITIALIZER;
static _Atomic uint32_t next_port = 49152;     // of who connects

struct vsock *vsock_new(void) {
    struct vsock *vsock = calloc(1, sizeof(*vsock));
    if (vsock != NULL) {
        vsock->here = vsock->there = (struct address) {VSOCK_ANY, VSOCK_ANY};
        vsock->bell = -1;
    }
    return vsock;
}

void vsock_release(struct fd *sock) {
    struct vsock *vsock = sock->socket.vsock;
    if (vsock == NULL)
        return;
    sock->socket.vsock = NULL;
    if (vsock->ns != NULL) {
        lock(&names_lock);
        list_remove(&vsock->links);
        unlock(&names_lock);
    }
    for (unsigned i = 0; i < vsock->count; i++)
        close(vsock->waiting[i].fd);
    if (vsock->bell >= 0)
        close(vsock->bell);
    free(vsock->waiting);
    free(vsock);
}

// With names_lock. ns NULL: the one with that number.
static struct vsock *find(struct net_ns *ns, uint32_t cid, uint32_t port) {
    struct vsock *vsock;
    list_for_each_entry(&names, vsock, links)
        if ((ns != NULL ? vsock->ns == ns : vsock->ns->cid == cid) && vsock->here.port == port)
            return vsock;
    return NULL;
}

static int make_pair(int pair[2]) {
    if (host_socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
        return errno_map();
#ifdef SO_NOSIGPIPE
    for (int i = 0; i < 2; i++)
        setsockopt(pair[i], SOL_SOCKET, SO_NOSIGPIPE, &(int) {1}, sizeof(int));
#endif
    return 0;
}

// The socket goes on as this one, under the number it has: somebody may be waiting
// for it already.
static int become(struct fd *sock, int real_fd) {
    int flags = fcntl(sock->real_fd, F_GETFL);
    int err = host_dup2(real_fd, sock->real_fd) < 0 ? errno_map() : 0;
    close(real_fd);
    if (err == 0)
        fcntl(sock->real_fd, F_SETFL, flags);
    return err;
}

int vsock_bind(struct fd *sock, const struct sockaddr_vm_ *addr) {
    struct vsock *vsock = sock->socket.vsock;
    struct net_ns *ns = sock->socket.net;
    if (vsock->ns != NULL || vsock->connected)
        return _EINVAL;
    if (addr->cid != VSOCK_ANY && addr->cid != VSOCK_CID_LOCAL && addr->cid != ns->cid)
        return _EADDRNOTAVAIL;
    if (addr->port <= LAST_RESERVED_PORT && !root_in(ns->ns.user))
        return _EACCES;
    int err = 0;
    lock(&names_lock);
    uint32_t port = addr->port;
    if (port == VSOCK_ANY) {
        do {
            port = next_port++;
        } while (port <= LAST_RESERVED_PORT || port == VSOCK_ANY || find(ns, 0, port) != NULL);
    } else if (find(ns, 0, port) != NULL) {
        err = _EADDRINUSE;
    }
    if (err == 0) {
        vsock->here = (struct address) {addr->cid, port};
        vsock->ns = ns;
        list_add(&names, &vsock->links);
    }
    unlock(&names_lock);
    return err;
}

int vsock_listen(struct fd *sock, int backlog) {
    struct vsock *vsock = sock->socket.vsock;
    if (vsock->ns == NULL || vsock->connected)
        return _EINVAL;
    int err = 0;
    lock(&names_lock);
    if (vsock->bell < 0) {
        int pair[2];
        vsock->waiting = calloc(VSOCK_BACKLOG, sizeof(*vsock->waiting));
        err = vsock->waiting == NULL ? _ENOMEM : make_pair(pair);
        if (err == 0 && (err = become(sock, pair[0])) < 0)
            close(pair[1]);
        if (err == 0)
            vsock->bell = pair[1];
        else
            free(vsock->waiting), vsock->waiting = NULL;
    }
    vsock->backlog = backlog < 1 ? 1 : backlog > VSOCK_BACKLOG ? VSOCK_BACKLOG : (unsigned) backlog;
    unlock(&names_lock);
    if (err == 0)
        poll_refresh_real_fd(sock);
    return err;
}

// With names_lock: puts a connection where accept() gets it.
static int can_wait(struct vsock *listener) {
    return listener == NULL || listener->bell < 0 ? _ECONNREFUSED : listener->count >= listener->backlog ? _EAGAIN : 0;
}
static int let_wait(struct vsock *listener, int fd, struct address from, struct address to) {
    if (write(listener->bell, "", 1) != 1)
        return _ECONNREFUSED;
    listener->waiting[listener->count].fd = fd;
    listener->waiting[listener->count].from = from;
    listener->waiting[listener->count++].to = to;
    return 0;
}

int vsock_accept(struct fd *sock, struct vsock **made) {
    struct vsock *vsock = sock->socket.vsock;
    if (vsock->bell < 0) {
        errno = EINVAL;
        return -1;
    }
    struct vsock *new = vsock_new();
    if (new == NULL) {
        errno = ENOMEM;
        return -1;
    }
    char byte;
    ssize_t n = read(sock->real_fd, &byte, 1);
    if (n != 1) {
        int err = n == 0 ? EINVAL : errno;
        free(new);
        errno = err;
        return -1;
    }
    lock(&names_lock);
    int fd = vsock->waiting[0].fd;
    new->there = vsock->waiting[0].from;
    new->here = vsock->waiting[0].to;
    new->connected = true;
    memmove(vsock->waiting, vsock->waiting + 1, --vsock->count * sizeof(*vsock->waiting));
    unlock(&names_lock);
    *made = new;
    return fd;
}

int vsock_name(struct fd *sock, bool peer, struct sockaddr_vm_ *name) {
    struct vsock *vsock = sock->socket.vsock;
    if (peer && !vsock->connected)
        return _ENOTCONN;
    struct address address = peer ? vsock->there : vsock->here;
    *name = (struct sockaddr_vm_) {.family = AF_VSOCK_, .cid = address.cid, .port = address.port};
    return 0;
}

// ==== The host's side ====

struct door {
    struct list doors;
    struct net_ns *ns;      // not kept: vsock_forget()
    char path[sizeof(((struct sockaddr_un *) 0)->sun_path)];
    int listener;
};
static struct list doors = LIST_INITIALIZER(doors);    // with names_lock

static struct net_ns *first(void) {
    return (struct net_ns *) net_ns_type.first;
}

static int to_host(struct fd *sock, struct net_ns *ns, uint32_t port) {
    struct sockaddr_un name = {.sun_family = AF_UNIX};
    int len = -1;
    struct door *door;
    lock(&names_lock);
    list_for_each_entry(&doors, door, doors)
        if (door->ns == ns)
            len = snprintf(name.sun_path, sizeof(name.sun_path), "%s_%u", door->path, port);
    unlock(&names_lock);
    if (len < 0 || len >= (int) sizeof(name.sun_path))
        return _ECONNRESET;
    if (connect(sock->real_fd, (void *) &name, sizeof(name)) == 0)
        return 0;
    return errno == EINTR ? _EINTR : errno == EAGAIN ? _EAGAIN : _ECONNRESET;
}

int vsock_guest_connect(struct fd *sock, const struct sockaddr_vm_ *addr) {
    struct vsock *vsock = sock->socket.vsock;
    struct net_ns *ns = sock->socket.net;
    if (vsock->connected)
        return _EISCONN;
    if (vsock->bell >= 0)
        return _EINVAL;
    struct address here = vsock->here;
    if (here.port == VSOCK_ANY)
        here.port = next_port++;
    int err;
    if (addr->cid == VSOCK_CID_LOCAL || addr->cid == ns->cid) {
        int pair[2];
        if ((err = make_pair(pair)) < 0)
            return err;
        here.cid = VSOCK_CID_LOCAL;
        lock(&names_lock);
        struct vsock *listener = find(ns, 0, addr->port);
        err = can_wait(listener) < 0 ? _ECONNRESET : become(sock, pair[0]);
        if (err == 0)
            err = let_wait(listener, pair[1], here, (struct address) {addr->cid, addr->port}) < 0 ? _ECONNRESET : 0;
        else if (can_wait(listener) < 0)
            close(pair[0]);
        if (err < 0)
            close(pair[1]);
        unlock(&names_lock);
        if (err == 0)
            poll_refresh_real_fd(sock);
    } else {
        here.cid = ns->cid;
        err = addr->cid == VSOCK_CID_HOST ? to_host(sock, ns, addr->port) : _ECONNRESET;
    }
    if (err == 0) {
        vsock->here = here;
        vsock->there = (struct address) {addr->cid, addr->port};
        vsock->connected = true;
    }
    return err;
}

// The app's end, in its own system's terms, and the guest's.
#if defined(PLATFORM_NT)
static int make_app_pair(int pair[2]) { return px_app_pair(&pair[0], &pair[1]) < 0 ? errno_map() : 0; }
static void close_app(int app) { px_app_close(app); }
#else
static int make_app_pair(int pair[2]) { return make_pair(pair); }
static void close_app(int app) { close(app); }
#endif

int vsock_connect(struct net_ns *ns, uint32_t port) {
    int pair[2], err = make_app_pair(pair);
    if (err < 0)
        return err;
    if (ns == NULL)
        ns = first();
    lock(&names_lock);
    struct vsock *listener = find(ns, 0, port);
    err = can_wait(listener);
    if (err == 0)
        err = let_wait(listener, pair[1], (struct address) {VSOCK_CID_HOST, next_port++}, (struct address) {ns->cid, port});
    unlock(&names_lock);
    if (err < 0) {
        close_app(pair[0]);
        close(pair[1]);
        return err;
    }
    return pair[0];
}

// "CONNECT port" or "CONNECT cid:port", from somebody of the host's.
static void let_in(struct door *door, int fd, const char *line) {
    unsigned long cid = 0, port;
    char *end;
    if (strncmp(line, "CONNECT ", 8) != 0 || line[8] < '0' || line[8] > '9')
        goto refuse;
    port = strtoul(line + 8, &end, 10);
    if (*end == ':' && end[1] >= '0' && end[1] <= '9') {
        cid = port;
        port = strtoul(end + 1, &end, 10);
    }
    if (*end == '\r')
        end++;
    if (*end != '\0' || port >= VSOCK_ANY || cid >= VSOCK_ANY)
        goto refuse;
    int flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    lock(&names_lock);
    // (only the first one's door leads to others)
    struct net_ns *ns = cid == 0 ? door->ns : NULL;
    struct vsock *listener = ns != NULL || door->ns == first() ? find(ns, (uint32_t) cid, (uint32_t) port) : NULL;
    int err = can_wait(listener);
    if (err == 0) {
        char ok[32];
        uint32_t mine = next_port++;
        int len = snprintf(ok, sizeof(ok), "OK %u\n", mine);
        if (write(fd, ok, len) != len)
            err = _ECONNRESET;
        else
            err = let_wait(listener, fd, (struct address) {VSOCK_CID_HOST, mine}, (struct address) {listener->ns->cid, (uint32_t) port});
    }
    unlock(&names_lock);
    if (err == 0)
        return;
refuse:
    close(fd);
}

#define ASKING_MAX 64
#define ASKING_SECONDS 10
static void *serve(void *arg) {
    struct door *door = arg;
#ifndef _WIN32
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
#endif
    struct { int fd; unsigned len; time_t since; char line[48]; } asking[ASKING_MAX];
    int count = 0;
    for (;;) {
        struct pollfd polls[ASKING_MAX + 1] = {{.fd = door->listener, .events = count < ASKING_MAX ? POLLIN : 0}};
        for (int i = 0; i < count; i++)
            polls[i + 1] = (struct pollfd) {.fd = asking[i].fd, .events = POLLIN};
        if (poll(polls, count + 1, count > 0 ? 1000 : -1) < 0 && errno != EINTR)
            break;
        if (polls[0].revents & (POLLERR | POLLNVAL | POLLHUP))
            break;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        for (int i = count - 1; i >= 0; i--) {
            bool done = now.tv_sec - asking[i].since > ASKING_SECONDS;
            bool asked = false;
            // One by one: what comes behind the line is for the guest.
            while (!done && !asked && polls[i + 1].revents != 0) {
                char c;
                ssize_t n = read(asking[i].fd, &c, 1);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    break;
                if (n != 1 || asking[i].len == sizeof(asking[i].line) - 1)
                    done = true;
                else if (c == '\n')
                    asked = true;
                else
                    asking[i].line[asking[i].len++] = c;
            }
            if (!done && !asked)
                continue;
            asking[i].line[asking[i].len] = '\0';
            if (asked)
                let_in(door, asking[i].fd, asking[i].line);
            else
                close(asking[i].fd);
            asking[i] = asking[--count];
        }
        if (polls[0].revents & POLLIN) {
            int fd = host_accept(door->listener, NULL, NULL);
            if (fd < 0)
                continue;
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &(int) {1}, sizeof(int));
#endif
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            asking[count].fd = fd;
            asking[count].len = 0;
            asking[count++].since = now.tv_sec;
        }
    }
    for (int i = 0; i < count; i++)
        close(asking[i].fd);
    close(door->listener);
    free(door);
    return NULL;
}

int vsock_serve(struct net_ns *ns, const char *path) {
    struct sockaddr_un name = {.sun_family = AF_UNIX};
    struct door *door = calloc(1, sizeof(*door));
    if (door == NULL)
        return _ENOMEM;
    int err = 0;
    // (room for "_" and a port)
    if (strlen(path) + 12 > sizeof(name.sun_path))
        err = _ENAMETOOLONG;
    strncpy(name.sun_path, path, sizeof(name.sun_path) - 1);
    strcpy(door->path, name.sun_path);
    door->ns = ns != NULL ? ns : first();
    door->listener = err < 0 ? -1 : host_socket(AF_UNIX, SOCK_STREAM, 0);
    if (err == 0 && door->listener < 0)
        err = errno_map();
    if (err == 0 && bind(door->listener, (void *) &name, sizeof(name)) < 0) {
        err = errno_map();
        // Left by one that has ended?
        int ask = err == _EADDRINUSE ? host_socket(AF_UNIX, SOCK_STREAM, 0) : -1;
        if (ask >= 0 && connect(ask, (void *) &name, sizeof(name)) < 0 && errno == ECONNREFUSED) {
            unlink(path);
            err = bind(door->listener, (void *) &name, sizeof(name)) < 0 ? errno_map() : 0;
        }
        if (ask >= 0)
            close(ask);
    }
    // For who runs ish, and nobody else.
    if (err == 0 && (chmod(path, 0600) < 0 || listen(door->listener, 128) < 0))
        err = errno_map();
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    lock(&names_lock);
    if (err == 0 && pthread_create(&thread, &attr, serve, door) != 0)
        err = _EAGAIN;
    if (err == 0)
        list_add(&doors, &door->doors);
    unlock(&names_lock);
    pthread_attr_destroy(&attr);
    if (err < 0) {
        if (door->listener >= 0)
            close(door->listener);
        free(door);
    }
    return err;
}

void vsock_forget(struct net_ns *ns) {
    struct door *door, *tmp;
    lock(&names_lock);
    list_for_each_entry_safe(&doors, door, tmp, doors) {
        if (ns != NULL && door->ns != ns)
            continue;
        list_remove(&door->doors);
        unlink(door->path);
        shutdown(door->listener, SHUT_RDWR);    // its thread frees it
    }
    unlock(&names_lock);
}

// ==== /dev/vsock ====

static ssize_t vsock_ioctl_size(int cmd) {
    return cmd == IOCTL_VM_SOCKETS_GET_LOCAL_CID_ ? (ssize_t) sizeof(uint32_t) : -1;
}
static int vsock_ioctl(struct fd *UNUSED(fd), int UNUSED(cmd), void *arg) {
    *(uint32_t *) arg = ((struct net_ns *) ns_current(NS_NET))->cid;
    return 0;
}
static int vsock_open(int UNUSED(major), int minor, struct fd *UNUSED(fd)) {
    return minor == DEV_VSOCK_MINOR ? 0 : _ENXIO;
}
struct dev_ops vsock_dev = {
    .open = vsock_open,
    .fd = {.ioctl_size = vsock_ioctl_size, .ioctl = vsock_ioctl},
};
