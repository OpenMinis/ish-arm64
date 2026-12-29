// The policy of fs/netpolicy.h beyond "this destination or not": for whom (control
// group, user, SO_MARK), what comes in, and what goes elsewhere. With
// ISH_NETPOLICY_RULES=tests/regress/regress_firewall.rules. Has to be root.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int (*test)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        alarm(15);
        _exit(test());
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("%-60s %s\n", what, st == 1 << 8 ? "ok" : "FAIL");
    if (st == 1 << 8) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)

typedef struct sockaddr_in in4;
typedef struct sockaddr_in6 in6;
static in4 at(const char *addr, int port) {
    in4 a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, addr, &a.sin_addr);
    return a;
}
static in6 at6(const char *addr, int port) {
    in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    inet_pton(AF_INET6, addr, &a.sin6_addr);
    return a;
}
static int new(int family, int type, int port) {   // bound to it on the loopback, if it is one
    int s = socket(family, type, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    in4 a = at("127.0.0.1", port);
    in6 b = at6("::1", port);
    if (port != 0 && bind(s, family == AF_INET ? (void *) &a : (void *) &b, family == AF_INET ? sizeof(a) : sizeof(b)) != 0)
        return perror("bind"), -1;
    return s;
}
static int listener(int family, int port) {
    int s = new(family, SOCK_STREAM, port);
    return listen(s, 8) == 0 ? s : -1;
}
static int go(int s, in4 a) { return connect(s, (void *) &a, sizeof(a)); }
static int tcp(int port) {
    int s = new(AF_INET, SOCK_STREAM, 0), r = go(s, at("127.0.0.1", port)), e = errno;
    close(s);
    errno = e;
    return r;
}
static int put(const char *path, const char *text) {
    int f = open(path, O_WRONLY), n = write(f, text, strlen(text));
    close(f);
    return n == (int) strlen(text);
}
static int is(const void *addr, const char *want, int port) {
    const in4 *a = addr;
    const in6 *b = addr;
    char text[64];
    inet_ntop(a->sin_family, a->sin_family == AF_INET ? (void *) &a->sin_addr : (void *) &b->sin6_addr, text, sizeof(text));
    int ok = strcmp(text, want) == 0 && ntohs(a->sin_port) == port;
    if (!ok)
        printf("  it is %s port %d\n", text, ntohs(a->sin_port));
    return ok;
}

static int for_whom(void) {
    int st, mark = 5, zero = 0, s;
    socklen_t len = sizeof(mark);
    SURE(listener(AF_INET, 18101) >= 0 && listener(AF_INET, 18102) >= 0 && listener(AF_INET, 18103) >= 0 && listener(AF_INET, 18104) >= 0);
    mount("cgroup2", "/sys/fs/cgroup", "cgroup2", 0, NULL);
    mkdir("/sys/fs/cgroup/fw", 0755), mkdir("/sys/fs/cgroup/fw/in", 0755), mkdir("/sys/fs/cgroup/fw/in/deep", 0755), mkdir("/sys/fs/cgroup/fw/inner", 0755);
    SURE(tcp(18101) == 0 && tcp(18102) == 0 && tcp(18103) == 0);
    if (fork() == 0) {
        SURE(put("/sys/fs/cgroup/fw/in/cgroup.procs", "0") && FAILS(EPERM, tcp(18101)) && tcp(18102) == 0);
        SURE(put("/sys/fs/cgroup/fw/in/deep/cgroup.procs", "0") && FAILS(EPERM, tcp(18101)));
        SURE(put("/sys/fs/cgroup/fw/inner/cgroup.procs", "0") && tcp(18101) == 0);
        _exit(1);
    }
    SURE(wait(&st) > 0 && st == 1 << 8);
    s = new(AF_INET, SOCK_STREAM, 0);
    SURE(setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) == 0 && getsockopt(s, SOL_SOCKET, SO_MARK, &zero, &len) == 0 && zero == 5 && FAILS(EPERM, go(s, at("127.0.0.1", 18103))) && go(s, at("127.0.0.1", 18102)) == 0);
    s = new(AF_INET, SOCK_STREAM, 0);
    mark = 16 | 7;
    SURE(setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) == 0 && FAILS(EPERM, go(s, at("127.0.0.1", 18104))));
    mark = 48;
    SURE(setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) == 0 && go(s, at("127.0.0.1", 18104)) == 0);
    s = new(AF_INET, SOCK_STREAM, 0);
    SURE(setresuid(1000, 1000, 1000) == 0 && FAILS(EPERM, tcp(18102)) && tcp(18101) == 0 && FAILS(EPERM, setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark))));
    return 1;
}
static int tcp_elsewhere(void) {
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    char b;
    int l = listener(AF_INET, 18111), l6 = listener(AF_INET6, 18114), c = new(AF_INET, SOCK_STREAM, 0);
    SURE(l >= 0 && go(c, at("127.0.0.1", 18110)) == 0 && getpeername(c, (void *) &peer, &len) == 0 && is(&peer, "127.0.0.1", 18110));
    int s = accept(l, NULL, NULL);
    SURE(s >= 0 && write(s, "x", 1) == 1 && read(c, &b, 1) == 1 && b == 'x');
    in6 to = at6("::1", 18113);
    c = new(AF_INET6, SOCK_STREAM, 0);
    len = sizeof(peer);
    SURE(l6 >= 0 && connect(c, (void *) &to, sizeof(to)) == 0 && getpeername(c, (void *) &peer, &len) == 0 && is(&peer, "::1", 18113) && accept(l6, NULL, NULL) >= 0);
    // IPv4 by an IPv6 socket
    to = at6("::ffff:127.0.0.1", 18110);
    c = new(AF_INET6, SOCK_STREAM, 0);
    len = sizeof(peer);
    SURE(connect(c, (void *) &to, sizeof(to)) == 0 && getpeername(c, (void *) &peer, &len) == 0 && is(&peer, "::ffff:127.0.0.1", 18110) && accept(l, NULL, NULL) >= 0);
    return 1;
}
static int udp_elsewhere(void) {
    struct sockaddr_storage from, asker;
    socklen_t len = sizeof(asker);
    char buf[32];
    int server = new(AF_INET, SOCK_DGRAM, 18112), c = new(AF_INET, SOCK_DGRAM, 0);
    in4 dns = at("10.99.0.53", 53), other = at("10.99.0.54", 18112);
    SURE(sendto(c, "ask", 3, 0, (void *) &dns, sizeof(dns)) == 3 && recvfrom(server, buf, 32, 0, (void *) &asker, &len) == 3 && sendto(server, "answer", 6, 0, (void *) &asker, len) == 6);
    len = sizeof(from);
    SURE(recvfrom(c, buf, 32, 0, (void *) &from, &len) == 6 && len == sizeof(in4) && is(&from, "10.99.0.53", 53));
    // recvmsg, and another one of the same socket
    struct iovec iov = {buf, 32};
    struct msghdr msg = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1};
    len = sizeof(asker);
    SURE(sendto(c, "ask", 3, 0, (void *) &other, sizeof(other)) == 3 && recvfrom(server, buf, 32, 0, (void *) &asker, &len) == 3 && sendto(server, "answer", 6, 0, (void *) &asker, len) == 6);
    SURE(recvmsg(c, &msg, 0) == 6 && msg.msg_namelen == sizeof(in4) && is(&from, "10.99.0.54", 18112));
    // connected
    c = new(AF_INET, SOCK_DGRAM, 0);
    len = sizeof(from);
    SURE(go(c, dns) == 0 && getpeername(c, (void *) &from, &len) == 0 && is(&from, "10.99.0.53", 53) && send(c, "ask", 3, 0) == 3);
    len = sizeof(asker);
    SURE(recvfrom(server, buf, 32, 0, (void *) &asker, &len) == 3 && sendto(server, "answer", 6, 0, (void *) &asker, len) == 6 && read(c, buf, 32) == 6);
    return 1;
}
static int comes_in(void) {
    char b[8];
    int l = listener(AF_INET, 18130), bad = new(AF_INET, SOCK_STREAM, 18120), bad2 = new(AF_INET, SOCK_STREAM, 18122), good = new(AF_INET, SOCK_STREAM, 0);
    fcntl(l, F_SETFL, O_NONBLOCK);
    SURE(go(bad, at("127.0.0.1", 18130)) == 0 && go(bad2, at("127.0.0.1", 18130)) == 0);
    struct pollfd p = {.fd = l, .events = POLLIN};
    poll(&p, 1, 1000);
    SURE(FAILS(EAGAIN, accept(l, NULL, NULL)) && read(bad, b, 1) <= 0);
    SURE(go(good, at("127.0.0.1", 18130)) == 0 && poll(&p, 1, 1000) == 1 && accept(l, NULL, NULL) >= 0);

    int server = new(AF_INET, SOCK_DGRAM, 18131), from_bad = new(AF_INET, SOCK_DGRAM, 18121), from_bad2 = new(AF_INET, SOCK_DGRAM, 18122), from_good = new(AF_INET, SOCK_DGRAM, 18120);
    in4 to = at("127.0.0.1", 18131);
    SURE(sendto(from_bad, "bad", 3, 0, (void *) &to, sizeof(to)) == 3 && sendto(from_bad2, "bad", 3, 0, (void *) &to, sizeof(to)) == 3 && sendto(from_good, "good", 4, 0, (void *) &to, sizeof(to)) == 4);
    SURE(recv(server, b, 8, MSG_PEEK) == 4 && recv(server, b, 8, 0) == 4 && memcmp(b, "good", 4) == 0 && FAILS(EAGAIN, recv(server, b, 8, MSG_DONTWAIT)));
    SURE(sendto(from_bad, "bad", 3, 0, (void *) &to, sizeof(to)) == 3 && FAILS(EAGAIN, (usleep(50000), read((fcntl(server, F_SETFL, O_NONBLOCK), server), b, 8))));
    // whom it has asked itself may answer: a port that it did not choose
    int c = new(AF_INET, SOCK_DGRAM, 0);
    to = at("127.0.0.1", 18121);
    struct sockaddr_storage asker;
    socklen_t len = sizeof(asker);
    SURE(sendto(c, "ask", 3, 0, (void *) &to, sizeof(to)) == 3 && recvfrom(from_bad, b, 8, 0, (void *) &asker, &len) == 3 && sendto(from_bad, "yes", 3, 0, (void *) &asker, len) == 3 && recv(c, b, 8, 0) == 3);
    return 1;
}
static int in_a_namespace(void) {
    SURE(unshare(CLONE_NEWNET) == 0);
    struct ifreq lo = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    SURE(ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &lo) == 0);
    return tcp_elsewhere() && udp_elsewhere() && comes_in();
}

int main(void) {
    int s = new(AF_INET, SOCK_STREAM, 0);
    if (!FAILS(EPERM, (setsockopt(s, SOL_SOCKET, SO_MARK, &(int) {5}, 4), go(s, at("127.0.0.1", 18103)))))
        return puts("not with ISH_NETPOLICY_RULES=tests/regress/regress_firewall.rules"), 1;
    close(s);
    check("by control group, user and mark", for_whom);
    check("connections that go elsewhere", tcp_elsewhere);
    check("datagrams that go elsewhere", udp_elsewhere);
    check("who may connect and send here", comes_in);
    check("in a network namespace", in_a_namespace);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
