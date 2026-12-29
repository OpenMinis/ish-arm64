// AF_VSOCK between programs of one guest (CID 1, or its own), as Linux has it with
// vsock_loopback: the addresses, listen, accept and connect, the errors, poll, and
// a port space for each network namespace. What the host's side does is in
// run_vsock.sh. Has to be root.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#undef AF_VSOCK
#define AF_VSOCK 40
struct vm { uint16_t family, reserved; uint32_t port, cid; uint8_t flags, zero[3]; };
#define ANY 0xffffffffu

static int passed, failed;
static void check(const char *what, int (*test)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        alarm(10);
        _exit(test());
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("%-60s %s\n", what, st == 1 << 8 ? "ok" : "FAIL");
    if (st == 1 << 8) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)

static int new(int flags) { return socket(AF_VSOCK, SOCK_STREAM | flags, 0); }
static int bound(int s, uint32_t cid, uint32_t port) {
    struct vm a = {.family = AF_VSOCK, .cid = cid, .port = port};
    return bind(s, (void *) &a, sizeof(a));
}
static int to(int s, uint32_t cid, uint32_t port) {
    struct vm a = {.family = AF_VSOCK, .cid = cid, .port = port};
    return connect(s, (void *) &a, sizeof(a));
}
static struct vm name(int s, int peer) {
    struct vm a = {0};
    socklen_t len = sizeof(a);
    if ((peer ? getpeername : getsockname)(s, (void *) &a, &len) != 0 || len != sizeof(a))
        a.family = 0;
    return a;
}

static int addresses(void) {
    int s = new(0), t = new(0), v;
    socklen_t len = sizeof(v);
    struct vm a = {.family = AF_VSOCK, .cid = ANY, .port = 5000};
    SURE(s >= 0 && FAILS(EINVAL, (a.family = 2, bind(s, (void *) &a, sizeof(a)))) && FAILS(EINVAL, (a.family = AF_VSOCK, bind(s, (void *) &a, 8))));
    SURE(name(s, 0).port == ANY && name(s, 0).cid == ANY && bound(s, ANY, 5000) == 0 && name(s, 0).port == 5000 && name(s, 0).cid == ANY);
    SURE(FAILS(EINVAL, bound(s, ANY, 5001)) && FAILS(EADDRINUSE, bound(t, ANY, 5000)) && FAILS(EADDRNOTAVAIL, bound(t, 77777, 5001)));
    SURE(bound(t, ANY, ANY) == 0 && name(t, 0).port >= 1024 && name(t, 0).port != 5000 && name(t, 0).port != ANY);
    SURE(getsockopt(s, SOL_SOCKET, SO_DOMAIN, &v, &len) == 0 && v == AF_VSOCK && getsockopt(s, SOL_SOCKET, SO_TYPE, &v, &len) == 0 && v == SOCK_STREAM);
    close(s);
    s = new(0);
    SURE(bound(s, ANY, 5000) == 0);
    s = new(0);
    SURE(FAILS(EINVAL, listen(s, 1)) && FAILS(ENOTCONN, getpeername(s, (void *) &a, (len = sizeof(a), &len))) && FAILS(ENOTCONN, write(s, "x", 1)));
    return 1;
}
static int talk(void) {
    char buf[16] = "";
    int l = new(0), c = new(0), v = 0;
    socklen_t len = sizeof(v);
    SURE(bound(l, ANY, 6000) == 0 && listen(l, 5) == 0 && to(c, 1, 6000) == 0);
    struct vm from = {0};
    socklen_t from_len = sizeof(from);
    int s = accept(l, (void *) &from, &from_len);
    SURE(s >= 0 && from.family == AF_VSOCK && from.cid == 1 && from.port == name(c, 0).port && from_len == sizeof(from));
    SURE(name(c, 1).cid == 1 && name(c, 1).port == 6000 && name(s, 0).port == 6000 && name(s, 1).port == name(c, 0).port);
    SURE(write(c, "hello", 5) == 5 && read(s, buf, 16) == 5 && memcmp(buf, "hello", 5) == 0 && send(s, "back", 4, 0) == 4 && recv(c, buf, 16, 0) == 4 && memcmp(buf, "back", 4) == 0);
    SURE(FAILS(EISCONN, to(c, 1, 6000)) && getsockopt(c, SOL_SOCKET, SO_ERROR, &v, &len) == 0 && v == 0);
    SURE(shutdown(c, SHUT_WR) == 0 && read(s, buf, 16) == 0 && write(s, "x", 1) == 1 && read(c, buf, 16) == 1);
    close(c);
    close(s);
    // much of it, by two processes
    pid_t child = fork();
    if (child == 0) {
        c = new(0);
        char *big = malloc(1 << 20);
        for (int i = 0; i < 1 << 20; i++)
            big[i] = i * 7 % 251;
        int at = 0, n;
        if (to(c, 1, 6000) == 0)
            while (at < 1 << 20 && (n = write(c, big + at, (1 << 20) - at)) > 0)
                at += n;
        _exit(at == 1 << 20);
    }
    s = accept(l, NULL, NULL);
    static unsigned char in[65536];
    int at = 0, n, good = 1;
    while ((n = read(s, in, sizeof(in))) > 0)
        for (int i = 0; i < n; i++, at++)
            good &= in[i] == at * 7 % 251;
    int st;
    SURE(good && at == 1 << 20 && wait(&st) == child && st == 1 << 8);
    return 1;
}
static int errors(void) {
    int l = new(0), c = new(0);
    SURE(FAILS(ECONNRESET, to(c, 1, 7999)));
    c = new(0);
    SURE(bound(l, ANY, 7000) == 0 && FAILS(ECONNRESET, to(c, 1, 7000)));   // nobody listens yet
    SURE(listen(l, 1) == 0 && FAILS(EINVAL, to(l, 1, 7000)) && FAILS(EADDRNOTAVAIL, bound(new(0), 2, 7001)));
    SURE(FAILS(ESOCKTNOSUPPORT, socket(AF_VSOCK, SOCK_RAW, 0)) && FAILS(EPROTONOSUPPORT, socket(AF_VSOCK, SOCK_STREAM, 6)));
    c = new(0);
    SURE(to(c, 1, 7000) == 0);
    int s = accept(l, NULL, NULL);
    close(l);
    SURE(write(s, "x", 1) == 1);
    c = new(0);
    SURE(FAILS(ECONNRESET, to(c, 1, 7000)));
    // a user has no port below 1024
    SURE(setresuid(1000, 1000, 1000) == 0 && FAILS(EACCES, bound(new(0), ANY, 80)) && bound(new(0), ANY, 1024) == 0);
    return 1;
}
static int waiting(void) {
    int l = new(SOCK_NONBLOCK), c = new(0);
    struct pollfd p = {.fd = l, .events = POLLIN};
    SURE(bound(l, ANY, 8000) == 0 && listen(l, 8) == 0 && FAILS(EAGAIN, accept(l, NULL, NULL)) && poll(&p, 1, 0) == 0);
    pid_t child = fork();
    if (child == 0) {
        usleep(100000);
        int one = to(c, 1, 8000), two = to(new(0), 1, 8000);
        usleep(300000);
        _exit(one == 0 && two == 0);
    }
    close(c);
    SURE(poll(&p, 1, 3000) == 1 && p.revents == POLLIN);
    int s = accept4(l, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    SURE(s >= 0 && fcntl(s, F_GETFD) == FD_CLOEXEC && fcntl(s, F_GETFL) & O_NONBLOCK);
    SURE(poll(&p, 1, 3000) == 1);
    int s2 = accept(l, NULL, NULL);
    SURE(s2 >= 0 && !(fcntl(s2, F_GETFL) & O_NONBLOCK) && FAILS(EAGAIN, accept(l, NULL, NULL)) && poll(&p, 1, 0) == 0);
    char b;
    SURE(FAILS(EAGAIN, read(s, &b, 1)));
    p.fd = s;
    SURE(poll(&p, 1, 3000) == 1 && read(s, &b, 1) == 0);
    int st;
    SURE(wait(&st) == child && st == 1 << 8);
    return 1;
}
static int number(void) {
    int f = open("/dev/vsock", O_RDONLY);
    unsigned cid = 0;
    if (f < 0)
        return 1;
    SURE(ioctl(f, 0x7b9, &cid) == 0 && cid > 2);
    int l = new(0), c = new(0);
    SURE(bound(l, cid, 9000) == 0 && listen(l, 1) == 0 && to(c, cid, 9000) == 0 && accept(l, NULL, NULL) >= 0);
    return 1;
}

static int apart(void) {       // (Linux before 7.0 has one port space for all)
    int l = new(0), c;
    SURE(bound(l, ANY, 9500) == 0 && listen(l, 1) == 0 && unshare(CLONE_NEWNET) == 0);
    c = new(0);
    if (to(c, 1, 9500) == 0)
        return 1;
    int own = new(0);
    SURE(bound(own, ANY, 9500) == 0 && listen(own, 1) == 0 && to(c = new(0), 1, 9500) == 0 && accept(own, NULL, NULL) >= 0);
    // the old one is where it was
    int f = open("/dev/vsock", O_RDONLY);
    unsigned cid = 0;
    SURE(f < 0 || (ioctl(f, 0x7b9, &cid) == 0 && cid > 3));
    return 1;
}
static int loopback(void) {
    int l = new(0), c = new(0), good;
    bound(l, ANY, 4999), listen(l, 1);
    good = to(c, 1, 4999) == 0;
    close(l), close(c);
    return good;
}

int main(void) {
    int s = new(0);
    if (s < 0)
        return printf("no AF_VSOCK: %s\n", strerror(errno)), 1;
    close(s);
    check("addresses", addresses);
    if (loopback()) {
        check("two programs", talk);
        check("errors", errors);
        check("accept and poll", waiting);
        check("its own number", number);
        check("by namespace", apart);
    } else {
        puts("(no module vsock_loopback here: the rest is left out)");
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
