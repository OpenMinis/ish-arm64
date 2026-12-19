// Regression test: SCM_RIGHTS over Unix sockets on a 64-bit guest
// (OpenMinis/OpenMinis#637). ish's guest struct cmsghdr kept the 32-bit
// layout (4-byte length, 12-byte header), while arm64 musl writes an 8-byte
// length with the level at 8, the type at 12 and the data at 16. sendmsg read
// the level from the length's padding, saw 0, skipped the message and sent
// the data alone without an error, so every fd passed between processes was
// lost (Firefox and Chromium children: "Message needs unreceived
// descriptors"). Each case below is what native Linux does.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); failed = 1; } } while (0)

// sends n fds in one message (or one message per fd with split), and 'x'
static ssize_t send_fds(int sock, const int *fds, int n, int split) {
    char b = 'x';
    struct iovec iov = { &b, 1 };
    union { struct cmsghdr c; char buf[CMSG_SPACE(8 * sizeof(int)) * 8]; } u;
    memset(&u, 0, sizeof u);
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf };
    if (!split) {
        mh.msg_controllen = CMSG_SPACE(n * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(n * sizeof(int));
        memcpy(CMSG_DATA(c), fds, n * sizeof(int));
    } else {
        mh.msg_controllen = n * CMSG_SPACE(sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        for (int i = 0; i < n; i++, c = CMSG_NXTHDR(&mh, c)) {
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &fds[i], sizeof(int));
        }
    }
    return sendmsg(sock, &mh, 0);
}

struct got { ssize_t res; size_t controllen; int flags; int ncmsg; size_t len; int level, type; int fds[16]; int nfds; };

static struct got recv_fds(int sock, size_t controllen, int flags) {
    struct got g = { 0 };
    char b[8];
    struct iovec iov = { b, sizeof b };
    union { struct cmsghdr c; char buf[512]; } u;
    memset(&u, 0, sizeof u);
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = controllen ? u.buf : NULL, .msg_controllen = controllen };
    g.res = recvmsg(sock, &mh, flags);
    g.controllen = mh.msg_controllen;
    g.flags = mh.msg_flags;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c != NULL; c = CMSG_NXTHDR(&mh, c)) {
        g.ncmsg++;
        g.len = c->cmsg_len;
        g.level = c->cmsg_level;
        g.type = c->cmsg_type;
        int n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (int i = 0; i < n && g.nfds < 16; i++)
            memcpy(&g.fds[g.nfds++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
    }
    return g;
}

// a received fd is the same open file: write through it, read the pipe
static int same_pipe(int write_end, int read_end) {
    char c = 'q', r = 0;
    if (write(write_end, &c, 1) != 1)
        return 0;
    return read(read_end, &r, 1) == 1 && r == 'q';
}

static void issue_637(void) {
    int sv[2], p[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pipe(p);
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[1]);
        _exit(send_fds(sv[0], &p[1], 1, 0) == 1 ? 0 : 1);
    }
    close(sv[0]);
    struct got g = recv_fds(sv[1], CMSG_SPACE(sizeof(int)), 0);
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child sendmsg failed");
    CHECK(g.res == 1, "recvmsg %zd", g.res);
    CHECK(g.ncmsg == 1, "%d control messages (the fd was dropped)", g.ncmsg);
    CHECK(g.len == CMSG_LEN(sizeof(int)), "cmsg_len %zu, want %zu", g.len, (size_t) CMSG_LEN(sizeof(int)));
    CHECK(g.level == SOL_SOCKET && g.type == SCM_RIGHTS, "level %d type %d", g.level, g.type);
    CHECK(g.controllen == CMSG_SPACE(sizeof(int)), "msg_controllen %zu, want %zu", g.controllen, (size_t) CMSG_SPACE(sizeof(int)));
    CHECK(g.flags == 0, "msg_flags %#x", g.flags);
    CHECK(g.nfds == 1 && same_pipe(g.fds[0], p[0]), "the received fd is not the pipe");
    close(sv[1]);
    close(p[0]);
    close(p[1]);
    if (g.nfds)
        close(g.fds[0]);
}

static void several(int type, int split) {
    int sv[2], p[3][2], w[3];
    socketpair(AF_UNIX, type, 0, sv);
    for (int i = 0; i < 3; i++) {
        pipe(p[i]);
        w[i] = p[i][1];
    }
    CHECK(send_fds(sv[0], w, 3, split) == 1, "sendmsg errno %d", errno);
    struct got g = recv_fds(sv[1], 256, 0);
    CHECK(g.res == 1, "recvmsg %zd", g.res);
    CHECK(g.ncmsg == 1 && g.nfds == 3, "%d messages, %d fds", g.ncmsg, g.nfds);
    CHECK(g.len == CMSG_LEN(3 * sizeof(int)), "cmsg_len %zu", g.len);
    CHECK(g.controllen == CMSG_SPACE(3 * sizeof(int)), "msg_controllen %zu, want %zu", g.controllen, (size_t) CMSG_SPACE(3 * sizeof(int)));
    for (int i = 0; i < g.nfds && i < 3; i++) {
        CHECK(same_pipe(g.fds[i], p[i][0]), "fd %d is not pipe %d", g.fds[i], i);
        close(g.fds[i]);
    }
    for (int i = 0; i < 3; i++) {
        close(p[i][0]);
        close(p[i][1]);
    }
    close(sv[0]);
    close(sv[1]);
}
static void three_in_one(void) { several(SOCK_STREAM, 0); }
static void three_messages(void) { several(SOCK_STREAM, 1); }
static void datagram(void) { several(SOCK_DGRAM, 0); }

// room for one fd of three (CMSG_LEN, not CMSG_SPACE: on 64-bit the
// padding of CMSG_SPACE(4) holds a second one): MSG_CTRUNC, one fd, the
// others closed, and msg_controllen is the buffer, short of CMSG_SPACE
static void truncated(void) {
    int sv[2], p[3][2], w[3];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    for (int i = 0; i < 3; i++) {
        pipe(p[i]);
        w[i] = p[i][1];
    }
    send_fds(sv[0], w, 3, 0);
    struct got g = recv_fds(sv[1], CMSG_LEN(sizeof(int)), 0);
    CHECK(g.res == 1, "recvmsg %zd", g.res);
    CHECK(g.flags & MSG_CTRUNC, "msg_flags %#x, want MSG_CTRUNC", g.flags);
    CHECK(g.nfds == 1, "%d fds", g.nfds);
    CHECK(g.controllen == CMSG_LEN(sizeof(int)), "msg_controllen %zu, want %zu", g.controllen, (size_t) CMSG_LEN(sizeof(int)));
    if (g.nfds) {
        CHECK(same_pipe(g.fds[0], p[0][0]), "the fd is not the first pipe");
        close(g.fds[0]);
    }
    // the two that did not fit were closed: with ours gone the pipes have no writer
    close(p[1][1]);
    close(p[2][1]);
    fcntl(p[1][0], F_SETFL, O_NONBLOCK);
    fcntl(p[2][0], F_SETFL, O_NONBLOCK);
    char c;
    CHECK(read(p[1][0], &c, 1) == 0 && read(p[2][0], &c, 1) == 0, "a dropped fd is still open");
    for (int i = 0; i < 3; i++)
        close(p[i][0]);
    close(p[0][1]);
    close(sv[0]);
    close(sv[1]);
}

// no control buffer at all: the data, MSG_CTRUNC
static void no_buffer(void) {
    int sv[2], p[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pipe(p);
    send_fds(sv[0], &p[1], 1, 0);
    struct got g = recv_fds(sv[1], 0, 0);
    CHECK(g.res == 1, "recvmsg %zd", g.res);
    CHECK(g.flags & MSG_CTRUNC, "msg_flags %#x, want MSG_CTRUNC", g.flags);
    CHECK(g.controllen == 0, "msg_controllen %zu", g.controllen);
    // and the dropped fds are not handed to the next message
    int p2[2];
    pipe(p2);
    send_fds(sv[0], &p2[1], 1, 0);
    g = recv_fds(sv[1], 64, 0);
    CHECK(g.nfds == 1 && same_pipe(g.fds[0], p2[0]), "the next message got the dropped fds");
    if (g.nfds)
        close(g.fds[0]);
    close(p2[0]);
    close(p2[1]);
    close(p[0]);
    close(p[1]);
    close(sv[0]);
    close(sv[1]);
}

static void cloexec(void) {
    int sv[2], p[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pipe(p);
    send_fds(sv[0], &p[1], 1, 0);
    send_fds(sv[0], &p[1], 1, 0);
    struct got a = recv_fds(sv[1], 64, 0);
    struct got b = recv_fds(sv[1], 64, MSG_CMSG_CLOEXEC);
    CHECK(a.nfds == 1 && b.nfds == 1, "%d and %d fds", a.nfds, b.nfds);
    if (a.nfds == 1 && b.nfds == 1) {
        CHECK(!(fcntl(a.fds[0], F_GETFD) & FD_CLOEXEC), "close-on-exec without MSG_CMSG_CLOEXEC");
        CHECK(fcntl(b.fds[0], F_GETFD) & FD_CLOEXEC, "no close-on-exec with MSG_CMSG_CLOEXEC");
        close(a.fds[0]);
        close(b.fds[0]);
    }
    close(p[0]);
    close(p[1]);
    close(sv[0]);
    close(sv[1]);
}

// a closed fd is EBADF, a length past the buffer EINVAL, and nothing is sent
static void bad_input(void) {
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    int bad = 1000;
    errno = 0;
    CHECK(send_fds(sv[0], &bad, 1, 0) == -1 && errno == EBADF, "closed fd: errno %d, want EBADF", errno);
    char b = 'x';
    struct iovec iov = { &b, 1 };
    union { struct cmsghdr c; char buf[CMSG_SPACE(sizeof(int))]; } u;
    memset(&u, 0, sizeof u);
    u.c.cmsg_level = SOL_SOCKET;
    u.c.cmsg_type = SCM_RIGHTS;
    u.c.cmsg_len = CMSG_SPACE(sizeof(int)) + 64;
    struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf };
    errno = 0;
    CHECK(sendmsg(sv[0], &mh, 0) == -1 && errno == EINVAL, "cmsg_len past the buffer: errno %d, want EINVAL", errno);
    int fl = fcntl(sv[1], F_GETFL);
    fcntl(sv[1], F_SETFL, fl | O_NONBLOCK);
    char r;
    errno = 0;
    CHECK(read(sv[1], &r, 1) == -1 && errno == EAGAIN, "a rejected sendmsg sent its data");
    close(sv[0]);
    close(sv[1]);
}

// a name buffer on a connected stream socket: Linux writes no address and
// says 0 (ish decoded the untouched buffer and failed with EINVAL, so
// Python's socket.recv_fds, which always passes one, never worked)
static void name_buffer(void) {
    int sv[2], p[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pipe(p);
    send_fds(sv[0], &p[1], 1, 0);
    char b[8], name[128];
    struct iovec iov = { b, sizeof b };
    union { struct cmsghdr c; char buf[64]; } u;
    struct msghdr mh = { .msg_name = name, .msg_namelen = sizeof name, .msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = u.buf, .msg_controllen = CMSG_LEN(4 * sizeof(int)) };
    memset(name, 0x5a, sizeof name);
    errno = 0;
    ssize_t n = recvmsg(sv[1], &mh, 0);
    CHECK(n == 1, "recvmsg with a name buffer: %zd errno %d", n, errno);
    CHECK(mh.msg_namelen == 0, "msg_namelen %u, want 0", (unsigned) mh.msg_namelen);
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    CHECK(c != NULL && c->cmsg_type == SCM_RIGHTS, "no fd with a name buffer");
    if (c != NULL) {
        int fd;
        memcpy(&fd, CMSG_DATA(c), sizeof fd);
        CHECK(same_pipe(fd, p[0]), "the fd is not the pipe");
        close(fd);
    }
    write(sv[0], "y", 1);
    socklen_t len = sizeof name;
    errno = 0;
    n = recvfrom(sv[1], b, sizeof b, 0, (void *) name, &len);
    CHECK(n == 1 && len == 0, "recvfrom with an address buffer: %zd errno %d len %u", n, errno, (unsigned) len);
    close(p[0]);
    close(p[1]);
    close(sv[0]);
    close(sv[1]);
}

int main(void) {
    issue_637();
    name_buffer();
    three_in_one();
    three_messages();
    datagram();
    truncated();
    no_buffer();
    cloexec();
    bad_input();
    puts(failed ? "FAIL" : "PASS");
    return failed;
}
