// UDP multicast as an mDNS responder uses it, over the loopback so nothing
// leaves the machine.
//
// Linux and Darwin number the multicast options differently and Darwin reads
// some of their arguments differently, and iSH used to map none of
// IP_PKTINFO, IP_ADD_MEMBERSHIP, IP_DROP_MEMBERSHIP, IP_MULTICAST_IF,
// IPV6_ADD_MEMBERSHIP or IPV6_RECVPKTINFO: each was ENOPROTOOPT, so no
// program in the guest could join a group (Rust's mdns-sd, Python's socket).
// Two datagram sockets that set SO_REUSEADDR could not share a port either,
// which Linux allows and an mDNS responder relies on to bind 5353 next to
// the system's. SO_BINDTODEVICE was accepted and ignored, whatever the name.
//
// Every line printed is what arm64 Linux prints as root, except that Linux
// skips the IPv6 datagram: its loopback has no IPv6 multicast route.
//   aarch64-linux-musl-gcc -static -O1 -o mcast regress_multicast.c
//
// `regress_multicast policy` instead checks a destination policy
// (fs/netpolicy.h) loaded with tests/regress/regress_netpolicy.rules
// (ISH_NETPOLICY_RULES): every way to reach a multicast group - joining
// one, sending or connecting to one, binding to one, IPv4-mapped IPv6
// included - fails with EPERM, as do UDP port 5353, the LocalDevVPN range,
// lockdownd and RSD, while the multicast socket options (the JDK sets
// IPV6_MULTICAST_HOPS on every IPv6 datagram socket), plain loopback
// datagrams and the loopback services the app allows still work. The
// loopback scan limit lets 64 new ports through, refuses the 65th and
// keeps the ports already reached. Linux has no such policy: this mode is
// for iSH only.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <unistd.h>

static int failed;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failed = 1;
}

static void check_call(int res, const char *what) {
    if (res < 0) {
        printf("FAIL %s: %s\n", what, strerror(errno));
        failed = 1;
    } else {
        printf("PASS %s\n", what);
    }
}

// Receive one datagram and the IP_PKTINFO / IPV6_PKTINFO that came with it.
static int recv_pktinfo(int fd, int level, int type, void *info, size_t info_len, size_t control_len, int *flags) {
    char buf[64], control[256] __attribute__((aligned(8)));
    struct iovec iov = {buf, sizeof(buf)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = control_len};
    struct pollfd pfd = {fd, POLLIN, 0};
    if (poll(&pfd, 1, 2000) != 1)
        return -1;
    int n = recvmsg(fd, &msg, 0);
    if (n < 0)
        return -1;
    *flags = msg.msg_flags;
    int found = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == level && c->cmsg_type == type && c->cmsg_len == CMSG_LEN(info_len)) {
            memcpy(info, CMSG_DATA(c), info_len);
            found = 1;
        }
    }
    return n == 5 && memcmp(buf, "hello", 5) == 0 && found;
}

static void ipv4(unsigned lo) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
    socklen_t len = sizeof(addr);
    int one = 1;

    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    int rx2 = socket(AF_INET, SOCK_DGRAM, 0);
    check_call(setsockopt(rx, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)), "SO_REUSEADDR");
    check_call(setsockopt(rx2, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)), "SO_REUSEADDR on a second socket");
    check_call(bind(rx, (void *) &addr, sizeof(addr)), "bind");
    getsockname(rx, (void *) &addr, &len);
    check_call(bind(rx2, (void *) &addr, sizeof(addr)), "a second datagram socket binds the same port");
    close(rx2);
    check_call(setsockopt(rx, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one)), "IP_PKTINFO");

    struct in_addr group, loopback = {htonl(INADDR_LOOPBACK)};
    inet_pton(AF_INET, "239.255.42.99", &group);
    struct ip_mreqn mreqn = {.imr_multiaddr = group, .imr_ifindex = lo};
    check_call(setsockopt(rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreqn, sizeof(mreqn)), "IP_ADD_MEMBERSHIP with an interface index");
    struct ip_mreq mreq = {.imr_multiaddr = group, .imr_interface = loopback};
    check_call(setsockopt(rx, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)), "IP_DROP_MEMBERSHIP with an interface address");
    check_call(setsockopt(rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)), "IP_ADD_MEMBERSHIP with an interface address");
    int res = setsockopt(rx, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    check(res < 0 && errno == EADDRINUSE, "joining twice is EADDRINUSE");

    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    check_call(setsockopt(tx, IPPROTO_IP, IP_MULTICAST_IF, &loopback, sizeof(loopback)), "IP_MULTICAST_IF with an address");
    struct ip_mreqn ifreq = {.imr_ifindex = lo};
    check_call(setsockopt(tx, IPPROTO_IP, IP_MULTICAST_IF, &ifreq, sizeof(ifreq)), "IP_MULTICAST_IF with an interface index");
    int ttl = 1, loop = 1, value = 0;
    socklen_t value_len = sizeof(value);
    check_call(setsockopt(tx, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)), "IP_MULTICAST_TTL");
    check_call(setsockopt(tx, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)), "IP_MULTICAST_LOOP");
    getsockopt(tx, IPPROTO_IP, IP_MULTICAST_TTL, &value, &value_len);
    check(value == 1 && value_len == sizeof(int), "IP_MULTICAST_TTL reads back as an int");

    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = addr.sin_port, .sin_addr = group};
    check_call(sendto(tx, "hello", 5, 0, (void *) &to, sizeof(to)), "send to the group");
    struct in_pktinfo info = {};
    int flags;
    check(recv_pktinfo(rx, IPPROTO_IP, IP_PKTINFO, &info, sizeof(info), 256, &flags) == 1,
            "the group's datagram arrives with IP_PKTINFO");
    check(info.ipi_ifindex == (int) lo && info.ipi_addr.s_addr == group.s_addr,
            "IP_PKTINFO names the loopback and the group");

    sendto(tx, "hello", 5, 0, (void *) &to, sizeof(to));
    res = recv_pktinfo(rx, IPPROTO_IP, IP_PKTINFO, &info, sizeof(info), 8, &flags);
    check(res == 0 && (flags & MSG_CTRUNC), "a control buffer too small for it is MSG_CTRUNC");
    close(tx);
    close(rx);
}

static void ipv6(unsigned lo) {
    struct sockaddr_in6 addr = {.sin6_family = AF_INET6, .sin6_addr = in6addr_any};
    socklen_t len = sizeof(addr);
    int one = 1;

    int rx = socket(AF_INET6, SOCK_DGRAM, 0);
    check_call(setsockopt(rx, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one)), "IPV6_RECVPKTINFO");
    check_call(bind(rx, (void *) &addr, sizeof(addr)), "bind");
    getsockname(rx, (void *) &addr, &len);
    struct ipv6_mreq mreq = {.ipv6mr_interface = lo};
    inet_pton(AF_INET6, "ff12::4242", &mreq.ipv6mr_multiaddr);
    check_call(setsockopt(rx, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, &mreq, sizeof(mreq)), "IPV6_ADD_MEMBERSHIP");

    int tx = socket(AF_INET6, SOCK_DGRAM, 0);
    int loop = 1, hops = 1;
    check_call(setsockopt(tx, IPPROTO_IPV6, IPV6_MULTICAST_IF, &lo, sizeof(lo)), "IPV6_MULTICAST_IF");
    check_call(setsockopt(tx, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop)), "IPV6_MULTICAST_LOOP");
    check_call(setsockopt(tx, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops)), "IPV6_MULTICAST_HOPS");
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_port = addr.sin6_port,
            .sin6_addr = mreq.ipv6mr_multiaddr, .sin6_scope_id = lo};
    // Linux has no IPv6 multicast route on its loopback; Darwin does.
    if (sendto(tx, "hello", 5, 0, (void *) &to, sizeof(to)) < 0 && errno == ENETUNREACH) {
        printf("SKIP no IPv6 multicast over the loopback here\n");
    } else {
        struct in6_pktinfo info = {};
        int flags;
        check(recv_pktinfo(rx, IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof(info), 256, &flags) == 1,
                "the group's datagram arrives with IPV6_PKTINFO");
        check(info.ipi6_ifindex == lo && memcmp(&info.ipi6_addr, &mreq.ipv6mr_multiaddr, 16) == 0,
                "IPV6_PKTINFO names the loopback and the group");
    }
    check_call(setsockopt(rx, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, &mreq, sizeof(mreq)), "IPV6_DROP_MEMBERSHIP");
    close(tx);
    close(rx);
}

static void bind_to_device(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    check_call(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3), "SO_BINDTODEVICE lo");
    int res = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "nosuchif9", 10);
    check(res < 0 && errno == ENODEV, "SO_BINDTODEVICE to a missing interface is ENODEV");
    check_call(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "", 0), "SO_BINDTODEVICE with no name unbinds");
    close(fd);
}

static void expect_eperm(int res, const char *what) {
    if (res < 0 && errno == EPERM) {
        printf("PASS %s is EPERM\n", what);
    } else {
        printf("FAIL %s: expected EPERM, got %d (%s)\n", what, res, res < 0 ? strerror(errno) : "no error");
        failed = 1;
    }
}

static void expect_not_eperm(int res, const char *what) {
    if (res < 0 && errno == EPERM) {
        printf("FAIL %s: refused with EPERM\n", what);
        failed = 1;
    } else {
        printf("PASS %s is not refused\n", what);
    }
}

static struct sockaddr_in in4(const char *text, int port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, text, &a.sin_addr);
    return a;
}

static struct sockaddr_in6 in6(const char *text, int port, unsigned scope) {
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(port), .sin6_scope_id = scope};
    inet_pton(AF_INET6, text, &a.sin6_addr);
    return a;
}

static int tcp_connect4(const char *text, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = in4(text, port);
    int res = connect(fd, (void *) &a, sizeof(a));
    int saved = errno;
    close(fd);
    errno = saved;
    return res;
}

static void policy_ipv4(unsigned lo) {
    int one = 1, ttl = 1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    check_call(setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)), "IP_MULTICAST_TTL still sets");
    check_call(setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &one, sizeof(one)), "IP_MULTICAST_LOOP still sets");
    struct in_addr loopback = {htonl(INADDR_LOOPBACK)};
    check_call(setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &loopback, sizeof(loopback)), "IP_MULTICAST_IF still sets");

    struct ip_mreq mreq = {.imr_interface = loopback};
    inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
    expect_eperm(setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)), "joining 224.0.0.251 (ip_mreq)");
    struct ip_mreqn mreqn = {.imr_ifindex = lo};
    inet_pton(AF_INET, "239.255.42.99", &mreqn.imr_multiaddr);
    expect_eperm(setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreqn, sizeof(mreqn)), "joining 239.255.42.99 (ip_mreqn)");
    expect_not_eperm(setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)), "leaving a group");

    struct sockaddr_in mdns = in4("224.0.0.251", 5353), group = in4("239.255.42.99", 4242);
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &mdns, sizeof(mdns)), "sendto 224.0.0.251:5353");
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &group, sizeof(group)), "sendto 239.255.42.99:4242");
    struct iovec iov = {"hello", 5};
    struct msghdr msg = {.msg_name = &group, .msg_namelen = sizeof(group), .msg_iov = &iov, .msg_iovlen = 1};
    expect_eperm(sendmsg(fd, &msg, 0), "sendmsg to a group");
    struct mmsghdr mm = {.msg_hdr = msg};
    expect_eperm(sendmmsg(fd, &mm, 1, 0), "sendmmsg to a group");
    expect_eperm(connect(fd, (void *) &group, sizeof(group)), "connecting a datagram socket to a group");
    struct sockaddr_in bcast = in4("255.255.255.255", 67);
    check_call(setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)), "SO_BROADCAST still sets");
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &bcast, sizeof(bcast)), "sendto 255.255.255.255");
    close(fd);

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at_group = in4("224.0.0.251", 0);
    expect_eperm(bind(fd, (void *) &at_group, sizeof(at_group)), "binding to a group address");
    check_call(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)), "SO_REUSEADDR still sets");
    struct sockaddr_in any5353 = in4("0.0.0.0", 5353);
    expect_eperm(bind(fd, (void *) &any5353, sizeof(any5353)), "binding UDP 0.0.0.0:5353");
    struct sockaddr_in unicast5353 = in4("127.0.0.1", 5353);
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &unicast5353, sizeof(unicast5353)), "unicast sendto 127.0.0.1:5353");

    // Plain loopback datagrams still go both ways.
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in local = in4("127.0.0.1", 0);
    socklen_t len = sizeof(local);
    check_call(bind(rx, (void *) &local, sizeof(local)), "binding a loopback port");
    getsockname(rx, (void *) &local, &len);
    check_call(sendto(fd, "hello", 5, 0, (void *) &local, sizeof(local)), "sendto a loopback port");
    struct pollfd pfd = {rx, POLLIN, 0};
    char buf[8];
    check(poll(&pfd, 1, 2000) == 1 && recv(rx, buf, sizeof(buf), 0) == 5, "the loopback datagram arrives");
    close(rx);
    close(fd);

    // TCP: the LocalDevVPN range on any port, device services anywhere.
    expect_eperm(tcp_connect4("10.7.0.1", 62078), "connect 10.7.0.1:62078");
    expect_eperm(tcp_connect4("10.7.0.1", 49999), "connect 10.7.0.1 on a dynamic port");
    expect_eperm(tcp_connect4("10.7.0.200", 1), "connect anywhere in 10.7.0.0/24");
    expect_eperm(tcp_connect4("127.0.0.1", 62078), "connect lockdownd on the loopback");
    expect_eperm(tcp_connect4("127.0.0.1", 58783), "connect RSD on the loopback");
    expect_not_eperm(tcp_connect4("127.0.0.1", 8200), "connect 127.0.0.1:8200 (iCTRL)");
    expect_not_eperm(tcp_connect4("127.0.0.1", 8321), "connect 127.0.0.1:8321 (debug server)");
}

static void policy_ipv6(unsigned lo) {
    int hops = 1, loop = 1;
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    check_call(setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops)), "IPV6_MULTICAST_HOPS still sets (the JDK needs it)");
    check_call(setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop)), "IPV6_MULTICAST_LOOP still sets");
    check_call(setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &lo, sizeof(lo)), "IPV6_MULTICAST_IF still sets");
    struct ipv6_mreq mreq = {.ipv6mr_interface = lo};
    inet_pton(AF_INET6, "ff02::fb", &mreq.ipv6mr_multiaddr);
    expect_eperm(setsockopt(fd, IPPROTO_IPV6, IPV6_ADD_MEMBERSHIP, &mreq, sizeof(mreq)), "joining ff02::fb");
    struct sockaddr_in6 mdns = in6("ff02::fb", 5353, lo), mapped = in6("::ffff:224.0.0.251", 5353, 0);
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &mdns, sizeof(mdns)), "sendto [ff02::fb]:5353");
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &mapped, sizeof(mapped)), "sendto [::ffff:224.0.0.251]:5353 (IPv4-mapped)");
    struct sockaddr_in6 any5353 = in6("::", 5353, 0);
    expect_eperm(bind(fd, (void *) &any5353, sizeof(any5353)), "binding UDP [::]:5353");
    close(fd);

    fd = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 ula = in6("fd12:3456:789a::1", 443, 0);
    expect_eperm(connect(fd, (void *) &ula, sizeof(ula)), "connect a ULA tunnel address");
    close(fd);
    fd = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 mapped_vpn = in6("::ffff:10.7.0.1", 49999, 0);
    expect_eperm(connect(fd, (void *) &mapped_vpn, sizeof(mapped_vpn)), "connect [::ffff:10.7.0.1]:49999 (IPv4-mapped, a port no IPv6 rule names)");
    close(fd);
    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 mapped_group = in6("::ffff:239.255.42.99", 4242, 0);
    expect_eperm(sendto(fd, "hello", 5, 0, (void *) &mapped_group, sizeof(mapped_group)), "sendto [::ffff:239.255.42.99]:4242 (IPv4-mapped)");
    close(fd);
}

// 64 new loopback ports within the window go through (refused by nobody
// listening), the 65th is EPERM, a port already reached still goes through.
static void policy_scan(void) {
    int base = 40000, refused = 0, other = 0;
    for (int i = 0; i < 64; i++) {
        int res = tcp_connect4("127.0.0.1", base + i);
        if (res < 0 && errno == ECONNREFUSED)
            refused++;
        else if (res < 0 && errno == EPERM)
            other++;
    }
    check(refused == 64 && other == 0, "64 new loopback ports within the window are not refused by the policy");
    expect_eperm(tcp_connect4("127.0.0.1", base + 64), "the 65th new loopback port");
    expect_not_eperm(tcp_connect4("127.0.0.1", base + 3), "a loopback port already reached in the window");
    expect_not_eperm(tcp_connect4("127.0.0.1", 8200), "the allowed iCTRL port during the block");
}

int main(int argc, char **argv) {
    unsigned lo = if_nametoindex("lo");
    check(lo != 0, "the loopback has an index");
    if (argc > 1 && strcmp(argv[1], "policy") == 0) {
        policy_ipv4(lo);
        policy_ipv6(lo);
        policy_scan();
        return failed;
    }
    ipv4(lo);
    ipv6(lo);
    bind_to_device();
    return failed;
}
