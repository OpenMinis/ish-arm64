// Pipes, and Unix sockets: buffers in this process. All of ish's guests are in
// it, and Windows has neither unnamed pipes that can be waited for nor
// socketpair().
#include "platform/nt/nt.h"
#include <stdio.h>

#define PIPE_BUF 4096
#define PIPE_SIZE 65536
#define SOCKET_SIZE (208 * 1024)

struct message { struct message *next; size_t size; struct px_sockaddr_un from; size_t from_len; struct nt_ofd *passed; char data[]; };
// A description sent along with bytes (SCM_RIGHTS), at the first of them.
struct mark { struct mark *next; uint64_t at; struct nt_ofd *passed; };

// One direction. Bytes, or messages.
struct nt_channel {
    SRWLOCK lock;
    volatile LONG refs;             // ends that still know it
    bool messages;
    size_t size, room;              // what is in it, and may be
    // bytes: a ring
    char *ring;
    size_t ring_size, start;
    uint64_t taken;                 // bytes read since the start
    struct mark *first_mark, *last_mark;
    // messages
    struct message *first, *last;
    bool reader_gone, writer_gone;
    uint64_t activity;
    struct nt_waitq waiters;        // whoever waits to read or write
};

static struct nt_channel *channel_new(bool messages, size_t room) {
    struct nt_channel *c = calloc(1, sizeof(*c));
    c->refs = 1;
    c->messages = messages;
    c->room = room;
    return c;
}
static void channel_put(struct nt_channel *c) {
    if (c == NULL || InterlockedDecrement(&c->refs) != 0)
        return;
    while (c->first != NULL) {
        struct message *m = c->first;
        c->first = m->next;
        nt_put(m->passed);
        free(m);
    }
    while (c->first_mark != NULL) {
        struct mark *mark = c->first_mark;
        c->first_mark = mark->next;
        nt_put(mark->passed);
        free(mark);
    }
    free(c->ring);
    free(c);
}
static struct nt_channel *channel_get(struct nt_channel *c) { InterlockedIncrement(&c->refs); return c; }
static void channel_changed(struct nt_channel *c) {
    InterlockedIncrement64((volatile LONG64 *) &c->activity);
    nt_waitq_wake(&c->waiters);
}

// Unix sockets with a name, or waiting for connections.
struct nt_unix {
    struct px_sockaddr_un name;
    size_t name_len;
    struct nt_unix *next;           // in `named`
    bool listed, listening, connected;
    struct nt_channel *inbox;       // datagrams
    // connections not accepted yet
    struct pending { struct nt_ofd *ofd; struct pending *next; } *first, *last;
    int waiting, backlog;
    struct nt_waitq arrivals;
    uint64_t activity;
    volatile LONG refs;
    bool closed;
    struct px_sockaddr_un peer;     // datagrams: connected to
    size_t peer_len;
};
static SRWLOCK named_lock = SRWLOCK_INIT;
static struct nt_unix *named;

static struct nt_unix *unix_find(const struct px_sockaddr_un *addr, size_t len) {
    size_t n = strnlen(addr->sun_path, len > offsetof(struct px_sockaddr_un, sun_path) ? len - offsetof(struct px_sockaddr_un, sun_path) : 0);
    for (struct nt_unix *u = named; u != NULL; u = u->next)
        if (strnlen(u->name.sun_path, sizeof(u->name.sun_path)) == n && memcmp(u->name.sun_path, addr->sun_path, n) == 0)
            return u;
    return NULL;
}
static void unix_put(struct nt_unix *u) {
    if (u != NULL && InterlockedDecrement(&u->refs) == 0) {
        channel_put(u->inbox);
        free(u);
    }
}

int px_pipe(int fds[2]) {
    struct nt_channel *c = channel_new(false, PIPE_SIZE);
    struct nt_ofd *in = nt_ofd_new(NT_STREAM, PX_O_RDONLY), *out = nt_ofd_new(NT_STREAM, PX_O_WRONLY);
    in->in = c;
    out->out = channel_get(c);
    fds[0] = nt_fd_new(in);
    if (fds[0] < 0) {
        nt_put(out);
        return -1;
    }
    fds[1] = nt_fd_new(out);
    if (fds[1] < 0) {
        px_close(fds[0]);
        return -1;
    }
    return 0;
}

static struct nt_ofd *unix_ofd(int type, int flags) {
    struct nt_ofd *ofd = nt_ofd_new(NT_STREAM, PX_O_RDWR | flags);
    ofd->type = type;
    ofd->local = calloc(1, sizeof(*ofd->local));
    ofd->local->refs = 1;
    if (type == PX_SOCK_DGRAM) {
        ofd->local->inbox = channel_new(true, SOCKET_SIZE);
        ofd->in = channel_get(ofd->local->inbox);
    }
    return ofd;
}
int nt_unix_new(int type, int flags) {
    if (type == PX_SOCK_SEQPACKET)
        type = PX_SOCK_STREAM;
    if (type != PX_SOCK_STREAM && type != PX_SOCK_DGRAM)
        return fail(PX_ESOCKTNOSUPPORT);
    return nt_fd_new(unix_ofd(type, flags));
}

static void join(struct nt_ofd *a, struct nt_ofd *b) {
    if (a->type == PX_SOCK_DGRAM) {
        a->out = channel_get(b->in);
        b->out = channel_get(a->in);
    } else {
        a->in = channel_new(false, SOCKET_SIZE);
        b->out = channel_get(a->in);
        b->in = channel_new(false, SOCKET_SIZE);
        a->out = channel_get(b->in);
    }
    a->local->connected = b->local->connected = true;
}

int px_socketpair(int domain, int type, int protocol, int fds[2]) {
    (void) protocol;
    int flags = type & PX_SOCK_NONBLOCK ? PX_O_NONBLOCK : 0;
    type &= 0xf;
    if (domain != PX_AF_UNIX)
        return fail(EOPNOTSUPP);
    if (type == PX_SOCK_SEQPACKET)
        type = PX_SOCK_STREAM;
    if (type != PX_SOCK_STREAM && type != PX_SOCK_DGRAM)
        return fail(PX_ESOCKTNOSUPPORT);
    struct nt_ofd *a = unix_ofd(type, flags), *b = unix_ofd(type, flags);
    join(a, b);
    fds[0] = nt_fd_new(a);
    if (fds[0] < 0) {
        nt_put(b);
        return -1;
    }
    fds[1] = nt_fd_new(b);
    if (fds[1] < 0) {
        px_close(fds[0]);
        return -1;
    }
    return 0;
}

static void reader_leaves(struct nt_channel *c) {
    AcquireSRWLockExclusive(&c->lock);
    c->reader_gone = true;
    ReleaseSRWLockExclusive(&c->lock);
    channel_changed(c);
}
static void writer_leaves(struct nt_channel *c) {
    AcquireSRWLockExclusive(&c->lock);
    c->writer_gone = true;
    ReleaseSRWLockExclusive(&c->lock);
    channel_changed(c);
}

void nt_stream_close(struct nt_ofd *ofd) {
    struct nt_unix *u = ofd->local;
    if (u != NULL) {
        AcquireSRWLockExclusive(&named_lock);
        if (u->listed) {
            for (struct nt_unix **at = &named; *at != NULL; at = &(*at)->next) {
                if (*at == u) {
                    *at = u->next;
                    break;
                }
            }
        }
        u->closed = true;
        struct pending *p = u->first;
        u->first = u->last = NULL;
        ReleaseSRWLockExclusive(&named_lock);
        nt_waitq_wake(&u->arrivals);    // who waits for room to connect finds nobody
        while (p != NULL) {     // the clients see the connection end
            struct pending *next = p->next;
            nt_put(p->ofd);
            free(p);
            p = next;
        }
    }
    if (ofd->in != NULL) {
        reader_leaves(ofd->in);
        channel_put(ofd->in);
    }
    if (ofd->out != NULL) {
        // A datagram socket's inbox has any number of writers. Only a pair's tells of the end.
        if (ofd->type != PX_SOCK_DGRAM)
            writer_leaves(ofd->out);
        channel_put(ofd->out);
    }
    unix_put(u);
}

static size_t total(const struct px_iovec *iov, size_t count) {
    size_t n = 0;
    for (size_t i = 0; i < count; i++)
        n += iov[i].iov_len;
    return n;
}

// Copies between the pieces and a flat range, from `skip` bytes into the pieces.
static void copy_pieces(const struct px_iovec *iov, size_t count, size_t skip, char *flat, size_t size, bool out) {
    for (size_t i = 0; i < count && size > 0; i++) {
        if (skip >= iov[i].iov_len) {
            skip -= iov[i].iov_len;
            continue;
        }
        size_t n = iov[i].iov_len - skip;
        if (n > size)
            n = size;
        char *piece = (char *) iov[i].iov_base + skip;
        if (out)
            memcpy(piece, flat, n);
        else
            memcpy(flat, piece, n);
        flat += n;
        size -= n;
        skip = 0;
    }
}

// Waits for a change of the channel. False: interrupted, or time is up (errno).
static bool wait_change(struct px_thread *self, int64_t until) {
    int64_t left = -1;
    if (until >= 0) {
        left = until - nt_now();
        if (left <= 0) {
            errno = EAGAIN;
            return false;
        }
    }
    nt_wait(self, NULL, left);
    return !nt_interrupted(self);
}

// With the lock: up to n bytes from `skip` into what is there, not taken out.
static size_t ring_peek(struct nt_channel *c, const struct px_iovec *iov, size_t count, size_t n) {
    size_t head = c->ring_size - c->start;
    if (head > n)
        head = n;
    copy_pieces(iov, count, 0, c->ring + c->start, head, true);
    copy_pieces(iov, count, head, c->ring, n - head, true);
    return n;
}

// passed: gets what came along with the first byte, or NULL; from: who sent a datagram.
ssize_t nt_stream_read(struct nt_ofd *ofd, const struct px_iovec *iov, size_t count, int flags, struct nt_received *info) {
    struct nt_received unused = {0};
    if (info == NULL)
        info = &unused;
    struct nt_channel *c = ofd->in;
    if (c == NULL)
        return fail(ofd->type == 0 ? EBADF : ofd->local->listening ? EINVAL : ENOTCONN);
    size_t want = total(iov, count);
    if (want == 0 && !c->messages)
        return 0;
    struct px_thread *self = nt_self();
    bool wait = !(ofd->flags & PX_O_NONBLOCK) && !(flags & PX_MSG_DONTWAIT);
    int64_t until = wait && ofd->receive_timeout > 0 ? nt_now() + ofd->receive_timeout * 1000000 : -1;
    size_t done = 0;
    ssize_t result;
    struct nt_waiter waiter;
    bool listed = false;
    for (;;) {
        AcquireSRWLockExclusive(&c->lock);
        if (c->messages && c->first != NULL) {
            struct message *m = c->first;
            size_t n = m->size < want ? m->size : want;
            copy_pieces(iov, count, 0, m->data, n, true);
            if (m->size > want)
                info->flags |= PX_MSG_TRUNC;
            info->from = m->from;
            info->from_len = m->from_len;
            result = (ssize_t) (flags & PX_MSG_TRUNC ? m->size : n);
            if (!(flags & PX_MSG_PEEK)) {
                c->first = m->next;
                if (c->first == NULL)
                    c->last = NULL;
                c->size -= m->size;
                info->passed = m->passed;
            } else {
                m = NULL;
            }
            ReleaseSRWLockExclusive(&c->lock);
            free(m);
            break;
        }
        if (!c->messages && c->size > 0) {
            size_t n = c->size < want - done ? c->size : want - done;
            struct mark *mark = c->first_mark;
            if (mark != NULL && mark->at == c->taken) {
                if (done > 0) {     // that is the next read's
                    ReleaseSRWLockExclusive(&c->lock);
                    result = (ssize_t) done;
                    break;
                }
                if (!(flags & PX_MSG_PEEK)) {
                    info->passed = mark->passed;
                    c->first_mark = mark->next;
                    if (c->first_mark == NULL)
                        c->last_mark = NULL;
                    free(mark);
                    mark = c->first_mark;
                } else {
                    mark = mark->next;
                }
            }
            if (mark != NULL && mark->at - c->taken < n)
                n = (size_t) (mark->at - c->taken);
            struct px_iovec rest[16];
            const struct px_iovec *to = iov;
            size_t to_count = count;
            if (done > 0) {     // MSG_WAITALL, in parts
                size_t skip = done, i = 0;
                while (skip >= iov[i].iov_len)
                    skip -= iov[i++].iov_len;
                to_count = 0;
                for (; i < count && to_count < 16; i++, to_count++) {
                    rest[to_count] = (struct px_iovec) {(char *) iov[i].iov_base + skip, iov[i].iov_len - skip};
                    skip = 0;
                }
                to = rest;
                size_t fits = total(rest, to_count);
                n = n < fits ? n : fits;
            }
            ring_peek(c, to, to_count, n);
            if (!(flags & PX_MSG_PEEK)) {
                c->start = (c->start + n) % c->ring_size;
                c->size -= n;
                c->taken += n;
                if (c->size == 0)
                    c->start = 0;
            }
            ReleaseSRWLockExclusive(&c->lock);
            done += n;
            if (done == want || !(flags & PX_MSG_WAITALL) || (flags & PX_MSG_PEEK)) {
                result = (ssize_t) done;
                break;
            }
            channel_changed(c);
            continue;
        }
        bool end = c->writer_gone || c->reader_gone;    // reader_gone: shutdown(SHUT_RD)
        ReleaseSRWLockExclusive(&c->lock);
        if (end || (done > 0 && !wait)) {
            result = (ssize_t) done;
            break;
        }
        if (!wait) {
            result = fail(EAGAIN);
            break;
        }
        if (!listed) {      // and look again: it may have changed before
            nt_waitq_add(&c->waiters, &waiter, self);
            listed = true;
            continue;
        }
        if (!wait_change(self, until)) {
            result = done > 0 ? (ssize_t) done : -1;
            break;
        }
    }
    int saved = errno;
    if (listed)
        nt_waitq_remove(&c->waiters, &waiter);
    if (result > 0 || c->messages)
        channel_changed(c);     // there is room
    nt_put(unused.passed);
    errno = saved;
    return result;
}

static void ring_grow(struct nt_channel *c, size_t need) {
    if (c->ring_size >= need)
        return;
    size_t size = c->ring_size ? c->ring_size : PIPE_BUF;
    while (size < need)
        size *= 2;
    if (size > c->room)
        size = c->room;
    char *ring = malloc(size);
    size_t head = c->ring_size - c->start;
    if (head > c->size)
        head = c->size;
    if (c->size > 0) {
        memcpy(ring, c->ring + c->start, head);
        memcpy(ring + head, c->ring, c->size - head);
    }
    free(c->ring);
    c->ring = ring;
    c->ring_size = size;
    c->start = 0;
}

// passed: a description to send along; its reference is taken over if something was sent.
ssize_t nt_stream_write(struct nt_ofd *ofd, const struct px_iovec *iov, size_t count, int flags, const struct px_sockaddr_un *to, size_t to_len, struct nt_ofd *passed) {
    struct nt_channel *c = NULL;
    if (to != NULL && ofd->type == PX_SOCK_DGRAM) {
        AcquireSRWLockShared(&named_lock);
        struct nt_unix *u = unix_find(to, to_len);
        if (u != NULL && u->inbox != NULL)
            c = channel_get(u->inbox);
        ReleaseSRWLockShared(&named_lock);
        if (c == NULL)
            return fail(ECONNREFUSED);
    } else if (ofd->out != NULL) {
        c = channel_get(ofd->out);
    } else {
        return fail(ofd->type == 0 ? EBADF : ENOTCONN);
    }
    size_t size = total(iov, count), done = 0;
    struct px_thread *self = nt_self();
    bool wait = !(ofd->flags & PX_O_NONBLOCK) && !(flags & PX_MSG_DONTWAIT);
    int64_t until = wait && ofd->send_timeout > 0 ? nt_now() + ofd->send_timeout * 1000000 : -1;
    ssize_t result;
    struct nt_waiter waiter;
    bool listed = false;
    struct message *message = NULL;
    if (c->messages) {
        if (size > c->room) {
            channel_put(c);
            return fail(EMSGSIZE);
        }
        message = calloc(1, sizeof(*message) + size);
        message->size = size;
        message->passed = passed;
        if (ofd->local != NULL) {
            message->from = ofd->local->name;
            message->from_len = ofd->local->name_len;
        }
        copy_pieces(iov, count, 0, message->data, size, false);
    }
    for (;;) {
        AcquireSRWLockExclusive(&c->lock);
        if (c->reader_gone || (!c->messages && c->writer_gone)) {
            ReleaseSRWLockExclusive(&c->lock);
            result = done > 0 ? (ssize_t) done : fail(c->messages ? ECONNREFUSED : EPIPE);
            break;
        }
        if (c->messages) {
            if (c->size == 0 || c->size + size <= c->room) {
                message->next = NULL;
                if (c->last != NULL)
                    c->last->next = message;
                else
                    c->first = message;
                c->last = message;
                message = NULL;
                c->size += size;
                ReleaseSRWLockExclusive(&c->lock);
                channel_changed(c);
                result = (ssize_t) size;
                break;
            }
            ReleaseSRWLockExclusive(&c->lock);
        } else {
            size_t left = size - done, room = c->room - c->size;
            // Up to PIPE_BUF bytes go in one piece or not at all.
            size_t n = left <= room ? left : ofd->type == 0 && size <= PIPE_BUF ? 0 : room;
            if (n > 0 || left == 0) {
                ring_grow(c, c->size + n);
                if (passed != NULL && n > 0) {
                    struct mark *mark = calloc(1, sizeof(*mark));
                    mark->at = c->taken + c->size;
                    mark->passed = passed;
                    passed = NULL;
                    if (c->last_mark != NULL)
                        c->last_mark->next = mark;
                    else
                        c->first_mark = mark;
                    c->last_mark = mark;
                }
                size_t end = (c->start + c->size) % (c->ring_size ? c->ring_size : 1), first = c->ring_size - end;
                if (first > n)
                    first = n;
                copy_pieces(iov, count, done, c->ring + end, first, false);
                copy_pieces(iov, count, done + first, c->ring, n - first, false);
                c->size += n;
                done += n;
            }
            ReleaseSRWLockExclusive(&c->lock);
            if (n > 0)
                channel_changed(c);
            if (done == size) {
                result = (ssize_t) done;
                break;
            }
            if (n > 0 && wait)
                continue;
        }
        if (!wait) {
            result = done > 0 ? (ssize_t) done : fail(EAGAIN);
            break;
        }
        if (!listed) {
            nt_waitq_add(&c->waiters, &waiter, self);
            listed = true;
            continue;
        }
        if (!wait_change(self, until)) {
            result = done > 0 ? (ssize_t) done : -1;
            break;
        }
    }
    int saved = errno;
    if (listed)
        nt_waitq_remove(&c->waiters, &waiter);
    free(message);
    channel_put(c);
    errno = saved;
    return result;
}

size_t nt_stream_available(struct nt_ofd *ofd) {
    if (ofd->in == NULL)
        return 0;
    AcquireSRWLockShared(&ofd->in->lock);
    size_t n = ofd->in->messages ? ofd->in->first != NULL ? ofd->in->first->size : 0 : ofd->in->size;
    ReleaseSRWLockShared(&ofd->in->lock);
    return n;
}

int nt_stream_ready(struct nt_ofd *ofd) {
    int events = 0;
    struct nt_unix *u = ofd->local;
    if (u != NULL && u->listening)
        return *(struct pending *volatile *) &u->first != NULL ? PX_POLLIN : 0;
    if (u != NULL && ofd->type == PX_SOCK_STREAM && !u->connected)
        return PX_POLLOUT | PX_POLLHUP;
    bool in_ended = false;
    if (ofd->in != NULL) {
        AcquireSRWLockShared(&ofd->in->lock);
        bool any = ofd->in->messages ? ofd->in->first != NULL : ofd->in->size > 0;
        in_ended = ofd->in->writer_gone || ofd->in->reader_gone;
        ReleaseSRWLockShared(&ofd->in->lock);
        if (any)
            events |= PX_POLLIN;
        if (in_ended)
            events |= ofd->type == 0 ? PX_POLLHUP : PX_POLLIN | PX_POLLRDHUP;
    }
    if (ofd->out != NULL) {
        AcquireSRWLockShared(&ofd->out->lock);
        bool gone = ofd->out->reader_gone, closed = ofd->out->writer_gone;
        size_t room = ofd->out->room > ofd->out->size ? ofd->out->room - ofd->out->size : 0;
        ReleaseSRWLockShared(&ofd->out->lock);
        if (gone && ofd->type == 0)
            events |= PX_POLLOUT | PX_POLLERR;
        else if (gone || closed)
            events |= PX_POLLOUT | (in_ended ? PX_POLLHUP : 0);
        else if (room >= PIPE_BUF)
            events |= PX_POLLOUT;
    } else if (ofd->type == PX_SOCK_DGRAM) {
        events |= PX_POLLOUT;
    }
    return events;
}

// The lists that are woken when nt_stream_ready() may have changed.
int nt_stream_queues(struct nt_ofd *ofd, struct nt_waitq *queues[3]) {
    int n = 0;
    if (ofd->in != NULL)
        queues[n++] = &ofd->in->waiters;
    if (ofd->out != NULL && ofd->out != ofd->in)
        queues[n++] = &ofd->out->waiters;
    if (ofd->local != NULL)
        queues[n++] = &ofd->local->arrivals;
    return n;
}
uint64_t nt_stream_activity(struct nt_ofd *ofd) {
    return (ofd->in != NULL ? ofd->in->activity : 0) + (ofd->out != NULL ? ofd->out->activity : 0) + (ofd->local != NULL ? ofd->local->activity : 0);
}

// Unix sockets with names

int nt_unix_bind(struct nt_ofd *ofd, const struct px_sockaddr_un *addr, size_t len) {
    struct nt_unix *u = ofd->local;
    if (len > sizeof(*addr))
        return fail(EINVAL);
    AcquireSRWLockExclusive(&named_lock);
    int error = u->listed ? EINVAL : unix_find(addr, len) != NULL ? EADDRINUSE : 0;
    if (error == 0) {
        memset(&u->name, 0, sizeof(u->name));
        memcpy(&u->name, addr, len);
        u->name_len = len;
        u->next = named;
        named = u;
        u->listed = true;
    }
    ReleaseSRWLockExclusive(&named_lock);
    return error ? fail(error) : 0;
}
int nt_unix_listen(struct nt_ofd *ofd, int backlog) {
    if (ofd->type != PX_SOCK_STREAM)
        return fail(EOPNOTSUPP);
    AcquireSRWLockExclusive(&named_lock);
    bool ok = ofd->local->listed && !ofd->local->connected;
    ofd->local->backlog = backlog < 0 || backlog > 4096 ? 4096 : backlog;
    if (ok)
        ofd->local->listening = true;
    ReleaseSRWLockExclusive(&named_lock);
    return ok ? 0 : fail(EINVAL);
}

int nt_unix_connect(struct nt_ofd *ofd, const struct px_sockaddr_un *addr, size_t len) {
    struct nt_unix *own = ofd->local;
    if (ofd->type == PX_SOCK_DGRAM) {
        AcquireSRWLockShared(&named_lock);
        struct nt_unix *u = unix_find(addr, len);
        struct nt_channel *to = u != NULL && u->inbox != NULL ? channel_get(u->inbox) : NULL;
        ReleaseSRWLockShared(&named_lock);
        if (to == NULL)
            return fail(ECONNREFUSED);
        struct nt_channel *old = InterlockedExchangePointer((void *volatile *) &ofd->out, to);
        channel_put(old);
        return 0;
    }
    if (own->connected)
        return fail(EISCONN);
    struct px_thread *self = nt_self();
    nt_forget_signals(self);
    struct nt_waiter waiter;
    struct nt_unix *listed = NULL;
    int error = 0;
    for (;;) {
        AcquireSRWLockExclusive(&named_lock);
        struct nt_unix *u = unix_find(addr, len);
        error = u == NULL || !u->listening ? ECONNREFUSED : 0;
        if (error == 0 && u->waiting <= u->backlog) {
            struct nt_ofd *other = unix_ofd(PX_SOCK_STREAM, 0);
            other->local->name = u->name;
            other->local->name_len = u->name_len;
            join(ofd, other);
            struct pending *p = calloc(1, sizeof(*p));
            p->ofd = other;
            if (u->last != NULL)
                u->last->next = p;
            else
                u->first = p;
            u->last = p;
            u->waiting++;
            InterlockedIncrement(&u->refs);
            ReleaseSRWLockExclusive(&named_lock);
            InterlockedIncrement64((volatile LONG64 *) &u->activity);
            nt_waitq_wake(&u->arrivals);
            unix_put(u);
            break;
        }
        if (error == 0 && listed == NULL && !(ofd->flags & PX_O_NONBLOCK)) {
            InterlockedIncrement(&u->refs);
            listed = u;
            nt_waitq_add(&u->arrivals, &waiter, self);
            ReleaseSRWLockExclusive(&named_lock);
            continue;
        }
        ReleaseSRWLockExclusive(&named_lock);
        if (error == 0 && (ofd->flags & PX_O_NONBLOCK))
            error = EAGAIN;
        if (error != 0 || !wait_change(self, -1)) {
            error = error ? error : EINTR;
            break;
        }
    }
    if (listed != NULL) {
        nt_waitq_remove(&listed->arrivals, &waiter);
        unix_put(listed);
    }
    return error ? fail(error) : 0;
}

struct nt_ofd *nt_unix_accept(struct nt_ofd *ofd) {
    struct nt_unix *u = ofd->local;
    if (!u->listening) {
        errno = EINVAL;
        return NULL;
    }
    struct px_thread *self = nt_self();
    nt_forget_signals(self);
    struct nt_waiter waiter;
    bool listed = false;
    struct nt_ofd *result = NULL;
    for (;;) {
        AcquireSRWLockExclusive(&named_lock);
        struct pending *p = u->first;
        if (p != NULL) {
            u->first = p->next;
            if (u->first == NULL)
                u->last = NULL;
            u->waiting--;
        }
        ReleaseSRWLockExclusive(&named_lock);
        if (p != NULL) {
            result = p->ofd;
            free(p);
            nt_waitq_wake(&u->arrivals);
            break;
        }
        if (ofd->flags & PX_O_NONBLOCK) {
            errno = EAGAIN;
            break;
        }
        if (!listed) {
            nt_waitq_add(&u->arrivals, &waiter, self);
            listed = true;
            continue;
        }
        if (!wait_change(self, -1))
            break;
    }
    int saved = errno;
    if (listed)
        nt_waitq_remove(&u->arrivals, &waiter);
    errno = saved;
    return result;
}

int nt_unix_shutdown(struct nt_ofd *ofd, int how) {
    if (ofd->type == PX_SOCK_DGRAM ? ofd->out == NULL : !ofd->local->connected)
        return fail(ENOTCONN);
    if ((how == 0 || how == 2) && ofd->in != NULL)
        reader_leaves(ofd->in);
    if ((how == 1 || how == 2) && ofd->out != NULL && ofd->type != PX_SOCK_DGRAM)
        writer_leaves(ofd->out);
    return 0;
}

bool nt_unix_listening(struct nt_ofd *ofd) { return ofd->local != NULL && ofd->local->listening; }

int nt_unix_name(struct nt_ofd *ofd, bool peer, struct px_sockaddr *addr, px_socklen_t *len) {
    struct px_sockaddr_un name = {.sun_family = PX_AF_UNIX};
    size_t size = sizeof(name.sun_family);
    if (peer) {
        if (!ofd->local->connected && ofd->out == NULL)
            return fail(ENOTCONN);
    } else if (ofd->local->name_len != 0) {
        name = ofd->local->name;
        size = ofd->local->name_len;
    }
    memcpy(addr, &name, size < *len ? size : *len);
    *len = (px_socklen_t) size;
    return 0;
}
