// An epoll set in another set, or in a poll(): readable when one of its
// members is ready. Electron waits for libuv's set that way, and sd-event,
// GLib and libinput hand out such descriptors.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}

static int add(int ep, int fd, uint32_t events) {
    struct epoll_event e = {.events = events, .data.fd = fd};
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
}
static int ready(int ep, int ms) {
    struct epoll_event e;
    return epoll_wait(ep, &e, 1, ms);
}
static int polled(int ep, int ms) {
    struct pollfd p = {ep, POLLIN};
    int r = poll(&p, 1, ms);
    return r == 1 ? p.revents == POLLIN : r;
}
static double cpu(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static double wall(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void *write_later(void *arg) {
    int *fds = arg;
    usleep(150000);
    uint64_t one = 1;
    write(fds[1], &one, 8);
    return NULL;
}
static void *add_later(void *arg) {
    int *fds = arg;
    usleep(150000);
    add(fds[0], fds[1], EPOLLIN);
    return NULL;
}

// kind: 0 eventfd, 1 pipe, 2 socketpair
static void kinds(int kind) {
    static const char *names[] = {"eventfd", "pipe", "socket"};
    char what[80];
#define CHECK(ok, msg) (snprintf(what, sizeof(what), "%s: %s", names[kind], msg), check(ok, what))
    int fds[2];
    if (kind == 0) fds[0] = fds[1] = eventfd(0, 0);
    else if (kind == 1) pipe(fds);
    else socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
    int in = epoll_create1(0), mid = epoll_create1(0), out = epoll_create1(0);
    uint64_t v = 1;
    CHECK(add(in, fds[0], EPOLLIN) == 0 && add(mid, in, EPOLLIN) == 0 && add(out, mid, EPOLLIN) == 0, "three levels");
    CHECK(ready(out, 20) == 0 && polled(in, 20) == 0, "nothing yet");
    pthread_t t;
    pthread_create(&t, NULL, write_later, fds);
    double t0 = wall();
    CHECK(ready(out, 3000) == 1 && wall() - t0 < 0.9, "wakes a wait");
    pthread_join(t, NULL);
    CHECK(polled(in, 0) == 1 && polled(out, 0) == 1 && ready(out, 0) == 1 && ready(in, 0) == 1, "nobody took the event");
    read(fds[0], &v, 8);
    CHECK(ready(out, 20) == 0 && polled(in, 20) == 0, "over once read");
    double c = cpu();
    CHECK(ready(out, 400) == 0 && cpu() - c < 0.1, "the wait after that sleeps");
    pthread_create(&t, NULL, write_later, fds);
    t0 = wall();
    CHECK(polled(mid, 3000) == 1 && wall() - t0 < 0.9, "wakes a poll()");
    pthread_join(t, NULL);
    read(fds[0], &v, 8);

    // edge-triggered on the outside, and on the inside
    int et = epoll_create1(0);
    add(et, in, EPOLLIN | EPOLLET);
    write(fds[1], &v, 8);
    CHECK(ready(et, 500) == 1 && ready(et, 30) == 0, "edge outside: once");
    read(fds[0], &v, 8);
    ready(et, 0);
    write(fds[1], &v, 8);
    CHECK(ready(et, 500) == 1, "edge outside: again after more");
    int in2 = epoll_create1(0), out2 = epoll_create1(0);
    add(in2, fds[0], EPOLLIN | EPOLLET);
    add(out2, in2, EPOLLIN);
    CHECK(ready(out2, 500) == 1 && ready(in2, 0) == 1 && ready(out2, 30) == 0, "edge inside: over when the inner wait had it");
    write(fds[1], &v, 8);
    CHECK(ready(out2, 500) == 1 && ready(in2, 500) == 1, "edge inside: a new one");

    // a member that is ready already comes in while somebody waits
    int in3 = epoll_create1(0), out3 = epoll_create1(0);
    add(out3, in3, EPOLLIN);
    int arg[2] = {in3, fds[0]};
    pthread_create(&t, NULL, add_later, arg);
    t0 = wall();
    CHECK(ready(out3, 3000) == 1 && wall() - t0 < 0.9, "a ready member added during the wait");
    pthread_join(t, NULL);
    int all[] = {in, mid, out, et, in2, out2, in3, out3, fds[0]};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        close(all[i]);
    if (kind) close(fds[1]);
}

// Plain sets: an edge is reported once, and none is lost for want of room.
static void edges(void) {
    int ep = epoll_create1(0), p[8][2];
    char c;
    struct epoll_event e[8];
    for (int i = 0; i < 8; i++) {
        pipe2(p[i], O_NONBLOCK);
        add(ep, p[i][0], EPOLLIN | (i < 4 ? EPOLLET : EPOLLONESHOT));
        write(p[i][1], "x", 1);
    }
    int seen = 0, n;
    while ((n = epoll_wait(ep, e, 3, 100)) > 0)
        seen += n;
    check(seen == 8, "8 edges and oneshots through room for 3, each once");
    write(p[0][1], "x", 1);
    check(epoll_wait(ep, e, 8, 500) == 1 && e[0].data.fd == p[0][0] && epoll_wait(ep, e, 8, 30) == 0, "a new edge");
    // p[1]'s new edge must not go with the report of p[0]
    int lost = 0;
    for (int i = 0; i < 2000; i++) {
        for (int k = 0; k < 2; k++) {
            struct epoll_event m = {.events = EPOLLIN | EPOLLET, .data.fd = p[k][0]};
            if (i == 0) epoll_ctl(ep, EPOLL_CTL_MOD, p[k][0], &m);
        }
        write(p[i & 1][1], "x", 1);
        epoll_wait(ep, e, 1, 0);
        while (read(p[0][0], &c, 1) == 1) ;
        while (read(p[1][0], &c, 1) == 1) ;
        write(p[0][1], "x", 1);
        write(p[1][1], "x", 1);
        int got = 0;
        while (got != 3 && (n = epoll_wait(ep, e, 1, 1000)) > 0)
            got |= e[0].data.fd == p[0][0] ? 1 : e[0].data.fd == p[1][0] ? 2 : 0;
        lost += got != 3;
    }
    check(lost == 0, "no edge lost next to another's report");
}

// sets, members and waits coming and going in several threads
static volatile int stop;
static int shared_in, shared_out, shared_ev;
static void *churn(void *arg) {
    uint64_t v = 1;
    for (int i = 0; !stop; i++) {
        switch ((long) arg) {
            case 0: { int in = epoll_create1(0); add(in, shared_ev, EPOLLIN); add(shared_out, in, EPOLLIN); ready(in, 0); close(in); break; }
            case 1: write(shared_ev, &v, 8); read(shared_ev, &v, 8); v = 1; break;
            case 2: ready(shared_out, 1); break;
            case 3: polled(shared_in, 1); break;
            case 4: { int p[2]; pipe(p); add(shared_in, p[0], EPOLLIN | EPOLLET); write(p[1], "x", 1); close(p[0]); close(p[1]); break; }
        }
    }
    return NULL;
}

int main(void) {
    printf("== epoll sets in epoll sets ==\n");
    for (int kind = 0; kind < 3; kind++)
        kinds(kind);

    edges();
    int a = epoll_create1(0), b = epoll_create1(0);
    check(add(a, a, EPOLLIN) == -1 && errno == EINVAL, "a set in itself is EINVAL");
    check(add(a, b, EPOLLIN) == 0 && add(b, a, EPOLLIN) == -1 && errno == ELOOP, "a loop is ELOOP");

    shared_in = epoll_create1(0);
    shared_out = epoll_create1(0);
    shared_ev = eventfd(0, EFD_NONBLOCK);
    add(shared_in, shared_ev, EPOLLIN);
    add(shared_out, shared_in, EPOLLIN);
    pthread_t t[10];
    for (long i = 0; i < 10; i++)
        pthread_create(&t[i], NULL, churn, (void *) (i % 5));
    sleep(3);
    stop = 1;
    for (int i = 0; i < 10; i++)
        pthread_join(t[i], NULL);
    check(1, "churn in ten threads");
    printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
