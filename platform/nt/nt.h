// Shared by the files of platform/nt.
#ifndef PLATFORM_NT_NT_H
#define PLATFORM_NT_NT_H
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <winternl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
// Winsock has these as macros; abi.h has fields of the same names.
#pragma push_macro("s_addr")
#pragma push_macro("s6_addr")
#undef s_addr
#undef s6_addr
#include "platform/nt/abi.h"
#pragma pop_macro("s_addr")
#pragma pop_macro("s6_addr")

#define container(ptr, type, member) ((type *) ((char *) (ptr) - offsetof(type, member)))
#ifndef EWOULDBLOCK_IS_EAGAIN
#undef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN
#endif
#define PX_ERRNO(n) (300 + (n))     // as in posix.h
#define PX_ESHUTDOWN PX_ERRNO(108)
#define PX_ESOCKTNOSUPPORT PX_ERRNO(94)
#define PX_EHOSTDOWN PX_ERRNO(112)

static inline int fail(int error) { errno = error; return -1; }

// Threads. The memory of one is only ever used again for another, so a late
// pthread_kill() is harmless.
struct px_thread {
    HANDLE handle;
    HANDLE wake;                // auto-reset: something this thread waits for may have happened
    HANDLE io;                  // manual-reset: completion of the wait on sockets
    HANDLE timer;
    volatile LONG64 pending;    // signals sent to it
    volatile LONG64 blocked;
    volatile LONG in_sync_io;   // in a read of a console or a pipe made by someone else
    volatile LONG ended, detached, refs;
    struct px_cleanup *cleanup;
    void *(*start)(void *);
    void *arg, *value;
    char name[32];
    // on a condition's list
    struct px_thread *cond_next;
    volatile LONG cond_waiting;
    struct px_thread *next_free;
};
struct px_thread *nt_self(void);

// Waits for the thread's own event, or `other` (may be NULL), for ns (< 0: no limit).
// 0: woken; 1: other; -1: time is up.
int nt_wait(struct px_thread *self, HANDLE other, int64_t ns);
// Signals that came before a call do not interrupt it, as on Linux.
static inline void nt_forget_signals(struct px_thread *self) { InterlockedAnd64(&self->pending, self->blocked); }
// Whether one came: its handler has run, and errno is EINTR.
bool nt_interrupted(struct px_thread *self);
int64_t nt_now(void);           // monotonic, ns

// Whoever waits for something about an object is on its list, and is woken for every change. The
// list has its own lock, taken last.
struct nt_waiter { struct px_thread *thread; struct nt_waiter *next, **prev; };
struct nt_waitq { SRWLOCK lock; struct nt_waiter *first; };
void nt_waitq_add(struct nt_waitq *q, struct nt_waiter *w, struct px_thread *self);
void nt_waitq_remove(struct nt_waitq *q, struct nt_waiter *w);
void nt_waitq_wake(struct nt_waitq *q);

// What a descriptor stands for (an "open file description"): shared by the numbers dup() makes.
enum nt_kind { NT_FILE, NT_DIR, NT_STREAM, NT_SOCKET, NT_EPOLL, NT_FOREIGN };
struct nt_ofd {
    enum nt_kind kind;
    volatile LONG refs;
    volatile LONG flags;        // O_ACCMODE, O_APPEND, O_NONBLOCK
    struct nt_waitq waiters;
    // Grows with whatever can make it ready again: reads, writes, arrivals. For edge-triggered epoll.
    volatile LONG64 activity;

    // NT_FILE, NT_DIR, NT_FOREIGN
    HANDLE handle;
    bool owned;                 // NT_FOREIGN: to be closed with it
    SRWLOCK io;                 // the handle is in use (shared), or taken away for a moment (exclusive)
    SRWLOCK offset_lock;
    int64_t offset;             // -1: at the end, wherever that is
    uint64_t dev;
    int flocked;                // LOCK_SH, LOCK_EX or 0
    uint64_t flock_dev, flock_ino;
    struct nt_ofd *flock_next;
    bool sparse;

    // NT_STREAM: a pipe, or a Unix socket (stream.c)
    struct nt_channel *in, *out;
    int type;                   // SOCK_STREAM, SOCK_DGRAM, or 0 for a pipe
    struct nt_unix *local;      // Unix sockets only

    // NT_SOCKET (socket.c)
    SOCKET socket, base;
    int domain, protocol;
    int64_t receive_timeout, send_timeout;  // ms, 0 without
    int reuse_port, reuse_addr;
    bool connected, connecting, listening;
    volatile bool sent_end;         // shutdown(SHUT_WR)
    volatile LONG connect_error;    // errno of a connect() that failed later

    struct nt_epoll *epoll;
};

struct nt_ofd *nt_ofd_new(enum nt_kind kind, int flags);
int nt_fd_new(struct nt_ofd *ofd);          // takes over the reference; -1: it is released
struct nt_ofd *nt_get(int fd);              // with a reference; NULL: errno is EBADF
void nt_put(struct nt_ofd *ofd);
void nt_active(struct nt_ofd *ofd);         // counts it and wakes the waiters
// Calls fn for each description in the table, each with a reference.
void nt_each_ofd(void (*fn)(struct nt_ofd *ofd, void *context), void *context);

// By kind, called by the last nt_put()
void nt_file_close(struct nt_ofd *ofd);
void nt_stream_close(struct nt_ofd *ofd);
void nt_socket_close(struct nt_ofd *ofd);
void nt_epoll_close(struct nt_ofd *ofd);

ssize_t nt_file_read(struct nt_ofd *ofd, void *buf, size_t size, int64_t off);      // off -1: at the offset
ssize_t nt_file_write(struct nt_ofd *ofd, const void *buf, size_t size, int64_t off);
ssize_t nt_foreign_read(struct nt_ofd *ofd, void *buf, size_t size);
ssize_t nt_foreign_write(struct nt_ofd *ofd, const void *buf, size_t size);
int nt_foreign_ready(struct nt_ofd *ofd);

// Pipes and Unix sockets (stream.c)
struct nt_received { int flags; struct nt_ofd *passed; struct px_sockaddr_un from; size_t from_len; };
ssize_t nt_stream_read(struct nt_ofd *ofd, const struct px_iovec *iov, size_t count, int flags, struct nt_received *info);
ssize_t nt_stream_write(struct nt_ofd *ofd, const struct px_iovec *iov, size_t count, int flags, const struct px_sockaddr_un *to, size_t to_len, struct nt_ofd *passed);
int nt_stream_ready(struct nt_ofd *ofd);
size_t nt_stream_available(struct nt_ofd *ofd);
int nt_stream_queues(struct nt_ofd *ofd, struct nt_waitq *queues[3]);
uint64_t nt_stream_activity(struct nt_ofd *ofd);
int nt_unix_new(int type, int flags);
int nt_unix_bind(struct nt_ofd *ofd, const struct px_sockaddr_un *addr, size_t len);
int nt_unix_listen(struct nt_ofd *ofd, int backlog);
int nt_unix_connect(struct nt_ofd *ofd, const struct px_sockaddr_un *addr, size_t len);
struct nt_ofd *nt_unix_accept(struct nt_ofd *ofd);
int nt_unix_shutdown(struct nt_ofd *ofd, int how);
int nt_unix_name(struct nt_ofd *ofd, bool peer, struct px_sockaddr *addr, px_socklen_t *len);
bool nt_unix_listening(struct nt_ofd *ofd);

ssize_t nt_socket_receive(struct nt_ofd *ofd, struct px_msghdr *msg, int flags);
ssize_t nt_socket_send(struct nt_ofd *ofd, const struct px_msghdr *msg, int flags);

// Waits until one of the descriptions has one of its events, for ns (< 0: no limit). Returns how
// many do, 0 when time is up, -1 with errno. `any_wake`: also returns 0 when the thread's event is
// set for another reason, which the caller has put it on a list for.
struct nt_poll { struct nt_ofd *ofd; short events, revents; };
int nt_poll(struct nt_poll *polls, size_t count, int64_t ns, bool any_wake);
void nt_winsock(void);
unsigned nt_interface_index(const char *name);

// Memory that is only there once touched: what the system is given a pointer to has to be.
void nt_touch(const void *buf, size_t size, bool write);
void nt_memory_init(void);

int nt_errno(NTSTATUS status);
int nt_errno_win(DWORD error);
int nt_errno_wsa(int error);
// UTF-8 to UTF-16 and back. A lone surrogate is three bytes, as WTF-8 has it. -1: not UTF-8.
int nt_wide(const char *s, size_t len, WCHAR *out, int room);
int nt_utf8(const WCHAR *s, int len, char *out, size_t room);

#endif
