// Socket calls as Linux answers them, also for lengths that no program should
// give but any can: below zero, or past everything. The emulator is the app's own
// process, so what a real kernel answers with an error must not end it, nor hand
// out or write its memory.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int good) {
    printf("%-64s %s\n", what, good ? "ok" : "FAIL");
    fflush(stdout);
    good ? passed++ : failed++;
}
// the result and errno of one call
static __attribute__((unused)) long r;
#define CALL(...) (errno = 0, r = (long) syscall(__VA_ARGS__))
#define FAILS(error, ...) (CALL(__VA_ARGS__) == -1 && errno == (error))

static void unix_names(void) {
    struct sockaddr_un name = {AF_UNIX, "/tmp/sockets-name"};
    unlink(name.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM, 0), t = socket(AF_UNIX, SOCK_STREAM, 0);
    check("bind()", bind(s, (void *) &name, sizeof(name)) == 0);
    check("bind() to a name that is taken: EADDRINUSE", bind(t, (void *) &name, sizeof(name)) < 0 && errno == EADDRINUSE);
    close(s);
    check("connect() where nobody is anymore: ECONNREFUSED", connect(t, (void *) &name, sizeof(name)) < 0 && errno == ECONNREFUSED);
    close(t);
    unlink(name.sun_path);
}

static char big[1 << 20];
static int untouched(size_t from, size_t to) {
    for (size_t i = from; i < to; i++)
        if (big[i] != 0x55)
            return 0;
    return 1;
}

static void sockets(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    check("setsockopt with less than nothing", FAILS(EINVAL, SYS_setsockopt, s, SOL_SOCKET, SO_REUSEADDR, &one, -1));
    *(int *) big = 1;
    CALL(SYS_setsockopt, s, SOL_SOCKET, SO_REUSEADDR, big, INT_MAX);
    check("setsockopt with 2 GB", r == 0);
    socklen_t n = -1;
    check("getsockopt into less than nothing", FAILS(EINVAL, SYS_getsockopt, s, SOL_SOCKET, SO_TYPE, big, &n));
    n = 2;
    memset(big, 0x55, 100);
    check("TCP_CONGESTION into two bytes", CALL(SYS_getsockopt, s, IPPROTO_TCP, TCP_CONGESTION, big, &n) == 0 && n == 2 && untouched(2, 100));
    bind(s, (void *) &a, sizeof(a));
    listen(s, 4);
    n = -1;
    check("getsockname into less than nothing", FAILS(EINVAL, SYS_getsockname, s, big, &n));
    n = 1 << 30;
    check("getsockname into 1 GB", CALL(SYS_getsockname, s, big, &n) == 0 && n == sizeof(a));
    memcpy(&a, big, sizeof(a));
    memset(big, 0x55, 100);
    n = 1;
    check("getsockname into one byte", CALL(SYS_getsockname, s, big, &n) == 0 && n == sizeof(a) && untouched(1, 100));
    int c = socket(AF_INET, SOCK_STREAM, 0);
    connect(c, (void *) &a, sizeof(a));
    n = 1 << 30;
    int p = (int) CALL(SYS_accept, s, big, &n);
    check("accept with an address of 1 GB", p >= 0 && n == sizeof(a));
    n = 1 << 30;
    check("getpeername into 1 GB", CALL(SYS_getpeername, c, big, &n) == 0 && n == sizeof(a));
    n = -1;
    check("getpeername into less than nothing", FAILS(EINVAL, SYS_getpeername, c, big, &n));
    write(p, "abc", 3);
    memset(big, 0x55, sizeof(big));
    struct sockaddr_storage from;
    n = sizeof(from);
    check("recvfrom of three bytes into 1 MB", recvfrom(c, big, sizeof(big), 0, (void *) &from, &n) == 3 && memcmp(big, "abc", 3) == 0);
    check("nothing behind them, and no address", untouched(3, sizeof(big)) && n == 0);
    close(p), close(c), close(s);

    int u[2];
    socketpair(AF_UNIX, SOCK_DGRAM, 0, u);
    CALL(SYS_sendto, u[0], big + sizeof(big) - 8, 0xffffffffu, MSG_DONTWAIT, NULL, 0);
    check("sendto of 4 GB less one", r == -1);
    CALL(SYS_sendto, u[0], big, 20 << 20, MSG_DONTWAIT, NULL, 0);
    check("a message of 20 MB is not sent, nor a part of it", r == -1 && errno == EMSGSIZE && recv(u[1], big, 16, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    struct iovec v = {"x", 1};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1 << 20};
    check("sendmsg of too many pieces", FAILS(EMSGSIZE, SYS_sendmsg, u[0], &m, MSG_DONTWAIT) && FAILS(EMSGSIZE, SYS_recvmsg, u[1], &m, MSG_DONTWAIT));
    v.iov_len = 1ul << 63;
    m.msg_iovlen = 1;
    check("sendmsg of a piece below zero", FAILS(EINVAL, SYS_sendmsg, u[0], &m, MSG_DONTWAIT));
    v = (struct iovec) {big, 16};
    m.msg_name = &from;
    m.msg_namelen = -1;
    check("recvmsg with a name below zero", FAILS(EINVAL, SYS_recvmsg, u[1], &m, MSG_DONTWAIT));

    // a descriptor in a message that is looked at first
    union { struct cmsghdr c; char room[CMSG_SPACE(sizeof(int))]; } control = {.c = {.cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS}};
    memcpy(CMSG_DATA(&control.c), &u[0], sizeof(int));
    v = (struct iovec) {"y", 1};
    m = (struct msghdr) {.msg_iov = &v, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    int sent = sendmsg(u[0], &m, 0) == 1;
    char got;
    check("a message with a descriptor, looked at", sent && recv(u[1], &got, 1, MSG_PEEK) == 1 && got == 'y');
    v.iov_base = &got;
    memset(&control, 0, sizeof(control));
    int took = recvmsg(u[1], &m, 0) == 1, h = -1;
    memcpy(&h, CMSG_DATA(&control.c), sizeof(int));
    check("and received", took && m.msg_controllen > 0 && h > 2 && fcntl(h, F_GETFD) == 0);
    close(h), close(u[0]), close(u[1]);
}

int main(void) {
    alarm(60);
    unix_names();
    sockets();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
