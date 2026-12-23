// A process that waits for more than a minute is idle, not stuck.
//
//   regress_poll_idle [seconds]     (default 75, must be > 60)
//
// poll_wait() used to end a tty-less process whose group made no progress for
// 60 s, with status 0. Three detached children (setsid: no controlling tty):
//   server - epoll_wait on a listening socket, answers "OK" to a client
//   idler  - epoll_wait without a timeout on a socket nothing comes from:
//            still there afterwards
//   timed  - poll() with a timeout of over 60 s: returns 0 when it is up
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
    _exit(3);
}

static void timed(int seconds) {
    setsid();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        _exit(2);
    struct pollfd p = {.fd = sv[0], .events = POLLIN};
    time_t t = time(NULL);
    int r = poll(&p, 1, seconds * 1000);
    _exit(r == 0 && time(NULL) - t >= seconds - 1 ? 7 : 3);
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 75;
    if (seconds <= 60) {
        printf("FAIL: the wait must be longer than 60 s\n");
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
    pid_t timer = fork();
    if (timer == 0)
        timed(seconds - 5);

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
        fail = "connect to the idle server failed";
    } else {
        struct pollfd pf = {.fd = c, .events = POLLIN};
        if (poll(&pf, 1, 5000) != 1 || read(c, buf, 2) != 2 || memcmp(buf, "OK", 2) != 0)
            fail = "the idle server took the connection but never answered (wedged)";
    }
    close(c);

    int status = 0;
    pid_t r = waitpid(idler, &status, WNOHANG);
    if (fail == NULL && r != 0)
        fail = "the idler was ended";
    r = waitpid(timer, &status, WNOHANG);
    if (fail == NULL && !(r == timer && WIFEXITED(status) && WEXITSTATUS(status) == 7))
        fail = "the timed wait did not end when its time was up";

    // A wedged child never goes, even on SIGKILL: do not wait on it forever.
    kill(server, SIGKILL);
    kill(idler, SIGKILL);
    kill(timer, SIGKILL);
    for (int i = 0; i < 30 && waitpid(server, NULL, WNOHANG) == 0; i++)
        usleep(100000);
    if (fail != NULL) {
        printf("FAIL: %s\n", fail);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
