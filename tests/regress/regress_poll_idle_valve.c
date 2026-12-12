// FIX-261212-19: poll_wait's 60 s idle safety valve.
//
//   regress_poll_idle_valve [seconds]     (default 75, must be > 60)
//
// The valve ends a tty-less process whose group made no progress for 60 s
// while it waits in poll/select/epoll (V8 / libuv exit hangs). It used to
// call do_exit_group() from inside poll_wait with poll->lock held; the exit
// closed the set's member fds, whose cleanup takes poll->lock, so the thread
// waited on itself forever and its fds never closed. An idle adb server
// (epoll on its listening socket) was the common victim: its port kept
// completing TCP handshakes in the host's backlog, and every later
// `adb devices` / `adb connect` hung on it.
//
// Two detached children (setsid: no controlling tty):
//   server - epoll_wait on a listening socket, answers "OK" to a client.
//            A server idles by design: the valve must leave it alone.
//   idler  - epoll_wait on one end of a socketpair, nothing ever comes.
//            The valve still ends it, and it must leave (exit status 0).
// After the wait the parent connects to the server and reaps the idler.
// Prints "PASS" or "FAIL: <why>" as its last line.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void serve(int report) {
    setsid();
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(a);
    if (l < 0 || bind(l, (void *) &a, sizeof(a)) < 0 || listen(l, 4) < 0 ||
            getsockname(l, (void *) &a, &len) < 0)
        _exit(2);
    unsigned short port = ntohs(a.sin_port);
    if (write(report, &port, sizeof(port)) != sizeof(port))
        _exit(2);
    close(report);
    int e = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = l};
    epoll_ctl(e, EPOLL_CTL_ADD, l, &ev);
    for (;;) {
        struct epoll_event got;
        if (epoll_wait(e, &got, 1, -1) != 1)
            continue;
        int c = accept(l, NULL, NULL);
        if (c >= 0) {
            (void) !write(c, "OK", 2);
            close(c);
        }
    }
}

static void idle(void) {
    setsid();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        _exit(2);
    int e = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN, .data.fd = sv[0]};
    epoll_ctl(e, EPOLL_CTL_ADD, sv[0], &ev);
    struct epoll_event got;
    epoll_wait(e, &got, 1, -1);
    _exit(3); // nothing ever arrives: only the valve ends this
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 75;
    if (seconds <= 60) {
        printf("FAIL: the wait must be longer than the valve's 60 s\n");
        return 1;
    }
    int p[2];
    if (pipe(p) < 0)
        return 1;
    pid_t server = fork();
    if (server == 0) {
        close(p[0]);
        serve(p[1]);
    }
    close(p[1]);
    unsigned short port = 0;
    if (read(p[0], &port, sizeof(port)) != sizeof(port)) {
        printf("FAIL: the server did not start\n");
        return 1;
    }
    pid_t idler = fork();
    if (idler == 0)
        idle();

    printf("waiting %d s (server on port %d, idler pid %d)\n", seconds, port, idler);
    fflush(stdout);
    struct timespec t = {.tv_sec = seconds};
    while (nanosleep(&t, &t) < 0 && errno == EINTR) {}

    const char *fail = NULL;
    int c = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    char buf[4] = {0};
    if (connect(c, (void *) &a, sizeof(a)) < 0) {
        fail = "connect to the idle server failed (the valve ended it)";
    } else {
        struct pollfd pf = {.fd = c, .events = POLLIN};
        if (poll(&pf, 1, 5000) != 1 || read(c, buf, 2) != 2 || memcmp(buf, "OK", 2) != 0)
            fail = "the idle server took the connection but never answered (wedged)";
    }
    close(c);

    int status = 0;
    pid_t r = waitpid(idler, &status, WNOHANG);
    if (fail == NULL && r == 0)
        fail = "the idler is still there: the valve did not end it, or its exit wedged";
    else if (fail == NULL && !(WIFEXITED(status) && WEXITSTATUS(status) == 0))
        fail = "the idler left, but not with exit status 0";

    // A wedged child never goes, even on SIGKILL: do not wait on it forever.
    kill(server, SIGKILL);
    if (r == 0)
        kill(idler, SIGKILL);
    for (int i = 0; i < 30 && waitpid(server, NULL, WNOHANG) == 0; i++)
        usleep(100000);
    if (fail != NULL) {
        printf("FAIL: %s\n", fail);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
