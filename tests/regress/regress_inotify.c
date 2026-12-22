// Regression test: inotify never reported anything (watches were accepted and
// ignored), so file watchers - vite, webpack, nodemon, traefik's file
// provider - never noticed a change. signalfd4 was ENOSYS, which stopped
// util-linux script(1). sigtimedwait left a consumed signal marked pending,
// so a sigwait loop saw each signal once. Each case is native Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); failed = 1; } } while (0)

static int in;
static uint32_t cookie[2];
// The unread events as "wd:mask:name wd:mask:name"
static const char *events(void) {
    static char out[4096];
    char buf[8192] __attribute__((aligned(8)));
    int ncookie = 0;
    out[0] = 0;
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *e = (void *) p;
            sprintf(out + strlen(out), "%s%d:%x:%s", out[0] ? " " : "", e->wd, e->mask, e->len ? e->name : "");
            if (e->cookie && ncookie < 2)
                cookie[ncookie++] = e->cookie;
            p += sizeof *e + e->len;
        }
    }
    return out;
}
#define EXPECT(want) do { const char *got = events(); CHECK(strcmp(got, want) == 0, "events \"%s\", want \"%s\"", got, want); } while (0)

static void put(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, text, strlen(text));
    close(fd);
}

static void *writer(void *arg) {
    usleep(100000);
    put(arg, "late");
    return NULL;
}

static void test_inotify(void) {
    char dir[] = "/tmp/inotXXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp %d", errno);
    chdir(dir);
    in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    char big[512];
    CHECK(read(in, big, sizeof big) == -1 && errno == EAGAIN, "empty read: errno %d", errno);
    CHECK(inotify_add_watch(in, "missing", IN_MODIFY) == -1 && errno == ENOENT, "missing: errno %d", errno);
    CHECK(inotify_add_watch(in, ".", 0) == -1 && errno == EINVAL, "no events: errno %d", errno);

    CHECK(inotify_add_watch(in, dir, IN_ALL_EVENTS & ~(IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE)) == 1, "first wd");
    CHECK(inotify_add_watch(in, ".", IN_ALL_EVENTS & ~(IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE)) == 1, "same directory, same wd");
    put("a", "one");
    EXPECT("1:100:a 1:2:a 1:8:a");
    put("a", "two");
    EXPECT("1:2:a 1:8:a"); // truncate and write are merged
    int fd = open("a", O_WRONLY | O_APPEND);
    write(fd, "x", 1);
    EXPECT("1:2:a");
    ftruncate(fd, 1);
    EXPECT("1:2:a");
    fchmod(fd, 0600);
    EXPECT("1:4:a");
    close(fd);
    EXPECT("1:8:a");
    chmod("a", 0644);
    EXPECT("1:4:a");

    // the write-then-rename an editor does
    put("a.tmp", "three");
    events();
    CHECK(rename("a.tmp", "a") == 0, "rename: errno %d", errno);
    EXPECT("1:40:a.tmp 1:80:a");
    CHECK(cookie[0] != 0 && cookie[0] == cookie[1], "cookies %u %u", cookie[0], cookie[1]);

    // a file's own watch
    int wd = inotify_add_watch(in, "a", IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF);
    CHECK(wd == 2, "second wd %d", wd);
    fd = open("a", O_WRONLY | O_APPEND);
    write(fd, "y", 1);
    close(fd);
    EXPECT("1:2:a 2:2: 1:8:a");
    rename("a", "b");
    EXPECT("1:40:a 1:80:b 2:800:");
    fd = open("b", O_WRONLY | O_APPEND);
    write(fd, "z", 1); // the watch followed the file
    close(fd);
    EXPECT("1:2:b 2:2: 1:8:b");
    int queued = -1;
    unlink("b");
    CHECK(ioctl(in, FIONREAD, &queued) == 0 && queued > 0, "FIONREAD %d", queued);
    const char *got = events();
    CHECK(strstr(got, "2:400:") && strstr(got, "2:8000:") && strstr(got, "1:200:b"), "unlink: \"%s\"", got);

    // directories, and a watch below one that is renamed
    mkdir("d", 0755);
    EXPECT("1:40000100:d");
    int dwd = inotify_add_watch(in, "d", IN_CREATE | IN_DELETE);
    rename("d", "e");
    events();
    symlink("nowhere", "e/l");
    char want[64];
    sprintf(want, "%d:100:l", dwd);
    EXPECT(want);
    unlink("e/l");
    events();
    CHECK(inotify_rm_watch(in, dwd) == 0, "rm_watch: errno %d", errno);
    sprintf(want, "%d:8000:", dwd);
    EXPECT(want);
    CHECK(inotify_rm_watch(in, dwd) == -1 && errno == EINVAL, "rm_watch twice: errno %d", errno);
    rmdir("e");
    EXPECT("1:40000200:e");

    // a waiter is woken by another thread's write
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN};
    epoll_ctl(ep, EPOLL_CTL_ADD, in, &ev);
    CHECK(epoll_wait(ep, &ev, 1, 0) == 0, "nothing to read yet");
    pthread_t t;
    pthread_create(&t, NULL, writer, "late");
    CHECK(epoll_wait(ep, &ev, 1, 5000) == 1, "epoll not woken");
    pthread_join(t, NULL);
    EXPECT("1:100:late 1:2:late 1:8:late");
    fcntl(in, F_SETFL, 0);
    pthread_create(&t, NULL, writer, "late");
    CHECK(read(in, big, sizeof big) > 0, "blocking read: errno %d", errno);
    pthread_join(t, NULL);
    close(in);
    unlink("late");
    chdir("/");
    rmdir(dir);
}

static void *killer(void *arg) {
    usleep(100000);
    kill(getpid(), (int) (long) arg);
    return NULL;
}

static void test_signalfd(void) {
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &old);
    int s = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(s >= 0, "signalfd: errno %d", errno);
    struct signalfd_siginfo si[2];
    CHECK(read(s, si, sizeof si) == -1 && errno == EAGAIN, "empty: errno %d", errno);
    CHECK(read(s, si, 8) == -1 && errno == EINVAL, "short buffer: errno %d", errno);
    struct pollfd p = {.fd = s, .events = POLLIN};
    for (int i = 0; i < 2; i++) { // twice: the first must not stay pending
        CHECK(poll(&p, 1, 0) == 0, "round %d: ready early", i);
        pthread_t t;
        pthread_create(&t, NULL, killer, (void *) (long) SIGUSR1);
        CHECK(poll(&p, 1, 5000) == 1, "round %d: poll not woken", i);
        ssize_t n = read(s, si, sizeof si);
        CHECK(n == sizeof si[0] && si[0].ssi_signo == SIGUSR1 && si[0].ssi_pid == (uint32_t) getpid(), "round %d: read %zd signo %u pid %u", i, n, si[0].ssi_signo, si[0].ssi_pid);
        pthread_join(t, NULL);
    }
    // SIGCHLD is ignored by default, but a blocked one is still reported
    pid_t pid = fork();
    if (pid == 0)
        _exit(7);
    CHECK(poll(&p, 1, 5000) == 1, "SIGCHLD not reported");
    ssize_t n = read(s, si, sizeof si);
    CHECK(n == sizeof si[0] && si[0].ssi_signo == SIGCHLD && si[0].ssi_pid == (uint32_t) pid && si[0].ssi_status == 7, "SIGCHLD: read %zd signo %u pid %u status %d", n, si[0].ssi_signo, si[0].ssi_pid, si[0].ssi_status);
    waitpid(pid, NULL, 0);
    close(s);

    for (int i = 0; i < 3; i++) {
        struct timespec ts = {2, 0};
        kill(getpid(), SIGUSR1);
        CHECK(sigtimedwait(&set, NULL, &ts) == SIGUSR1, "sigtimedwait round %d: errno %d", i, errno);
    }
    struct timespec now = {0, 0};
    CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN, "nothing pending: errno %d", errno);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

// script(1) polls its terminal and a signalfd while stty in it changes the
// window size: the SIGWINCH is sent with the terminal locked, and waking the
// poll from there deadlocked all of iSH now and then.
static void test_winch_storm(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) {
        printf("SKIP window size storm: no /dev/ptmx (a realfs rootfs has no devices)\n");
        return;
    }
    grantpt(master);
    unlockpt(master);
    char *name = ptsname(master);
    int slave = open(name, O_RDWR | O_NOCTTY);
    CHECK(master >= 0 && slave >= 0, "no pty: errno %d", errno);
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGWINCH);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &old);
    int s = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        ioctl(slave, TIOCSCTTY, 0);
        for (int i = 0; i < 20000; i++) {
            struct winsize w = {.ws_row = 20 + i % 2, .ws_col = 80};
            ioctl(slave, TIOCSWINSZ, &w);
        }
        _exit(0);
    }
    for (;;) {
        struct pollfd p[2] = {{.fd = master, .events = POLLIN}, {.fd = s, .events = POLLIN}};
        poll(p, 2, 1);
        struct signalfd_siginfo si;
        while (read(s, &si, sizeof si) == sizeof si)
            ;
        if (waitpid(pid, NULL, WNOHANG) == pid)
            break;
    }
    close(s);
    close(slave);
    close(master);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

int main(void) {
    alarm(60);
    test_inotify();
    test_signalfd();
    test_winch_storm();
    puts(failed ? "FAILED" : "PASS");
    return failed;
}
