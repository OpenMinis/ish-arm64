// AF_VSOCK: streams between programs by numbers of a machine (CID) and a port, with
// no network. This guest is number 3, a network namespace of its own has another
// and ports of its own; 1 is always oneself, 2 the host.
//
// The host's side is a Unix socket, as Firecracker, Cloud Hypervisor and Kata have
// it, so that any program can use it:
// - Who connects to PATH and writes "CONNECT <port>\n" is connected to whoever
//   listens on that port in the guest, and reads "OK <number>\n" first. "CONNECT
//   <cid>:<port>\n" is for a namespace. It is closed when nobody listens.
// - A guest that connects to port N of the host gets to who listens on PATH_N.
// The program that ish is linked into can do without: vsock_connect().
#ifndef FS_VSOCK_H
#define FS_VSOCK_H

#include <stdint.h>
#include "fs/dev.h"
#include "misc.h"

#define AF_VSOCK_ 40
#define VSOCK_CID_LOCAL 1
#define VSOCK_CID_HOST 2
#define VSOCK_CID_FIRST 3
#define VSOCK_ANY UINT32_MAX    // as a CID or a port

struct sockaddr_vm_ {
    uint16_t family;
    uint16_t reserved;
    uint32_t port;
    uint32_t cid;
    uint8_t flags;
    uint8_t zero[3];
};

struct fd;
struct net_ns;

// ==== For the host ====
// Serves PATH for a namespace, NULL: the first one. -errno.
int vsock_serve(struct net_ns *ns, const char *path);
// A stream to a port that a guest's program listens on, as a socket of the host's.
// _ECONNREFUSED: nobody does.
int vsock_connect(struct net_ns *ns, uint32_t port);
// It ends (NULL: all of them): nobody is to find its paths any more.
void vsock_forget(struct net_ns *ns);

// ==== The calls (fs/sock.c) ====
struct vsock *vsock_new(void);
void vsock_release(struct fd *sock);
int vsock_bind(struct fd *sock, const struct sockaddr_vm_ *addr);
int vsock_listen(struct fd *sock, int backlog);
int vsock_guest_connect(struct fd *sock, const struct sockaddr_vm_ *addr);
// The next connection's host socket, or -1 with errno, as the host's accept(), and
// its side of it.
int vsock_accept(struct fd *sock, struct vsock **made);
// _ENOTCONN: it has no peer.
int vsock_name(struct fd *sock, bool peer, struct sockaddr_vm_ *name);

// /dev/vsock: programs ask it for their own number.
extern struct dev_ops vsock_dev;

#endif
