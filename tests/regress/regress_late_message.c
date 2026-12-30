// recvmsg() that has to wait gets what comes with the message all the same: a
// file over a Unix socket, the address and IP_PKTINFO of a datagram. A host
// layer that cleared the header when there was nothing yet left no room for it.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, long got, long want) {
    if (got == want) { passed++; return; }
    failed++;
    printf("FAIL: %s: %ld, not %ld\n", what, got, want);
}

static int to, file;
static struct sockaddr_in place;
static void *send_file(void *unused) {
    char byte = 'x', room[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8))) = {0};
    struct iovec iov = {&byte, 1};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET, c->cmsg_type = SCM_RIGHTS, c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &file, sizeof(int));
    usleep(100000);
    sendmsg(to, &m, 0);
    return NULL;
}
static void *send_datagram(void *unused) {
    usleep(100000);
    sendto(to, "x", 1, 0, (struct sockaddr *) &place, sizeof(place));
    return NULL;
}

static void late_file(int type, const char *name) {
    int pair[2], ends[2], got = -1;
    socketpair(AF_UNIX, type, 0, pair);
    pipe(ends);
    to = pair[0], file = ends[1];
    pthread_t thread;
    pthread_create(&thread, NULL, send_file, NULL);
    char byte = 0, room[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8)));
    struct iovec iov = {&byte, 1};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
    check(name, recvmsg(pair[1], &m, 0), 1);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    check("a file came with it", c != NULL && c->cmsg_type == SCM_RIGHTS, 1);
    if (c != NULL) memcpy(&got, CMSG_DATA(c), sizeof(int));
    pthread_join(thread, NULL);
    check("nothing was cut", m.msg_flags, 0);
    byte = 0;
    check("it is the pipe", got >= 0 && write(got, "q", 1) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'q', 1);
    close(pair[0]), close(pair[1]), close(ends[0]), close(ends[1]), close(got);
}

int main(void) {
    late_file(SOCK_STREAM, "a byte on a stream");
    late_file(SOCK_DGRAM, "a message");

    int in = socket(AF_INET, SOCK_DGRAM, 0), on = 1;
    to = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in any = {.sin_family = AF_INET}, from, me;
    any.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(place);
    bind(in, (struct sockaddr *) &any, sizeof(any));
    bind(to, (struct sockaddr *) &any, sizeof(any));
    getsockname(in, (struct sockaddr *) &place, &len);
    len = sizeof(me);
    getsockname(to, (struct sockaddr *) &me, &len);
    check("IP_PKTINFO", setsockopt(in, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on)), 0);
    pthread_t thread;
    pthread_create(&thread, NULL, send_datagram, NULL);
    char byte, room[128] __attribute__((aligned(8)));
    struct iovec iov = {&byte, 1};
    struct msghdr m = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
    check("a datagram", recvmsg(in, &m, 0), 1);
    pthread_join(thread, NULL);
    check("the length of its address", m.msg_namelen, sizeof(from));
    check("its sender", from.sin_port, me.sin_port);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    check("its IP_PKTINFO", c != NULL && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO, 1);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
