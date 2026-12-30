// poll() and epoll. Sockets are waited for with the request that select() and
// wepoll use, which takes any number of them at once and can be cancelled;
// everything else tells its list of waiting threads.
#include "platform/nt/nt.h"
#include <stdio.h>

#define IOCTL_AFD_POLL 0x00012024
#define AFD_RECEIVE 0x001
#define AFD_RECEIVE_EXPEDITED 0x002
#define AFD_SEND 0x004
#define AFD_DISCONNECT 0x008
#define AFD_ABORT 0x010
#define AFD_LOCAL_CLOSE 0x020
#define AFD_ACCEPT 0x080
#define AFD_CONNECT_FAIL 0x100
struct afd_handle { HANDLE handle; ULONG events; NTSTATUS status; };
struct afd_poll { LARGE_INTEGER timeout; ULONG count, exclusive; struct afd_handle handles[]; };
NTSYSAPI NTSTATUS NTAPI NtCancelIoFileEx(HANDLE, IO_STATUS_BLOCK *, IO_STATUS_BLOCK *);

static HANDLE afd;
static INIT_ONCE afd_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK afd_open(PINIT_ONCE once, void *a, void **b) {
    (void) once, (void) a, (void) b;
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\Device\\Afd\\ish");
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, 0, NULL, NULL);
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtCreateFile(&afd, SYNCHRONIZE, &attributes, &io, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, 0, NULL, 0);
    if (!NT_SUCCESS(status))
        fprintf(stderr, "platform/nt: no way to wait for sockets (%08lx)\n", (unsigned long) status);
    return TRUE;
}

// A TCP socket that is neither: there is nothing the system would report about it.
static bool idle_socket(const struct nt_ofd *ofd) {
    return ofd->type == PX_SOCK_STREAM && !ofd->connected && !ofd->connecting && !ofd->listening;
}

static ULONG afd_events(const struct nt_ofd *ofd, int events) {
    ULONG wanted = AFD_ABORT | AFD_CONNECT_FAIL | AFD_LOCAL_CLOSE;
    if (ofd->sent_end)
        wanted |= AFD_DISCONNECT;   // then it is a hangup, which nobody has to ask for
    if (events & PX_POLLIN)
        wanted |= AFD_RECEIVE | AFD_ACCEPT | AFD_DISCONNECT;
    if (events & PX_POLLRDHUP)
        wanted |= AFD_DISCONNECT;
    if (events & PX_POLLPRI)
        wanted |= AFD_RECEIVE_EXPEDITED;
    if (events & PX_POLLOUT)
        wanted |= AFD_SEND;
    return wanted;
}
static int from_afd(struct nt_ofd *ofd, const struct afd_handle *got) {
    int events = 0;
    if (got->events & (AFD_RECEIVE | AFD_ACCEPT))
        events |= PX_POLLIN;
    if (got->events & AFD_DISCONNECT)
        events |= PX_POLLIN | PX_POLLRDHUP | (ofd->sent_end ? PX_POLLHUP : 0);
    if (got->events & AFD_RECEIVE_EXPEDITED)
        events |= PX_POLLPRI;
    if (got->events & AFD_SEND) {
        events |= PX_POLLOUT;
        ofd->connected = true;
    }
    if (got->events & AFD_ABORT)
        events |= PX_POLLIN | PX_POLLOUT | PX_POLLERR | PX_POLLHUP | PX_POLLRDHUP;
    if (got->events & AFD_CONNECT_FAIL) {
        events |= PX_POLLIN | PX_POLLOUT | PX_POLLERR | PX_POLLHUP;
        LONG error;
        switch (got->status) {
        case STATUS_CONNECTION_REFUSED: error = ECONNREFUSED; break;
        case STATUS_IO_TIMEOUT:
        case STATUS_TIMEOUT: error = ETIMEDOUT; break;
        case STATUS_NETWORK_UNREACHABLE: error = ENETUNREACH; break;
        case STATUS_HOST_UNREACHABLE: error = EHOSTUNREACH; break;
        case STATUS_CONNECTION_RESET: error = ECONNRESET; break;
        default: error = 0; break;      // getsockopt() may know
        }
        if (error != 0)
            InterlockedCompareExchange(&ofd->connect_error, error, 0);
    }
    if (got->events & AFD_LOCAL_CLOSE)
        events |= PX_POLLNVAL;
    return events;
}

static int gather(struct nt_poll *polls, size_t count, const struct afd_poll *info) {
    int ready = 0;
    ULONG k = 0;
    // What comes back is a shorter list, in the same order.
    for (size_t i = 0; i < count && k < info->count; i++) {
        if (polls[i].ofd == NULL || polls[i].ofd->kind != NT_SOCKET || (HANDLE) polls[i].ofd->base != info->handles[k].handle)
            continue;
        polls[i].revents = (short) (from_afd(polls[i].ofd, &info->handles[k]) & (polls[i].events | PX_POLLERR | PX_POLLHUP | PX_POLLNVAL));
        ready += polls[i].revents != 0;
        k++;
    }
    return ready;
}

#define FEW 16
struct flat;
static void epoll_flatten(struct nt_epoll *ep, struct flat *flat, size_t top);
static int nt_epoll_queue(struct nt_ofd *ofd, struct nt_waitq **queue);
static int poll_flat(struct nt_poll *polls, size_t count, int64_t ns, bool any_wake) {
    struct px_thread *self = nt_self();
    int64_t until = ns > 0 ? nt_now() + ns : 0;
    size_t sockets = 0, others = 0;
    bool foreign = false;
    for (size_t i = 0; i < count; i++) {
        polls[i].revents = 0;
        if (polls[i].ofd == NULL)
            continue;
        if (polls[i].ofd->kind == NT_SOCKET)
            sockets++;
        else if (polls[i].ofd->kind == NT_STREAM || polls[i].ofd->kind == NT_EPOLL)
            others++;
        else if (polls[i].ofd->kind == NT_FOREIGN)
            foreign = true;
    }
    char few_afd[sizeof(struct afd_poll) + FEW * sizeof(struct afd_handle)] __attribute__((aligned(16)));
    size_t info_size = sizeof(struct afd_poll) + sockets * sizeof(struct afd_handle);
    struct afd_poll *info = sockets <= FEW ? (struct afd_poll *) few_afd : malloc(info_size);
    struct nt_waiter few_waiters[FEW], *waiters = NULL;
    struct nt_waitq *few_queues[FEW], **queues = NULL;
    size_t listed = 0;
    if (sockets > 0) {
        nt_winsock();
        InitOnceExecuteOnce(&afd_once, afd_open, NULL, NULL);
    }

    int result = 0;
    bool last = ns == 0;        // look once more, do not wait
    for (bool first = true;; first = false) {
        int ready = 0;
        for (size_t i = 0; i < count; i++) {
            struct nt_ofd *ofd = polls[i].ofd;
            if (ofd == NULL)
                continue;
            int events = 0;
            switch (ofd->kind) {
            case NT_FILE:
            case NT_DIR: events = PX_POLLIN | PX_POLLOUT; break;
            case NT_STREAM: events = nt_stream_ready(ofd); break;
            case NT_FOREIGN: events = nt_foreign_ready(ofd); break;
            case NT_SOCKET: events = idle_socket(ofd) ? PX_POLLOUT | PX_POLLHUP : 0; break;
            case NT_EPOLL: break;       // what is in it is in the list, too: nt_poll()
            }
            polls[i].revents = (short) (events & (polls[i].events | PX_POLLERR | PX_POLLHUP | PX_POLLNVAL));
            ready += polls[i].revents != 0;
        }
        // Only wait once on every list and having looked again since.
        bool wait = !last && ready == 0 && !(first && others > 0);
        bool pending = false;
        IO_STATUS_BLOCK io;
        if (sockets > 0) {
            ULONG n = 0;
            for (size_t i = 0; i < count; i++)
                if (polls[i].ofd != NULL && polls[i].ofd->kind == NT_SOCKET && !idle_socket(polls[i].ofd))
                    info->handles[n++] = (struct afd_handle) {(HANDLE) polls[i].ofd->base, afd_events(polls[i].ofd, polls[i].events), 0};
            if (n > 0) {
                info->timeout.QuadPart = wait ? INT64_MAX : 0;
                info->count = n;
                info->exclusive = 0;
                ResetEvent(self->io);
                io.Status = STATUS_PENDING;
                NTSTATUS status = NtDeviceIoControlFile(afd, self->io, NULL, NULL, &io, IOCTL_AFD_POLL, info, (ULONG) info_size, info, (ULONG) info_size);
                pending = status == STATUS_PENDING;
                if (pending && !wait) {     // answers at once
                    WaitForSingleObject(self->io, INFINITE);
                    status = io.Status;
                    pending = false;
                }
                if (status == STATUS_SUCCESS)
                    ready += gather(polls, count, info);
            }
        }
        if (ready > 0 && !pending) {
            result = ready;
            break;
        }
        if (first && others > 0 && !last) {
            waiters = others * 3 <= FEW ? few_waiters : malloc(others * 3 * sizeof(*waiters));
            queues = others * 3 <= FEW ? few_queues : malloc(others * 3 * sizeof(*queues));
            for (size_t i = 0; i < count; i++) {
                if (polls[i].ofd == NULL || (polls[i].ofd->kind != NT_STREAM && polls[i].ofd->kind != NT_EPOLL))
                    continue;
                int n = polls[i].ofd->kind == NT_EPOLL ? nt_epoll_queue(polls[i].ofd, &queues[listed]) : nt_stream_queues(polls[i].ofd, &queues[listed]);
                for (int k = 0; k < n; k++, listed++)
                    nt_waitq_add(queues[listed], &waiters[listed], self);
            }
            continue;
        }
        if (last) {
            result = 0;
            break;
        }
        int64_t left = -1;
        if (ns > 0) {
            left = until - nt_now();
            if (left < 0)
                left = 0;
        }
        // Nothing tells when a console or somebody's pipe has something.
        if (foreign && (left < 0 || left > 10000000))
            left = 10000000;
        int woken = nt_wait(self, pending ? self->io : NULL, left);
        if (pending) {
            if (woken != 1) {
                IO_STATUS_BLOCK cancelled;
                NtCancelIoFileEx(afd, &io, &cancelled);
                WaitForSingleObject(self->io, INFINITE);
            }
            if (io.Status == STATUS_SUCCESS) {
                ready = gather(polls, count, info);
                if (ready > 0) {
                    result = ready;
                    break;
                }
            }
        }
        if (nt_interrupted(self)) {
            result = -1;
            break;
        }
        if (woken == 0 && any_wake)
            last = true;
        if (ns > 0 && nt_now() >= until)
            last = true;
    }

    int saved = errno;
    for (size_t i = 0; i < listed; i++)
        nt_waitq_remove(queues[i], &waiters[i]);
    if (waiters != few_waiters)
        free(waiters);
    if (queues != few_queues)
        free(queues);
    if ((char *) info != few_afd)
        free(info);
    errno = saved;
    return result;
}

// An epoll set in the list is ready when something in it is. For that its entries join the list.
struct flat { struct nt_poll *polls; size_t *top; size_t count, room; };
static void flat_add(struct flat *flat, struct nt_poll poll, size_t top) {
    if (flat->count == flat->room) {
        flat->room = flat->room * 2 + 32;
        flat->polls = realloc(flat->polls, flat->room * sizeof(*flat->polls));
        flat->top = realloc(flat->top, flat->room * sizeof(*flat->top));
    }
    flat->polls[flat->count] = poll;
    flat->top[flat->count++] = top;
}

int nt_poll(struct nt_poll *polls, size_t count, int64_t ns, bool any_wake) {
    bool sets = false;
    for (size_t i = 0; i < count; i++)
        sets |= polls[i].ofd != NULL && polls[i].ofd->kind == NT_EPOLL;
    if (!sets)
        return poll_flat(polls, count, ns, any_wake);
    int64_t until = ns > 0 ? nt_now() + ns : 0;
    for (;;) {
        struct flat flat = {0};
        for (size_t i = 0; i < count; i++)
            flat_add(&flat, polls[i], i);
        for (size_t i = 0; i < flat.count; i++)     // grows meanwhile: sets in sets
            if (flat.polls[i].ofd != NULL && flat.polls[i].ofd->kind == NT_EPOLL)
                epoll_flatten(flat.polls[i].ofd->epoll, &flat, flat.top[i]);
        int64_t left = ns <= 0 ? ns : until - nt_now();
        if (ns > 0 && left < 0)
            left = 0;
        // Any wake: a set may hold others by now.
        int result = poll_flat(flat.polls, flat.count, left, true), saved = errno, ready = 0;
        for (size_t i = 0; i < count; i++)
            polls[i].revents = flat.polls[i].revents;
        for (size_t i = count; i < flat.count; i++) {
            if (result > 0 && flat.polls[i].revents != 0)
                polls[flat.top[i]].revents |= polls[flat.top[i]].events & PX_POLLIN;
            nt_put(flat.polls[i].ofd);
        }
        for (size_t i = 0; i < count; i++)
            ready += polls[i].revents != 0;
        free(flat.polls);
        free(flat.top);
        errno = saved;
        if (result < 0 || ready > 0 || any_wake || left == 0)
            return result < 0 ? -1 : ready;
    }
}

int px_poll(struct px_pollfd *fds, unsigned long count, int timeout_ms) {
    struct nt_poll few[FEW], *polls = count <= FEW ? few : malloc(count * sizeof(*polls));
    int bad = 0;
    for (unsigned long i = 0; i < count; i++) {
        polls[i] = (struct nt_poll) {.events = fds[i].events};
        fds[i].revents = 0;
        if (fds[i].fd >= 0 && (polls[i].ofd = nt_get(fds[i].fd)) == NULL) {
            fds[i].revents = PX_POLLNVAL;
            bad++;
        }
    }
    nt_forget_signals(nt_self());
    int result = nt_poll(polls, count, bad ? 0 : timeout_ms < 0 ? -1 : (int64_t) timeout_ms * 1000000, false);
    for (unsigned long i = 0; i < count; i++) {
        if (polls[i].ofd != NULL) {
            if (result > 0)
                fds[i].revents = polls[i].revents;
            nt_put(polls[i].ofd);
        }
    }
    if (polls != few)
        free(polls);
    return result < 0 ? -1 : result + bad;
}

// epoll: a kept list for nt_poll(). Edge-triggered entries say each event once, and again after
// something happened to the description: data that came or was read, room that was made or used.

struct entry { uint64_t id; int fd; struct nt_ofd *ofd; struct px_epoll_event event; uint32_t told; uint64_t activity; };
struct nt_epoll {
    SRWLOCK lock;
    struct entry *entries;
    size_t count, room;
    uint64_t last_id;
    struct nt_waitq waiting;    // threads in epoll_wait(), for changes to the list
};

static uint64_t activity_of(struct nt_ofd *ofd) {
    uint64_t activity = (uint64_t) ofd->activity + (ofd->kind == NT_STREAM ? nt_stream_activity(ofd) : 0);
    if (ofd->kind == NT_EPOLL) {    // a set in a set: that of everything in it
        AcquireSRWLockShared(&ofd->epoll->lock);
        activity += ofd->epoll->last_id;
        for (size_t i = 0; i < ofd->epoll->count; i++)
            activity += activity_of(ofd->epoll->entries[i].ofd);
        ReleaseSRWLockShared(&ofd->epoll->lock);
    }
    return activity;
}

static int nt_epoll_queue(struct nt_ofd *ofd, struct nt_waitq **queue) {
    *queue = &ofd->epoll->waiting;
    return 1;
}

// What a wait on this set would look at now, with references.
static void epoll_flatten(struct nt_epoll *ep, struct flat *flat, size_t top) {
    AcquireSRWLockShared(&ep->lock);
    for (size_t i = 0; i < ep->count; i++) {
        struct entry *entry = &ep->entries[i];
        uint32_t want = entry->event.events;
        if (want == 0)
            continue;
        if (want & PX_EPOLLET && activity_of(entry->ofd) == entry->activity) {
            if (entry->told & (PX_POLLERR | PX_POLLHUP))
                continue;
            want &= ~entry->told;
        }
        InterlockedIncrement(&entry->ofd->refs);
        flat_add(flat, (struct nt_poll) {.ofd = entry->ofd, .events = (short) (want & 0x3fff)}, top);
    }
    ReleaseSRWLockShared(&ep->lock);
}

int px_epoll_create1(int flags) {
    (void) flags;
    struct nt_ofd *ofd = nt_ofd_new(NT_EPOLL, PX_O_RDWR);
    if (ofd == NULL)
        return -1;
    ofd->epoll = calloc(1, sizeof(*ofd->epoll));
    return nt_fd_new(ofd);
}
void nt_epoll_close(struct nt_ofd *ofd) {
    for (size_t i = 0; i < ofd->epoll->count; i++)
        nt_put(ofd->epoll->entries[i].ofd);
    free(ofd->epoll->entries);
    free(ofd->epoll);
}

// An entry keeps its description alive, where Linux drops it with the last descriptor. ish removes
// what it closes first (poll_cleanup_fd()); what is left is dropped here once nothing else has it.
static void drop_closed(struct nt_epoll *ep) {
    for (size_t i = 0; i < ep->count;) {
        if (ep->entries[i].ofd->refs == 1) {
            nt_put(ep->entries[i].ofd);
            ep->entries[i] = ep->entries[--ep->count];
        } else {
            i++;
        }
    }
}

int px_epoll_ctl(int epfd, int op, int fd, struct px_epoll_event *event) {
    struct nt_ofd *own = nt_get(epfd);
    if (own == NULL)
        return -1;
    struct nt_ofd *ofd = nt_get(fd);
    if (ofd == NULL || own->kind != NT_EPOLL || ofd == own || ofd->kind == NT_FILE || ofd->kind == NT_DIR) {
        int error = ofd == NULL ? EBADF : own->kind != NT_EPOLL || ofd == own ? EINVAL : EPERM;
        nt_put(ofd);
        nt_put(own);
        return fail(error);
    }
    struct nt_epoll *ep = own->epoll;
    int error = 0;
    AcquireSRWLockExclusive(&ep->lock);
    struct entry *entry = NULL;
    for (size_t i = 0; i < ep->count; i++)
        if (ep->entries[i].fd == fd && ep->entries[i].ofd == ofd)
            entry = &ep->entries[i];
    if (op == 1) {
        if (entry != NULL) {
            error = EEXIST;
        } else {
            drop_closed(ep);
            if (ep->count == ep->room)
                ep->entries = realloc(ep->entries, (ep->room = ep->room * 2 + 8) * sizeof(*ep->entries));
            ep->entries[ep->count++] = (struct entry) {.id = ++ep->last_id, .fd = fd, .ofd = ofd, .event = *event};
            ofd = NULL;     // the entry has the reference
        }
    } else if (entry == NULL) {
        error = ENOENT;
    } else if (op == 3) {
        entry->event = *event;
        entry->told = 0;
    } else {
        nt_put(entry->ofd);
        *entry = ep->entries[--ep->count];
    }
    ReleaseSRWLockExclusive(&ep->lock);
    if (error == 0)
        nt_waitq_wake(&ep->waiting);
    nt_put(ofd);
    nt_put(own);
    return error ? fail(error) : 0;
}

// One entry as a wait sees it.
struct seen { uint64_t id; struct nt_ofd *ofd; struct nt_waiter waiter; bool listed; };

// One look, or one wait until something changes. How many events; 0: nothing yet; -1: errno.
static int epoll_once(struct nt_epoll *ep, struct px_thread *self, struct px_epoll_event *events, int max, int64_t ns) {
    struct nt_poll few_polls[FEW], *polls = few_polls;
    struct seen few_seen[FEW], *seen = few_seen;
    AcquireSRWLockExclusive(&ep->lock);
    drop_closed(ep);
    size_t count = ep->count;
    if (count > FEW) {
        polls = malloc(count * sizeof(*polls));
        seen = malloc(count * sizeof(*seen));
    }
    for (size_t i = 0; i < count; i++) {
        struct entry *entry = &ep->entries[i];
        uint32_t want = entry->event.events;
        InterlockedIncrement(&entry->ofd->refs);
        seen[i] = (struct seen) {.id = entry->id, .ofd = entry->ofd};
        polls[i] = (struct nt_poll) {.ofd = entry->ofd};
        if (want & PX_EPOLLET) {
            // On its list before the look at it: what happens after is told.
            nt_waitq_add(&entry->ofd->waiters, &seen[i].waiter, self);
            seen[i].listed = true;
            uint64_t activity = activity_of(entry->ofd);
            if (activity != entry->activity) {
                entry->activity = activity;
                entry->told = 0;
            }
            want &= ~entry->told;
            // An end that was told stays: it must not end this wait again.
            if (entry->told & (PX_POLLERR | PX_POLLHUP))
                polls[i].ofd = NULL;
        }
        polls[i].events = (short) (want & 0x3fff);
        if (entry->event.events == 0)       // a one-shot that has fired
            polls[i].ofd = NULL;
    }
    ReleaseSRWLockExclusive(&ep->lock);

    int ready = nt_poll(polls, count, ns, true), saved = errno, n = 0;

    AcquireSRWLockExclusive(&ep->lock);
    for (size_t i = 0; ready > 0 && i < count && n < max; i++) {
        if (polls[i].ofd == NULL || polls[i].revents == 0)
            continue;
        // The list may be another by now.
        for (size_t k = 0; k < ep->count; k++) {
            struct entry *entry = &ep->entries[(i + k) % ep->count];
            if (entry->id != seen[i].id)
                continue;
            events[n] = entry->event;
            events[n++].events = (uint16_t) polls[i].revents;
            if (entry->event.events & PX_EPOLLET)
                entry->told |= (uint16_t) polls[i].revents;
            if (entry->event.events & PX_EPOLLONESHOT)
                entry->event.events = 0;
            break;
        }
    }
    ReleaseSRWLockExclusive(&ep->lock);
    for (size_t i = 0; i < count; i++) {
        if (seen[i].listed)
            nt_waitq_remove(&seen[i].ofd->waiters, &seen[i].waiter);
        nt_put(seen[i].ofd);
    }
    if (polls != few_polls) {
        free(polls);
        free(seen);
    }
    errno = saved;
    return ready < 0 ? -1 : n;
}

int px_epoll_wait(int epfd, struct px_epoll_event *events, int max, int timeout_ms) {
    struct nt_ofd *own = nt_get(epfd);
    if (own == NULL)
        return -1;
    if (own->kind != NT_EPOLL || max <= 0) {
        nt_put(own);
        return fail(EINVAL);
    }
    struct px_thread *self = nt_self();
    nt_forget_signals(self);
    struct nt_waiter waiter;
    nt_waitq_add(&own->epoll->waiting, &waiter, self);
    int64_t until = nt_now() + (int64_t) timeout_ms * 1000000;
    int n;
    for (;;) {
        int64_t left = timeout_ms < 0 ? -1 : until - nt_now();
        if (timeout_ms >= 0 && left < 0)
            left = 0;
        n = epoll_once(own->epoll, self, events, max, left);
        if (n != 0 || left == 0)
            break;
    }
    int saved = errno;
    nt_waitq_remove(&own->epoll->waiting, &waiter);
    nt_put(own);
    errno = saved;
    return n;
}
