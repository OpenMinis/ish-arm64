// The port of a netlink socket: replies are for the one that bind() gave it.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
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
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
