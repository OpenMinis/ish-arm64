// Regression test: setsockopt(IP_RECVERR) / (IPV6_RECVERR) succeed on a datagram
// socket. ish answered ENOPROTOOPT (no such option on Darwin), and glibc's
// resolver, which sets IP_RECVERR on every UDP socket it opens and gives the
// server up when that fails, could not resolve anything over UDP on an Ubuntu
// rootfs (Geekbench 7's result upload; `options use-vc` was the workaround).
// musl's resolver does not set it, so Alpine never showed it.
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
int main(void) {
    int fail = 0, one = 1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    if (setsockopt(fd, IPPROTO_IP, IP_RECVERR, &one, sizeof one) != 0) { printf("FAIL IP_RECVERR: %s\n", strerror(errno)); fail = 1; }
    close(fd);
    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd >= 0) {
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_RECVERR, &one, sizeof one) != 0) { printf("FAIL IPV6_RECVERR: %s\n", strerror(errno)); fail = 1; }
        close(fd);
    }
    puts(fail ? "FAIL" : "PASS");
    return fail;
}
