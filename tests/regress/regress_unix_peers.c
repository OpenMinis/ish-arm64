// Who is at the other end of a Unix socket, and the descriptors that go through
// it: closed by another thread while they are sent or accepted, sent to who never
// calls accept(), read by who does not ask for them. The emulator ended, or went
// on with memory that had been given back, or could not be ended.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}

static atomic_int stop, bad;
static struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "/tmp/unix-peers/socket"};

static void *connects(void *arg) {
    (void) arg;
    while (!stop) {
        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        connect(s, (struct sockaddr *) &name, sizeof(name));
        close(s);
    }
    return NULL;
}
static void *fills(void *arg) {
    for (int i = 0; i < 200; i++) {      // (there is room for 128 at least)
        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        connect(s, (struct sockaddr *) &name, sizeof(name));
        close(s);
        ++*(atomic_int *) arg;
    }
    return NULL;
}
static void *closes(void *arg) {
    int next = *(int *) arg;
    while (!stop)
        for (int f = next; f < next + 6; f++)
            close(f);
    return NULL;
}

static ssize_t send_file(int s, int f) {
    char byte = 'x';
    struct iovec iov = {&byte, 1};
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &f, sizeof(int));
    return sendmsg(s, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}


int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/tmp/unix-peers", 0700);
    unlink(name.sun_path);

    // a descriptor that is sent while it is closed
    int pair[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
    fcntl(pair[1], F_SETFL, O_NONBLOCK);
    int next = dup(0);
    close(next);
    pthread_t closer;
    stop = 0;
    pthread_create(&closer, NULL, closes, &next);
    int sent = 0;
    for (int i = 0; i < 4000; i++) {
        int f = open("/dev/null", O_RDONLY);
        char byte = 'x';
        struct iovec iov = {&byte, 1};
        union { char buf[CMSG_SPACE(sizeof(int) * 2)]; struct cmsghdr align; } u;
        memset(&u, 0, sizeof(u));
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * 2);
        memcpy(CMSG_DATA(c), (int[]) {0, f}, sizeof(int) * 2);
        ssize_t n = sendmsg(pair[0], &msg, MSG_DONTWAIT);
        if (n < 0 && errno != EBADF)
            bad++;
        if (n == 1) {
            sent++;
            struct msghdr in = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
            if (recvmsg(pair[1], &in, MSG_CMSG_CLOEXEC) == 1 && in.msg_controllen >= CMSG_LEN(sizeof(int) * 2)) {
                int came[2];
                memcpy(came, CMSG_DATA(CMSG_FIRSTHDR(&in)), sizeof(came));
                close(came[0]);
                close(came[1]);
            }
        }
        close(f);
    }
    stop = 1;
    pthread_join(closer, NULL);
    check("a descriptor sent while it is closed", bad == 0);

    // a connection that is closed by its number before accept() returns
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    check("listen", bind(s, (struct sockaddr *) &name, sizeof(name)) == 0 && listen(s, 16) == 0);
    next = dup(0);
    close(next);
    pthread_t other[2];
    stop = 0;
    pthread_create(&other[0], NULL, connects, NULL);
    pthread_create(&other[1], NULL, closes, &next);
    struct timespec from, now;
    clock_gettime(CLOCK_MONOTONIC, &from);
    int came = 0;
    do {
        int f = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        if (f >= 0) {
            came++;
            close(f);
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - from.tv_sec < 2);
    stop = 1;
    shutdown(s, SHUT_RDWR);
    close(s);
    pthread_join(other[0], NULL);
    pthread_join(other[1], NULL);
    check("connections closed before accept() returns", came > 0);

    // one of a pair that goes to somebody else, twice
    unlink(name.sun_path);
    s = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    bind(s, (struct sockaddr *) &name, sizeof(name));
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
    check("one of a datagram pair connects, and again", connect(pair[0], (struct sockaddr *) &name, sizeof(name)) == 0 &&
          connect(pair[0], (struct sockaddr *) &name, sizeof(name)) == 0);
    char got[16] = "";
    check("the first message is the first that was sent", send(pair[0], "hello", 5, 0) == 5 &&
          recv(s, got, sizeof(got), 0) == 5 && memcmp(got, "hello", 5) == 0 && recv(s, got, sizeof(got), 0) == -1);
    close(pair[0]);
    close(pair[1]);
    close(s);

    // a descriptor for who never accepts: the sender can be ended
    unlink(name.sun_path);
    s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bind(s, (struct sockaddr *) &name, sizeof(name));
    listen(s, 4);
    pid_t child = fork();
    if (child == 0) {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        connect(c, (struct sockaddr *) &name, sizeof(name));
        send_file(c, 0);
        pause();
    }
    usleep(400000);
    kill(child, SIGKILL);
    int gone = 0;
    for (int i = 0; i < 100 && !gone; i++) {
        gone = waitpid(child, NULL, WNOHANG) == child;
        usleep(30000);
    }
    check("who sends to one that never accepts can be ended", gone);
    close(s);

    // more that connect than there is room for: they end with the listener
    unlink(name.sun_path);
    s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bind(s, (struct sockaddr *) &name, sizeof(name));
    listen(s, 4);
    static atomic_int made;
    pthread_t filler;
    pthread_create(&filler, NULL, fills, &made);
    usleep(300000);
    close(s);
    for (int i = 0; i < 500 && made < 200; i++)
        usleep(20000);
    check("who waits to connect goes on when the listener is closed", made == 200);

    // who reads without asking for descriptors: they do not come later instead
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    int files[3];
    struct stat first, came_with;
    char path[] = "/tmp/unix-peers/0", byte;
    for (int i = 0; i < 3; i++) {
        path[sizeof(path) - 2] = (char) ('0' + i);
        files[i] = open(path, O_RDWR | O_CREAT, 0600);
        send_file(pair[0], files[i]);
        if (i == 0)
            read(pair[1], &byte, 1);
        else if (i == 1)
            recv(pair[1], &byte, 1, 0);
    }
    fstat(files[2], &first);
    struct iovec iov = {&byte, 1};
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
    int f = -1;
    if (recvmsg(pair[1], &msg, 0) == 1 && CMSG_FIRSTHDR(&msg) != NULL)
        memcpy(&f, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(f));
    check("read() and recv() leave no descriptor for the next message", fstat(f, &came_with) == 0 && came_with.st_ino == first.st_ino);

    // a socket in the queue of a socket in the queue of a socket ...
    int inner[2], outer[2], deep = 0;
    socketpair(AF_UNIX, SOCK_STREAM, 0, inner);
    while (deep < 20000 && socketpair(AF_UNIX, SOCK_STREAM, 0, outer) == 0) {
        ssize_t n = send_file(outer[0], inner[0]);
        int more = n == 1 && send_file(outer[0], inner[1]) == 1;
        close(inner[0]);
        close(inner[1]);
        memcpy(inner, outer, sizeof(inner));
        if (!more)
            break;
        deep++;
    }
    close(inner[0]);
    close(inner[1]);
    printf("  %d deep\n", deep);
    check("sockets in the queues of sockets", deep > 10 && socketpair(AF_UNIX, SOCK_STREAM, 0, inner) == 0);

    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
