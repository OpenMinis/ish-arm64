// What stat says of a descriptor without a path: pipes, sockets, eventfds and
// the like. diff, cmp, cp, cat and tar take two files with one (st_dev,
// st_ino) for the same file, so "diff <(a) <(b)" said "no difference" without
// reading a byte while every pipe was 0/0.
//
// - never inode 0 or device 0, and no two files share a pair, whatever their
//   kind (a pipe and a file of /proc included);
// - the two ends of a pipe are one file, and so are dup()s, the descriptors a
//   child inherits and those sent over a socket;
// - fstat, fstatat(AT_EMPTY_PATH), statx, stat of /proc/self/fd/N and of
//   /dev/fd/N, the link's text and fdinfo agree.
//
// Eventfds, epolls, timerfds, signalfds and inotifies may share a pair among
// themselves: on Linux they are all one inode of anon_inodefs.
//
// Prints "<n> passed, <n> failed". All pass on Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
#define CHECK(ok, ...) do { \
    if (ok) { passed++; } \
    else { failed++; printf("  FAIL  "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static bool same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}
#define ID(st) (unsigned long long) (st).st_dev, (unsigned long long) (st).st_ino

static struct { char name[40]; bool anon; struct stat st; } seen[128];
static int nseen;

// Every way to ask agrees, and nobody else has this pair. link: what the
// /proc/self/fd link starts with when the number follows, or NULL.
static void look(const char *name, int fd, const char *link) {
    if (fd < 0) {
        printf("  note  %s: %s\n", name, strerror(errno));
        return;
    }
    struct stat st = {0}, other;
    CHECK(fstat(fd, &st) == 0, "%s: fstat: %s", name, strerror(errno));
    CHECK(st.st_ino != 0, "%s: inode 0", name);
    CHECK(st.st_dev != 0, "%s: device 0", name);

    char path[64], text[256];
    const char *dirs[] = {"/proc/self/fd", "/dev/fd"};
    for (int i = 0; i < 2; i++) {
        if (access(dirs[i], F_OK) != 0)
            continue;   // a bare rootfs without /dev/fd
        snprintf(path, sizeof(path), "%s/%d", dirs[i], fd);
        int err = stat(path, &other);
        CHECK(err == 0 && same(&st, &other) && st.st_mode == other.st_mode,
                "%s: %s is %llu:%llu mode %o, fstat %llu:%llu mode %o", name, path,
                ID(other), other.st_mode, ID(st), st.st_mode);
    }
    CHECK(fstatat(fd, "", &other, AT_EMPTY_PATH) == 0 && same(&st, &other),
            "%s: fstatat(AT_EMPTY_PATH) differs", name);
    struct statx sx = {0};
    CHECK(statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx) == 0 && sx.stx_ino == st.st_ino &&
            makedev(sx.stx_dev_major, sx.stx_dev_minor) == st.st_dev, "%s: statx differs", name);

    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(path, text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = '\0';
    char text_link[sizeof(text)];
    strcpy(text_link, text);
    if (link != NULL) {
        char want[64];
        snprintf(want, sizeof(want), "%s:[%llu]", link, (unsigned long long) st.st_ino);
        CHECK(strcmp(text, want) == 0, "%s: the link says %s, not %s", name, text, want);
    }
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "r");
    unsigned long long ino = 0;
    while (f != NULL && fgets(text, sizeof(text), f) != NULL)
        sscanf(text, "ino: %llu", &ino);
    if (f != NULL)
        fclose(f);
    CHECK(ino == st.st_ino, "%s: fdinfo says inode %llu, not %llu", name, ino, (unsigned long long) st.st_ino);

    bool anon = strncmp(text_link, "anon_inode:", 11) == 0;
    for (int i = 0; i < nseen; i++)
        CHECK(!same(&seen[i].st, &st) || (anon && seen[i].anon && st.st_ino != 0), "%s and %s are both %llu:%llu", seen[i].name, name, ID(st));
    if (nseen < 128) {
        snprintf(seen[nseen].name, sizeof(seen[0].name), "%s", name);
        seen[nseen].anon = anon;
        seen[nseen++].st = st;
    }
}

static void look_same(const char *what, int a, int b) {
    struct stat sa = {0}, sb = {0};
    CHECK(a >= 0 && b >= 0 && fstat(a, &sa) == 0 && fstat(b, &sb) == 0 && same(&sa, &sb),
            "%s: %llu:%llu and %llu:%llu", what, ID(sa), ID(sb));
}

static int run(const char *cmd) {
    int st = system(cmd);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(void) {
    int p[2], q[2], sp[2];
    if (pipe(p) < 0 || pipe2(q, O_NONBLOCK) < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sp) < 0) {
        printf("  FAIL  setup: %s\n0 passed, 1 failed\n", strerror(errno));
        return 1;
    }
    look("pipe", p[0], "pipe");
    look("second pipe", q[0], "pipe");
    look_same("the ends of a pipe", p[0], p[1]);
    look_same("the ends of a pipe2", q[0], q[1]);
    look_same("a dup", p[0], dup(p[1]));

    look("socketpair a", sp[0], "socket");
    look("socketpair b", sp[1], "socket");
    look("tcp", socket(AF_INET, SOCK_STREAM, 0), "socket");
    look("udp", socket(AF_INET, SOCK_DGRAM, 0), "socket");
    look("tcp6", socket(AF_INET6, SOCK_STREAM, 0), "socket");
    look("unix", socket(AF_UNIX, SOCK_DGRAM, 0), "socket");
    look("netlink", socket(AF_NETLINK, SOCK_RAW, 0), "socket");
    int srv = socket(AF_INET, SOCK_STREAM, 0), cli = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    if (bind(srv, (void *) &addr, len) == 0 && listen(srv, 1) == 0 &&
            getsockname(srv, (void *) &addr, &len) == 0 && connect(cli, (void *) &addr, len) == 0) {
        look("listening", srv, "socket");
        look("connected", cli, "socket");
        look("accepted", accept(srv, NULL, NULL), "socket");
    } else {
        printf("  note  tcp over loopback: %s\n", strerror(errno));
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    look("eventfd", eventfd(0, 0), NULL);
    look("second eventfd", eventfd(0, 0), NULL);
    look("epoll", epoll_create1(0), NULL);
    look("timerfd", timerfd_create(CLOCK_MONOTONIC, 0), NULL);
    look("signalfd", signalfd(-1, &mask, 0), NULL);
    look("inotify", inotify_init1(0), NULL);
    look("pidfd", (int) syscall(SYS_pidfd_open, getpid(), 0), NULL);

    // files of other in-memory filesystems must not share a pair with those:
    // /proc/<pid> numbers its files from pid << 16
    static const char *const files[] = {"status", "stat", "cmdline", "maps", "environ", "comm",
        "statm", "limits", "cgroup", "mounts", "mountinfo", "auxv", "oom_score_adj", "io"};
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char path[64];
        struct stat st;
        snprintf(path, sizeof(path), "/proc/1/%s", files[i]);
        if (stat(path, &st) != 0)
            continue;
        for (int k = 0; k < nseen; k++)
            CHECK(!same(&seen[k].st, &st), "%s and %s are both %llu:%llu", seen[k].name, path, ID(st));
    }
    // ... nor with a long run of pipes, as a build makes them
    struct stat proc1, st;
    bool have1 = stat("/proc/1/status", &proc1) == 0, clash = false, repeat = false;
    unsigned long long last = 0;
    for (int i = 0; i < 3000; i++) {
        int r[2];
        if (pipe(r) < 0)
            break;
        if (fstat(r[0], &st) == 0) {
            clash |= have1 && same(&st, &proc1);
            repeat |= st.st_ino == last;
            last = st.st_ino;
        }
        close(r[0]);
        close(r[1]);
    }
    CHECK(!clash, "a pipe has the pair of /proc/1/status");
    CHECK(!repeat, "two pipes in a row have one inode");

    // a child has the same files, and so has who gets one over a socket
    struct stat mine, theirs = {0};
    fstat(p[0], &mine);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        fstat(p[0], &theirs);
        _exit(same(&mine, &theirs) ? 0 : 1);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a child sees another inode for the pipe it inherited");
    char byte = 'x', ctl[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &p[0], sizeof(int));
    int got = -1;
    if (sendmsg(sp[0], &msg, 0) == 1 && recvmsg(sp[1], &msg, 0) == 1 && (c = CMSG_FIRSTHDR(&msg)) != NULL)
        memcpy(&got, CMSG_DATA(c), sizeof(int));
    if (got >= 0)
        look_same("a pipe sent over a socket", p[0], got);
    else    // regress_scm_rights.c is about that
        printf("  note  no descriptor came over the socket: %s\n", strerror(errno));

    // the report itself
    if (access("/bin/bash", X_OK) == 0 && access("/dev/fd", F_OK) == 0) {
        CHECK(run("bash -c 'diff <(echo A) <(echo B)' >/dev/null") == 1, "diff <(echo A) <(echo B) finds no difference");
        CHECK(run("bash -c 'diff <(echo A) <(echo A)' >/dev/null") == 0, "diff <(echo A) <(echo A) finds a difference");
        CHECK(run("bash -c 'cmp -s <(echo A) <(echo B)'") == 1, "cmp <(echo A) <(echo B) finds no difference");
    } else {
        printf("  note  no bash or /dev/fd here: diff <(a) <(b) not run\n");
    }
    // the same without bash: the two pipes as descriptors 3 and 4
    CHECK(run("echo A | { exec 3<&0; echo B | diff /proc/self/fd/3 /proc/self/fd/0 >/dev/null; }") == 1,
            "diff of two pipes finds no difference");

    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
