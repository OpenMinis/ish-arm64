// What poll(), epoll and select() say when the other end is closed, or only one
// direction of a socket is shut: which bits, in which sets, and nothing that keeps a
// waiting program busy.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
static double ms(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// With poll() for all there is, and with epoll. What was not asked for is not told, but
// for POLLHUP and POLLERR.
static void ends(const char *what, int fd, int want) {
    const int all = POLLIN | POLLOUT | POLLPRI | POLLRDHUP;
    struct pollfd p = {fd, all}, none = {fd, 0}, out = {fd, POLLOUT};
    poll(&p, 1, 0), poll(&none, 1, 0), poll(&out, 1, 0);
    int e = epoll_create1(0);
    struct epoll_event ev = {.events = all}, got = {0};
    epoll_ctl(e, EPOLL_CTL_ADD, fd, &ev);
    epoll_wait(e, &got, 1, 0);
    close(e);
    int ok = p.revents == want && (int) got.events == want && none.revents == (want & (POLLHUP | POLLERR)) && out.revents == (want & (POLLHUP | POLLERR | POLLOUT));
    check(what, ok);
    if (!ok)
        printf("  want %#x: poll %#x, for nothing %#x, for POLLOUT %#x, epoll %#x\n", want, p.revents, none.revents, out.revents, got.events);
}
// r, w, x: as asked. What comes back: the same letters, and '-' for one that waited its time.
static void sel(const char *what, int fd, const char *ask, const char *want) {
    fd_set set[3];
    char got[5] = "";
    for (int i = 0; i < 3; i++) {
        FD_ZERO(&set[i]);
        if (strchr(ask, "rwx"[i]))
            FD_SET(fd, &set[i]);
    }
    struct timeval time = {0, 100000};
    double start = ms(CLOCK_MONOTONIC), cpu = ms(CLOCK_PROCESS_CPUTIME_ID);
    int n = select(fd + 1, &set[0], &set[1], &set[2], &time), count = 0;
    double took = ms(CLOCK_MONOTONIC) - start, used = ms(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    for (int i = 0; i < 3; i++)
        if (FD_ISSET(fd, &set[i]))
            got[count++] = "rwx"[i];
    if (took > 95)
        strcat(got, "-");
    int ok = n == count && strcmp(got, want) == 0 && used < 50;
    check(what, ok);
    if (!ok)
        printf("  want %s: got %s, select() said %d; %.0f ms, %.0f ms of CPU time\n", want, got, n, took, used);
}

static int later_fd;
static void *later_shut(void *arg) { usleep(50000); shutdown(later_fd, SHUT_WR); return arg; }
static void waits(const char *what, int fd, int events, void *(*later)(void *), int other, int want) {
    pthread_t thread;
    int e = epoll_create1(0);
    struct epoll_event ev = {.events = events}, got = {0};
    epoll_ctl(e, EPOLL_CTL_ADD, fd, &ev);
    later_fd = other;
    if (later != NULL)
        pthread_create(&thread, NULL, later, NULL);
    double start = ms(CLOCK_MONOTONIC), cpu = ms(CLOCK_PROCESS_CPUTIME_ID);
    int n = epoll_wait(e, &got, 1, later != NULL ? 2000 : 200);
    double took = ms(CLOCK_MONOTONIC) - start, used = ms(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    if (later != NULL)
        pthread_join(thread, NULL);
    close(e);
    int ok = (int) got.events == want && n == (want != 0) && used < 60 && (later == NULL || took < 1000);
    check(what, ok);
    if (!ok)
        printf("  want %#x: %#x after %.0f ms, %.0f ms of CPU time\n", want, got.events, took, used);
}

static void tcp(int pair[2]) {
    struct sockaddr_in in = {AF_INET, 0, {htonl(INADDR_LOOPBACK)}};
    socklen_t len = sizeof(in);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    bind(l, (void *) &in, sizeof(in)), listen(l, 5), getsockname(l, (void *) &in, &len);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    connect(pair[0], (void *) &in, sizeof(in));
    pair[1] = accept(l, 0, 0);
    close(l);
}

int main(void) {
    int a[2], b[2], c[2], s[2], t[2];
    pipe(a), pipe(b), pipe(c);
    ends("a pipe: nothing to read", a[0], 0);
    ends("a pipe: can be written", a[1], POLLOUT);
    close(a[0]), close(b[1]), write(c[1], "x", 1), close(c[1]);
    ends("a pipe nobody reads: an error, not a hangup", a[1], POLLOUT | POLLERR);
    ends("a pipe nobody writes", b[0], POLLHUP);
    ends("a pipe nobody writes, with something left", c[0], POLLIN | POLLHUP);
    sel("select(): a pipe nobody reads, for reading", a[1], "r", "r");
    sel("select(): for writing", a[1], "w", "w");
    sel("select(): for exceptions", a[1], "x", "-");
    sel("select(): for all", a[1], "rwx", "rw");
    sel("select(): a pipe nobody writes, for reading", b[0], "r", "r");
    sel("select(): for writing", b[0], "w", "-");
    sel("select(): for exceptions", b[0], "x", "-");
    sel("select(): for all", b[0], "rwx", "r");

    for (int i = 0; i < 2; i++) {
        const char *kind = i ? "TCP" : "Unix";
        char what[80];
#define SAY(...) (snprintf(what, sizeof(what), __VA_ARGS__), what)
        if (i) tcp(s), tcp(t); else socketpair(AF_UNIX, SOCK_STREAM, 0, s), socketpair(AF_UNIX, SOCK_STREAM, 0, t);
        ends(SAY("%s", kind), s[0], POLLOUT);
        waits(SAY("%s: wait for the other side's end alone", kind), s[0], EPOLLRDHUP, later_shut, s[1], EPOLLRDHUP);
        usleep(20000);
        ends(SAY("%s: the other side sends no more", kind), s[0], POLLIN | POLLOUT | POLLRDHUP);
        ends(SAY("%s: and itself still can be sent to", kind), s[1], POLLOUT);
        waits(SAY("%s: that is no hangup, and nobody is kept busy", kind), s[0], EPOLLPRI, NULL, 0, 0);
        sel(SAY("%s, select(): for exceptions", kind), s[0], "x", "-");
        sel(SAY("%s, select(): for all", kind), s[0], "rwx", "rw");
        check(SAY("%s: it can still be written", kind), write(s[0], "y", 1) == 1);
        shutdown(s[0], SHUT_WR);
        usleep(20000);
        ends(SAY("%s: both directions are shut", kind), s[0], POLLIN | POLLOUT | POLLRDHUP | POLLHUP);
        shutdown(t[0], SHUT_WR);
        ends(SAY("%s: only its own is", kind), t[0], POLLOUT);
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
