// The network by namespace. The first one's is the host's. A new one has a
// loopback of its own and nothing else, as on Linux, and that is down at first.
// No host has such a thing for a part of a process, so a port in there is one
// of the host's 127.0.0.1 with another number, and only who is in the same
// namespace gets through to it.
#ifndef FS_NETNS_H
#define FS_NETNS_H
#include <sys/socket.h>
#include "kernel/ns.h"
struct fd;

struct net_ns {
    struct ns ns;
    // It uses the host's network. A guest cannot make one of these: that is for
    // who links the kernel (net_ns_let_out), as an uplink is for who runs a Linux.
    _Atomic bool outside;
    lock_t lock;
    bool lo_up;
    struct list ports;
    uint32_t cid;       // its number for AF_VSOCK (fs/vsock.h)
};
void net_ns_let_out(struct net_ns *ns);
// Whether the caller's has only its loopback.
bool net_ns_is_apart(void);
bool net_ns_lo_is_up(void);
int net_ns_set_lo(bool up);     // -errno

// What a socket has of it (fd->socket.net_*). All of these are for sockets that
// are in such a namespace: netns_apart().
bool netns_apart(struct fd *sock);
void netns_created(struct fd *sock);
// It was accepted from there; `peer` is who the guest is told it is.
void netns_accepted(struct fd *sock, struct fd *listener, const void *peer);
void netns_closed(struct fd *sock);
// Addresses are the host's struct sockaddr. -errno; netns_bind does the bind().
int netns_bind(struct fd *sock, const void *addr);
// Where to connect or send to, in place of what the guest gave.
int netns_to(struct fd *sock, void *addr, socklen_t *len, bool connects);
// Who it is from, in place of what the host says; false: somebody else of the
// host's, who has nothing to say here.
bool netns_from(struct fd *sock, void *addr, socklen_t *len);
int netns_getsockname(struct fd *sock, void *addr, socklen_t *len);
int netns_getpeername(struct fd *sock, void *addr, socklen_t *len);

#endif
