// The network by namespace (CLONE_NEWNET): a loopback of its own and nothing
// else, down at first; ports and abstract names that others do not see.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { if (!(what)) { printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)); fflush(stdout); return 0; } } while (0)
static int apart(int (*what)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0)
        _exit(unshare(CLONE_NEWNET) == 0 ? what() : 2);
    int st = 0;
    return waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 1;
}
static struct sockaddr_in v4(const char *ip, int port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static struct sockaddr_in6 v6(const char *ip, int port) {
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    inet_pton(AF_INET6, ip, &a.sin6_addr);
    return a;
}
#define A(x) (struct sockaddr *) &(x), sizeof(x)
static const char *name_of(int s, int (*what)(int, struct sockaddr *, socklen_t *)) {
    static char texts[4][80];
    static int next;
    char *text = texts[next++ % 4], ip[64] = "";
    struct sockaddr_storage a = {0};
    socklen_t n = sizeof(a);
    if (what(s, (void *) &a, &n) != 0)
        return "none";
    int port = ntohs(((struct sockaddr_in *) &a)->sin_port);
    inet_ntop(a.ss_family, a.ss_family == AF_INET ? (void *) &((struct sockaddr_in *) &a)->sin_addr : (void *) &((struct sockaddr_in6 *) &a)->sin6_addr, ip, sizeof(ip));
    sprintf(text, "%s %d", ip, port);
    return text;
}
#define NEAR(s) name_of(s, getsockname)
#define FAR(s) name_of(s, getpeername)
static int up(void) {
    struct ifreq req = {.ifr_name = "lo"};
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    ioctl(s, SIOCGIFFLAGS, &req);
    req.ifr_flags |= IFF_UP;
    int r = ioctl(s, SIOCSIFFLAGS, &req);
    close(s);
    return r == 0;
}

static int nothing_there(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0), t = socket(AF_INET6, SOCK_STREAM, 0), d = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in lo = v4("127.0.0.1", 80), out = v4("192.0.2.1", 80), any = v4("0.0.0.0", 0);
    struct sockaddr_in6 lo6 = v6("::1", 80), out6 = v6("2001:db8::1", 80);
    SURE(s >= 0 && t >= 0 && d >= 0);
    SURE(FAILS(ENETUNREACH, connect(s, A(lo))) && FAILS(ENETUNREACH, connect(s, A(out))) && FAILS(ENETUNREACH, sendto(d, "x", 1, 0, A(out))));
    SURE(connect(t, A(lo6)) == -1 && connect(t, A(out6)) == -1);
    lo = v4("127.0.0.1", 0);
    s = socket(AF_INET, SOCK_STREAM, 0), d = socket(AF_INET, SOCK_DGRAM, 0);
    SURE(bind(s, A(lo)) == 0 && bind(d, A(any)) == 0);
    struct ifaddrs *all, *i;
    int links = 0, addresses = 0;
    SURE(getifaddrs(&all) == 0);
    for (i = all; i; i = i->ifa_next) {
        links += i->ifa_addr && i->ifa_addr->sa_family == AF_PACKET;
        addresses += i->ifa_addr && (i->ifa_addr->sa_family == AF_INET || i->ifa_addr->sa_family == AF_INET6);
        SURE(strcmp(i->ifa_name, "lo") == 0 && !(i->ifa_flags & IFF_UP));
    }
    SURE(links == 1 && addresses == 0);
    char line[256];
    int n = 0;
    FILE *f = fopen("/proc/self/net/dev", "r");
    while (fgets(line, sizeof(line), f))
        n += strchr(line, ':') != NULL;
    SURE(n == 1);
    return 1;
}
static int streams(void) {
    SURE(up());
    struct sockaddr_in lo = v4("127.0.0.1", 8080), out = v4("192.0.2.1", 80);
    int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), x = socket(AF_INET, SOCK_STREAM, 0);
    SURE(FAILS(ECONNREFUSED, connect(x, A(lo))));
    SURE(bind(s, A(lo)) == 0 && listen(s, 4) == 0 && strcmp(NEAR(s), "127.0.0.1 8080") == 0);
    close(x), x = socket(AF_INET, SOCK_STREAM, 0);
    SURE(FAILS(EADDRINUSE, bind(x, A(lo))));
    SURE(connect(c, A(lo)) == 0 && strcmp(FAR(c), "127.0.0.1 8080") == 0);
    struct sockaddr_in from;
    socklen_t n = sizeof(from);
    int a = accept(s, (void *) &from, &n);
    char client[64];
    sprintf(client, "127.0.0.1 %d", ntohs(from.sin_port));
    SURE(a >= 0 && n == sizeof(from) && strcmp(client, NEAR(c)) == 0 && strcmp(client, FAR(a)) == 0 && strcmp(NEAR(a), "127.0.0.1 8080") == 0);
    char got[8] = "";
    SURE(write(c, "there", 5) == 5 && read(a, got, 8) == 5 && write(a, "back", 4) == 4 && read(c, got, 8) == 4 && memcmp(got, "back", 4) == 0);
    x = socket(AF_INET, SOCK_STREAM, 0);
    SURE(FAILS(ENETUNREACH, connect(x, A(out))) && FAILS(EADDRNOTAVAIL, bind(socket(AF_INET, SOCK_STREAM, 0), A(out))));
    // a client that is gone before it is accepted
    c = socket(AF_INET, SOCK_STREAM, 0);
    SURE(connect(c, A(lo)) == 0 && write(c, "bye", 3) == 3);
    close(c);
    SURE((a = accept(s, NULL, NULL)) >= 0 && read(a, got, 8) == 3 && read(a, got, 8) == 0);
    // without waiting
    fcntl(s, F_SETFL, O_NONBLOCK);
    SURE(FAILS(EAGAIN, accept(s, NULL, NULL)));
    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = connect(c, A(lo));
    struct pollfd p = {.fd = c, .events = POLLOUT};
    int e = -1;
    n = sizeof(e);
    SURE((r == 0 || errno == EINPROGRESS) && poll(&p, 1, 2000) == 1 && getsockopt(c, SOL_SOCKET, SO_ERROR, &e, &n) == 0 && e == 0);
    return 1;
}
static int both_kinds(void) {
    SURE(up());
    struct sockaddr_in6 any = v6("::", 9000), lo6 = v6("::1", 9000), only = v6("::", 9001), lo61 = v6("::1", 9001);
    struct sockaddr_in lo = v4("127.0.0.1", 9000), lo1 = v4("127.0.0.1", 9001);
    int s = socket(AF_INET6, SOCK_STREAM, 0), off = 0, on = 1;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    SURE(bind(s, A(any)) == 0 && listen(s, 4) == 0 && strcmp(NEAR(s), ":: 9000") == 0);
    int c = socket(AF_INET, SOCK_STREAM, 0), d = socket(AF_INET6, SOCK_STREAM, 0), a;
    SURE(connect(c, A(lo)) == 0 && (a = accept(s, NULL, NULL)) >= 0 && strncmp(FAR(a), "::ffff:127.0.0.1 ", 17) == 0 && strcmp(NEAR(a), "::ffff:127.0.0.1 9000") == 0);
    SURE(connect(d, A(lo6)) == 0 && (a = accept(s, NULL, NULL)) >= 0 && strncmp(FAR(a), "::1 ", 4) == 0 && strcmp(NEAR(a), "::1 9000") == 0 && strcmp(FAR(d), "::1 9000") == 0);
    s = socket(AF_INET6, SOCK_STREAM, 0);
    SURE(setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on)) == 0 && bind(s, A(only)) == 0 && listen(s, 4) == 0);
    c = socket(AF_INET, SOCK_STREAM, 0), d = socket(AF_INET6, SOCK_STREAM, 0);
    SURE(FAILS(ECONNREFUSED, connect(c, A(lo1))) && connect(d, A(lo61)) == 0);
    int s4 = socket(AF_INET, SOCK_STREAM, 0);
    SURE(bind(s4, A(lo1)) == 0);       // the other kind's is free
    return 1;
}
static int datagrams(void) {
    SURE(up());
    struct sockaddr_in at = v4("127.0.0.1", 53), from;
    socklen_t n = sizeof(from);
    int s = socket(AF_INET, SOCK_DGRAM, 0), c = socket(AF_INET, SOCK_DGRAM, 0), d = socket(AF_INET, SOCK_DGRAM, 0);
    char got[16] = "";
    SURE(bind(s, A(at)) == 0 && sendto(c, "one", 3, 0, A(at)) == 3);
    SURE(recvfrom(s, got, 16, 0, (void *) &from, &n) == 3 && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    char client[64];
    sprintf(client, "%d", ntohs(from.sin_port));
    SURE(strcmp(strchr(NEAR(c), ' ') + 1, client) == 0);
    SURE(sendto(s, "reply", 5, 0, A(from)) == 5 && recvfrom(c, got, 16, 0, (void *) &from, &n) == 5 && ntohs(from.sin_port) == 53);
    SURE(connect(d, A(at)) == 0 && send(d, "two", 3, 0) == 3 && strcmp(FAR(d), "127.0.0.1 53") == 0);
    close(d);       // and what it sent stays
    struct iovec iov = {got, 16};
    struct msghdr msg = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1};
    SURE(recvmsg(s, &msg, MSG_PEEK) == 3 && recvmsg(s, &msg, 0) == 3 && msg.msg_namelen == sizeof(from) && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    return 1;
}
static int up_by_netlink(void) {    // as bwrap does it
    struct { struct nlmsghdr h; struct ifaddrmsg a; struct rtattr r1; struct in_addr i1; struct rtattr r2; struct in_addr i2; } addr = {
        .h = {sizeof(addr), RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, 1}, .a = {AF_INET, 8, IFA_F_PERMANENT, RT_SCOPE_HOST, 1},
        .r1 = {8, IFA_LOCAL}, .i1 = {htonl(INADDR_LOOPBACK)}, .r2 = {8, IFA_ADDRESS}, .i2 = {htonl(INADDR_LOOPBACK)}};
    struct { struct nlmsghdr h; struct ifinfomsg i; } link = {.h = {sizeof(link), RTM_NEWLINK, NLM_F_REQUEST | NLM_F_ACK, 2}, .i = {.ifi_index = 1, .ifi_flags = IFF_UP, .ifi_change = IFF_UP}};
    struct { struct nlmsghdr h; struct nlmsgerr e; char more[1024]; } got;
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    SURE(send(s, &addr, sizeof(addr), 0) == sizeof(addr) && recv(s, &got, sizeof(got), 0) > 0 && got.h.nlmsg_type == NLMSG_ERROR && got.e.error == 0);
    SURE(send(s, &link, sizeof(link), 0) == sizeof(link) && recv(s, &got, sizeof(got), 0) > 0 && got.h.nlmsg_type == NLMSG_ERROR && got.e.error == 0);
    int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in any = v4("0.0.0.0", 0), lo;
    socklen_t n = sizeof(lo);
    SURE(bind(l, A(any)) == 0 && listen(l, 1) == 0 && getsockname(l, (void *) &lo, &n) == 0 && lo.sin_port != 0 && lo.sin_addr.s_addr == 0);
    lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SURE(connect(c, A(lo)) == 0 && accept(l, NULL, NULL) >= 0);
    return 1;
}
static int not_root(void) {
    SURE(up());
    int s = socket(AF_INET, SOCK_DGRAM, 0), low = socket(AF_INET, SOCK_STREAM, 0);
    struct ifreq req = {.ifr_name = "lo"};
    struct sockaddr_in at = v4("127.0.0.1", 80);
    setresuid(65534, 65534, 65534);
    SURE(FAILS(EPERM, ioctl(s, SIOCSIFFLAGS, &req)) && FAILS(EPERM, unshare(CLONE_NEWNET)) && FAILS(EACCES, bind(low, A(at))));
    return 1;
}

int main(void) {
    alarm(60);
    signal(SIGPIPE, SIG_IGN);
    check("nothing but a loopback that is down", apart(nothing_there));
    check("connections", apart(streams));
    check("IPv4 and IPv6", apart(both_kinds));
    check("datagrams", apart(datagrams));
    check("up by netlink", apart(up_by_netlink));
    check("only root", apart(not_root));

    // two of them, and outside: each has the same port and the same abstract name for itself
    int go[2], back[2], ok = 1;
    char byte;
    pipe(go), pipe(back);
    pid_t child[2];
    struct sockaddr_in at = v4("127.0.0.1", 18080);
    struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "\0regress_net_ns"};
    for (int i = 0; i < 2; i++)
        if ((child[i] = fork()) == 0) {
            unshare(CLONE_NEWNET), up();
            int s = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_UNIX, SOCK_STREAM, 0);
            byte = bind(s, A(at)) == 0 && listen(s, 1) == 0 && bind(u, A(name)) == 0 && listen(u, 1) == 0;
            write(back[1], &byte, 1), read(go[0], &byte, 1);
            _exit(0);
        }
    for (int i = 0; i < 2; i++)
        ok &= read(back[0], &byte, 1) == 1 && byte;
    check("the same port and name in two", ok);
    int s = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_UNIX, SOCK_STREAM, 0);
    check("which are not those outside", FAILS(ECONNREFUSED, connect(s, A(at))) && FAILS(ECONNREFUSED, connect(u, A(name))));
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ns/net", child[0]);
    int f = open(path, O_RDONLY), mine = open("/proc/self/ns/net", O_RDONLY), t = socket(AF_INET, SOCK_STREAM, 0);
    ok = setns(f, CLONE_NEWNET) == 0;
    int in = socket(AF_INET, SOCK_STREAM, 0);
    ok &= connect(in, A(at)) == 0 && FAILS(ECONNREFUSED, connect(t, A(at)));      // a socket stays where it was made
    ok &= setns(mine, 0) == 0 && write(in, "x", 1) == 1;
    check("setns(), and a socket stays where it was made", ok);
    write(go[1], "xx", 2);
    waitpid(child[0], NULL, 0), waitpid(child[1], NULL, 0);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
