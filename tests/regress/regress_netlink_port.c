// The port of a netlink socket: replies are for the one that bind() gave it, and it has one of its own when nobody chose.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <errno.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
// Asks for all links; how many messages were for `port`, -1 if any was not.
static int asks(int s, unsigned port) {
    struct { struct nlmsghdr h; struct ifinfomsg i; } ask = {.h = {sizeof(ask), RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 7, port}};
    char buf[65536];
    int good = 0;
    if (send(s, &ask, sizeof(ask), 0) != sizeof(ask))
        return -1;
    for (;;) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0)
            return -1;
        for (struct nlmsghdr *h = (void *) buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_pid != port || h->nlmsg_seq != 7)
                return -1;
            if (h->nlmsg_type == NLMSG_DONE)
                return good;
            good++;
        }
    }
}
static unsigned port_of(int s) {
    struct sockaddr_nl at = {0};
    socklen_t n = sizeof(at);
    getsockname(s, (void *) &at, &n);
    return at.nl_pid;
}

int main(void) {
    alarm(20);
    struct sockaddr_nl at = {.nl_family = AF_NETLINK, .nl_pid = getpid() + 100000}, any = {.nl_family = AF_NETLINK};
    int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), t = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    check("bind() to a port", bind(s, (void *) &at, sizeof(at)) == 0 && port_of(s) == at.nl_pid);
    check("replies are for it", asks(s, at.nl_pid) > 0);
    check("bind() to any, and what getsockname() says", bind(t, (void *) &any, sizeof(any)) == 0 && asks(t, port_of(t)) > 0);

    // Without bind() to one, it gets one of its own.
    unsigned mine = port_of(t);
    check("bind() to any gives a port", mine != 0);
    int u = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE), v = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    check("none before that", port_of(u) == 0);
    at.nl_pid = mine;
    check("one that is taken: EADDRINUSE", bind(u, (void *) &at, sizeof(at)) == -1 && errno == EADDRINUSE);
    int other = socket(AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT);
    check("of another protocol: it is free", bind(other, (void *) &at, sizeof(at)) == 0 && port_of(other) == mine);
    check("the next that asks for any gets another", bind(u, (void *) &any, sizeof(any)) == 0 && port_of(u) != 0 && port_of(u) != mine);
    check("the first message gives one, too", port_of(v) == 0 && send(v, &(struct nlmsghdr) {.nlmsg_len = 16, .nlmsg_type = NLMSG_NOOP}, 16, 0) == 16 &&
        port_of(v) != 0 && port_of(v) != port_of(u) && asks(v, port_of(v)) > 0);
    at.nl_pid = port_of(u);
    check("bind() again to the same", bind(u, (void *) &at, sizeof(at)) == 0);
    at.nl_pid++;
    check("bind() again to another: EINVAL", bind(u, (void *) &at, sizeof(at)) == -1 && errno == EINVAL);
    check("a name too short: EINVAL", bind(other, (void *) &at, 4) == -1 && errno == EINVAL);
    at.nl_family = AF_INET;
    check("of another family: EINVAL", bind(other, (void *) &at, sizeof(at)) == -1 && errno == EINVAL);
    int w = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    check("connect() gives one", connect(w, (void *) &any, sizeof(any)) == 0 && port_of(w) != 0 && port_of(w) != port_of(v));
    close(t);
    at = (struct sockaddr_nl) {.nl_family = AF_NETLINK, .nl_pid = mine};
    t = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    check("after close() it is free again", bind(t, (void *) &at, sizeof(at)) == 0 && port_of(t) == mine);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
