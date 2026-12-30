// iOS takes sockets back from an app while it is suspended (TN2277,
// https://developer.apple.com/library/archive/technotes/tn2277/_index.html).
// The number stays, but what is under it stops being a socket: everything on
// it fails, its port is free again, and whoever waits for it on kqueue or in
// accept is never woken.
//
// The sockets a guest wants back as they were are recorded while it sets them
// up: those that listen, and datagram sockets bound to a port and not
// connected (a name server, an mDNS responder, a DHT). Recorded are the
// address they were bound to, the backlog, and every option set on the host
// socket. When the app tells that it was really suspended
// (sockrestart_on_resume), each is replaced under the same host number by a
// new socket set up the same way (dup2), registered again in every poll that
// waits for it, and the threads waiting on it begin their wait again.
// Connections are left alone: the guest sees them break as on Linux.
//
// Upstream iSH saved the names of listening sockets on suspend and rebound
// them on resume; this records them as they are made, because the app may run
// on in the background for a while and be suspended later, or not at all.
#ifndef FS_SOCKRESTART_H
#define FS_SOCKRESTART_H
#include <stdbool.h>
#include <sys/socket.h>
#include "util/list.h"
struct fd;
struct sockrestart_kept;

// After the host call succeeded. Only host AF_INET and AF_INET6 stream and
// datagram sockets are recorded.
void sockrestart_option(struct fd *sock, int level, int name, const void *value, socklen_t length);
void sockrestart_bound(struct fd *sock);
void sockrestart_begin_listen(struct fd *sock, int backlog);
// connect() is asked for (iSH refuses AF_UNSPEC, so nothing undoes it).
void sockrestart_connected(struct fd *sock);
// The socket closes.
void sockrestart_forget(struct fd *sock);

// The current task waits (in a poll, or in accept on `sock`): woken to begin
// the wait again after the sockets were put back. Each begin has its end.
void sockrestart_begin_wait(void);
void sockrestart_end_wait(void);
void sockrestart_begin_listen_wait(struct fd *sock);
// Whether the socket has listen()ed (and is still open as a listener).
bool sockrestart_is_listening(struct fd *sock);
void sockrestart_end_listen_wait(struct fd *sock);
bool sockrestart_should_restart_listen_wait(void);
// Before the task's memory goes (task_destroy).
struct task;
void sockrestart_task_gone(struct task *task);

// The app was suspended. Returns how many sockets were replaced; `failed`
// (may be NULL) gets how many could not be.
int sockrestart_on_resume(int *failed);

struct fd_sockrestart {
    struct list listen; // on the list of sockets that come back
    struct sockrestart_kept *kept; // NULL until something was recorded
};

struct task_sockrestart {
    int count;
    bool punt;
    struct list listen;
};

#endif
