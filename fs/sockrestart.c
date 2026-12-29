#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs/sockrestart.h"
#include "fs/fd.h"
#include "fs/poll.h"
#include "fs/sock.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/hostfd.h"
#include "platform/platform.h"
extern const struct fd_ops socket_fdops;

// Everything here: the records, which sockets come back, and the tasks
// waiting. Taken inside poll->lock (poll_wait), so never held while taking a
// poll's lock.
static lock_t sockrestart_lock = LOCK_INITIALIZER;
// The sockets that come back, by fd->sockrestart.listen.
static struct list kept_fds = LIST_INITIALIZER(kept_fds);

struct kept_option {
    int level;
    int name;
    socklen_t length;
    unsigned char value[];
};

struct sockrestart_kept {
    int family, type, protocol; // host
    int backlog; // -1 while not listening
    bool bound;
    bool connected;
    struct sockaddr_storage name;
    socklen_t name_len;
    unsigned count;
    struct kept_option **options;
};

static bool comes_back(struct sockrestart_kept *kept) {
    return kept->backlog >= 0 || (kept->type == SOCK_DGRAM && kept->bound && !kept->connected);
}

// sockrestart_lock held. NULL for a socket that is never put back.
static struct sockrestart_kept *kept_of(struct fd *sock) {
    if (sock->ops != &socket_fdops)
        return NULL;
    if (sock->sockrestart.kept != NULL)
        return sock->sockrestart.kept;
    int family = sock_family_to_real(sock->socket.domain);
    int type = sock->socket.type == SOCK_STREAM_ ? SOCK_STREAM : sock->socket.type == SOCK_DGRAM_ ? SOCK_DGRAM : -1;
    if ((family != AF_INET && family != AF_INET6) || type < 0)
        return NULL;
    struct sockrestart_kept *kept = calloc(1, sizeof(*kept));
    if (kept == NULL)
        return NULL; // not put back, better than a crash
    kept->family = family;
    kept->type = type;
    kept->protocol = sock->socket.protocol;
    kept->backlog = -1;
    sock->sockrestart.kept = kept;
    return kept;
}

// sockrestart_lock held.
static void refile(struct fd *sock, struct sockrestart_kept *kept) {
    bool listed = !list_null(&sock->sockrestart.listen);
    if (comes_back(kept) && !listed)
        list_add(&kept_fds, &sock->sockrestart.listen);
    else if (!comes_back(kept) && listed)
        list_remove(&sock->sockrestart.listen);
}

static bool same_value(struct kept_option *option, int level, int name, const void *value, socklen_t length) {
    return option->level == level && option->name == name && option->length == length &&
        memcmp(option->value, value, length) == 0;
}

// Joining a group adds one more of the option; leaving takes the join back.
// Every other option keeps its last value.
static int joins(int level, int name) {
    if (level == IPPROTO_IP && (name == IP_ADD_MEMBERSHIP || name == MCAST_JOIN_GROUP))
        return 1;
    if (level == IPPROTO_IPV6 && (name == IPV6_JOIN_GROUP || name == MCAST_JOIN_GROUP))
        return 1;
    if (level == IPPROTO_IP && name == IP_DROP_MEMBERSHIP)
        return -IP_ADD_MEMBERSHIP;
    if (level == IPPROTO_IPV6 && name == IPV6_LEAVE_GROUP)
        return -IPV6_JOIN_GROUP;
    if ((level == IPPROTO_IP || level == IPPROTO_IPV6) && name == MCAST_LEAVE_GROUP)
        return -MCAST_JOIN_GROUP;
    return 0;
}

static void remove_option(struct sockrestart_kept *kept, unsigned i) {
    free(kept->options[i]);
    memmove(&kept->options[i], &kept->options[i + 1], (kept->count - i - 1) * sizeof(kept->options[0]));
    kept->count--;
}

void sockrestart_option(struct fd *sock, int level, int name, const void *value, socklen_t length) {
    lock(&sockrestart_lock);
    struct sockrestart_kept *kept = kept_of(sock);
    if (kept == NULL)
        goto out;
    int join = joins(level, name);
    if (join < 0) {
        for (unsigned i = 0; i < kept->count; i++) {
            if (same_value(kept->options[i], level, -join, value, length)) {
                remove_option(kept, i);
                break;
            }
        }
        goto out;
    }
    if (join == 0) {
        for (unsigned i = 0; i < kept->count; i++) {
            if (kept->options[i]->level == level && kept->options[i]->name == name) {
                remove_option(kept, i);
                break;
            }
        }
    }
    struct kept_option *option = malloc(sizeof(*option) + length);
    struct kept_option **options = realloc(kept->options, (kept->count + 1) * sizeof(kept->options[0]));
    if (option == NULL || options == NULL) {
        free(option);
        if (options != NULL)
            kept->options = options;
        goto out;
    }
    option->level = level;
    option->name = name;
    option->length = length;
    memcpy(option->value, value, length);
    kept->options = options;
    kept->options[kept->count++] = option;
out:
    unlock(&sockrestart_lock);
}

// sockrestart_lock held.
static void record_name(struct fd *sock, struct sockrestart_kept *kept) {
    kept->name_len = sizeof(kept->name);
    if (getsockname(sock->real_fd, (struct sockaddr *) &kept->name, &kept->name_len) == 0)
        kept->bound = true;
}

void sockrestart_bound(struct fd *sock) {
    lock(&sockrestart_lock);
    struct sockrestart_kept *kept = kept_of(sock);
    if (kept != NULL) {
        record_name(sock, kept);
        refile(sock, kept);
    }
    unlock(&sockrestart_lock);
}

void sockrestart_begin_listen(struct fd *sock, int backlog) {
    lock(&sockrestart_lock);
    struct sockrestart_kept *kept = kept_of(sock);
    if (kept != NULL) {
        // listen() without bind() takes a port of its own.
        record_name(sock, kept);
        kept->backlog = backlog < 0 ? 0 : backlog;
        refile(sock, kept);
    }
    unlock(&sockrestart_lock);
}

bool sockrestart_is_listening(struct fd *sock) {
    if (sock->ops != &socket_fdops)
        return false;
    lock(&sockrestart_lock);
    bool listening = sock->sockrestart.kept != NULL && sock->sockrestart.kept->backlog >= 0;
    unlock(&sockrestart_lock);
    return listening;
}

void sockrestart_connected(struct fd *sock) {
    lock(&sockrestart_lock);
    struct sockrestart_kept *kept = sock->ops == &socket_fdops ? sock->sockrestart.kept : NULL;
    if (kept != NULL) {
        kept->connected = true;
        refile(sock, kept);
    }
    unlock(&sockrestart_lock);
}

void sockrestart_forget(struct fd *sock) {
    if (sock->ops != &socket_fdops)
        return;
    lock(&sockrestart_lock);
    list_remove_safe(&sock->sockrestart.listen);
    struct sockrestart_kept *kept = sock->sockrestart.kept;
    sock->sockrestart.kept = NULL;
    if (kept != NULL) {
        for (unsigned i = 0; i < kept->count; i++)
            free(kept->options[i]);
        free(kept->options);
        free(kept);
    }
    unlock(&sockrestart_lock);
}

static struct list listen_tasks = LIST_INITIALIZER(listen_tasks);

// Once for a wait, however many sockets are in it: members of a poll are added
// and removed by other threads while it waits (Go's netpoller does).
void sockrestart_begin_wait() {
    lock(&sockrestart_lock);
    if (current->sockrestart.count++ == 0)
        list_add(&listen_tasks, &current->sockrestart.listen);
    unlock(&sockrestart_lock);
}

void sockrestart_end_wait() {
    lock(&sockrestart_lock);
    if (current->sockrestart.count <= 1) {
        current->sockrestart.count = 0;
        list_remove_safe(&current->sockrestart.listen);
    } else {
        current->sockrestart.count--;
    }
    unlock(&sockrestart_lock);
}

void sockrestart_begin_listen_wait(struct fd *sock) {
    if (sock->ops == &socket_fdops)
        sockrestart_begin_wait();
}

void sockrestart_end_listen_wait(struct fd *sock) {
    if (sock->ops == &socket_fdops)
        sockrestart_end_wait();
}

void sockrestart_task_gone(struct task *task) {
    lock(&sockrestart_lock);
    if (task->sockrestart.count > 0)
        list_remove_safe(&task->sockrestart.listen);
    task->sockrestart.count = 0;
    unlock(&sockrestart_lock);
}

bool sockrestart_should_restart_listen_wait() {
    lock(&sockrestart_lock);
    bool punt = current->sockrestart.punt;
    current->sockrestart.punt = false;
    unlock(&sockrestart_lock);
    return punt;
}

// sockrestart_lock held. Only host calls: no other lock is taken.
static bool replace(struct fd *sock, struct sockrestart_kept *kept) {
    int fd = sock->real_fd;
    // Something else may have this number by now: only a socket of the same
    // kind is replaced (one the system took back may not say its type).
    struct stat status;
    int type = 0;
    socklen_t size = sizeof(type);
    if (fstat(fd, &status) != 0 || !S_ISSOCK(status.st_mode) ||
            (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 && type != kept->type))
        return false;
    int flags = fcntl(fd, F_GETFL), descriptor = fcntl(fd, F_GETFD);
    int fresh = host_socket(kept->family, kept->type, kept->protocol);
    if (fresh < 0)
        return false;
#ifdef __APPLE__
    if (kept->family == AF_INET && kept->type == SOCK_DGRAM) {
        int one = 1; // as sys_socket sets it
        setsockopt(fresh, IPPROTO_IP, IP_STRIPHDR, &one, sizeof(one));
    }
#endif
    for (unsigned i = 0; i < kept->count; i++) {
        struct kept_option *option = kept->options[i];
        setsockopt(fresh, option->level, option->name, option->value, option->length);
    }
    if (flags >= 0)
        fcntl(fresh, F_SETFL, flags);
    // The old one goes, and its port with it.
    bool moved = host_dup2(fresh, fd) == fd;
    close(fresh);
    if (!moved)
        return false;
    if (descriptor >= 0)
        fcntl(fd, F_SETFD, descriptor);
    if (bind(fd, (struct sockaddr *) &kept->name, kept->name_len) < 0) {
        printk("sockrestart: binding again failed: %s\n", strerror(errno));
        return false;
    }
    if (kept->backlog >= 0 && listen(fd, kept->backlog) < 0) {
        printk("sockrestart: listening again failed: %s\n", strerror(errno));
        return false;
    }
    return true;
}

// A reference, unless the fd is already closing (its count reached 0 and
// sock_close waits for sockrestart_lock to forget it).
static bool retain_if_open(struct fd *fd) {
    unsigned count = atomic_load(&fd->refcount);
    while (count != 0) {
        if (atomic_compare_exchange_weak(&fd->refcount, &count, count + 1))
            return true;
    }
    return false;
}

int sockrestart_on_resume(int *failed_out) {
    int replaced = 0, failed = 0;
    lock(&sockrestart_lock);
    unsigned room = 0, count = 0;
    struct fd *sock;
    list_for_each_entry(&kept_fds, sock, sockrestart.listen)
        room++;
    struct held { struct fd *sock; bool replaced; } *held = calloc(room ? room : 1, sizeof(*held));
    if (held == NULL) {
        unlock(&sockrestart_lock);
        if (failed_out != NULL)
            *failed_out = (int) room;
        return 0;
    }
    list_for_each_entry(&kept_fds, sock, sockrestart.listen) {
        if (!retain_if_open(sock))
            continue;
        bool done = replace(sock, sock->sockrestart.kept);
        done ? replaced++ : failed++;
        held[count++] = (struct held) {sock, done};
    }
    unlock(&sockrestart_lock);
    // dup2 dropped the old socket's registrations: every poll waiting for it
    // registers the new one (poll->lock, so outside sockrestart_lock; so is
    // fd_close, which may be the last reference and forget the socket).
    for (unsigned i = 0; i < count; i++) {
        if (held[i].replaced)
            poll_refresh_real_fd(held[i].sock);
        fd_close(held[i].sock);
    }
    free(held);
    // And whoever waits in accept() or a poll starts the wait again.
    lock(&sockrestart_lock);
    struct task *task;
    list_for_each_entry(&listen_tasks, task, sockrestart.listen) {
        task->sockrestart.punt = true;
        pthread_kill(task->thread, platform_interrupt_signal());
    }
    unlock(&sockrestart_lock);
    if (failed_out != NULL)
        *failed_out = failed;
    return replaced;
}
