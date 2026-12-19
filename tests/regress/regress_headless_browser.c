// What headless Chromium and Firefox need from the kernel that iSH got
// wrong, each checked against what Linux does:
//   - SO_PASSCRED / SCM_CREDENTIALS (Chromium's zygote learns its children's
//     pids from them; crashpad CHECKs the setsockopt)
//   - st_nlink of /proc/self/task (the zygote CHECKs it is 2 + threads)
//   - the CPU-time clocks (base::ThreadTicks CHECKs clock_gettime of
//     CLOCK_THREAD_CPUTIME_ID)
//   - FUTEX_LOCK_PI and friends (PTHREAD_PRIO_INHERIT mutexes; without them
//     musl's lock slept for ever)
//   - poll of a one-way socketpair (Chromium's sandbox IPC socket: Darwin
//     said POLLHUP and the handler thread quit)
//   - /proc/self/fd/N of a pipe (the sandbox's ProcUtil fstatat()s every
//     entry; bash's <(...) opens /dev/fd/N)
// Prints PASS/FAIL per case and a final PASS or FAIL line.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { \
    int ok_ = (cond); \
    printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); \
    fails += !ok_; \
} while (0)

static void credentials(void) {
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    int on = 1, got = -1;
    socklen_t len = sizeof got;
    int r = setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof on);
    getsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &got, &len);
    CHECK(r == 0 && got == 1, "SO_PASSCRED set/get rc=%d value=%d", r, got);

    // the receiver asked: credentials come without the sender sending any
    write(sv[0], "x", 1);
    char data[4], cbuf[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))];
    struct iovec iov = {data, sizeof data};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
    ssize_t n = recvmsg(sv[1], &m, 0);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    struct ucred cred = {0};
    if (c && c->cmsg_type == SCM_CREDENTIALS)
        memcpy(&cred, CMSG_DATA(c), sizeof cred);
    CHECK(n == 1 && c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
          cred.pid == getpid() && cred.uid == getuid() && cred.gid == getgid(),
          "implicit SCM_CREDENTIALS pid=%d uid=%d gid=%d", cred.pid, cred.uid, cred.gid);

    // explicit credentials and an fd in one message: credentials come first
    char sbuf[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int))];
    memset(sbuf, 0, sizeof sbuf);
    struct msghdr s = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = sbuf, .msg_controllen = sizeof sbuf};
    iov.iov_len = 1;
    c = CMSG_FIRSTHDR(&s);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_CREDENTIALS; c->cmsg_len = CMSG_LEN(sizeof(struct ucred));
    struct ucred mine = {getpid(), getuid(), getgid()};
    memcpy(CMSG_DATA(c), &mine, sizeof mine);
    c = CMSG_NXTHDR(&s, c);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    int pass = sv[0];
    memcpy(CMSG_DATA(c), &pass, sizeof pass);
    n = sendmsg(sv[0], &s, 0);
    m.msg_controllen = sizeof cbuf;
    iov.iov_len = sizeof data;
    ssize_t rn = recvmsg(sv[1], &m, 0);
    struct cmsghdr *first = CMSG_FIRSTHDR(&m);
    struct cmsghdr *second = first ? CMSG_NXTHDR(&m, first) : NULL;
    int fd = -1;
    if (second && second->cmsg_type == SCM_RIGHTS)
        memcpy(&fd, CMSG_DATA(second), sizeof fd);
    CHECK(n == 1 && rn == 1 && first && first->cmsg_type == SCM_CREDENTIALS && fd >= 0,
          "SCM_CREDENTIALS then SCM_RIGHTS in one message (fd %d)", fd);
    if (fd >= 0)
        close(fd);

    // someone else's pid is refused unless root
    mine.pid = 1;
    c = CMSG_FIRSTHDR(&s);
    memcpy(CMSG_DATA(c), &mine, sizeof mine);
    s.msg_controllen = CMSG_SPACE(sizeof(struct ucred));
    n = sendmsg(sv[0], &s, 0);
    int e = errno;
    // (root may send it with CAP_SYS_ADMIN, which a container's root lacks)
    CHECK(getuid() == 0 || (n == -1 && e == EPERM),
          "foreign pid in SCM_CREDENTIALS: %s", n == 1 ? "sent" : strerror(e));
    close(sv[0]);
    close(sv[1]);
}

static volatile int stop;
static void *spin(void *arg) { (void) arg; while (!stop) ; return NULL; }

static void task_nlink(void) {
    struct stat st;
    stat("/proc/self/task", &st);
    int one = (int) st.st_nlink;
    pthread_t t;
    pthread_create(&t, NULL, spin, NULL);
    stat("/proc/self/task", &st);
    int two = (int) st.st_nlink;
    struct stat self, fdd, file;
    stat("/proc/self", &self);
    stat("/proc/self/fd", &fdd);
    stat("/proc/self/cmdline", &file);
    CHECK(one == 3 && two == 4, "/proc/self/task nlink 1 thread=%d 2 threads=%d (want 3, 4)", one, two);
    CHECK(fdd.st_nlink == 2 && file.st_nlink == 1 && self.st_nlink >= 2,
          "procfs nlink: dir %d, file %d", (int) fdd.st_nlink, (int) file.st_nlink);

    // the other thread's CPU clock moves while it spins
    clockid_t c;
    pthread_getcpuclockid(t, &c);
    struct timespec a, b;
    int r1 = clock_gettime(c, &a);
    usleep(200000);
    int r2 = clock_gettime(c, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    CHECK(r1 == 0 && r2 == 0 && ms > 50, "another thread's CPU clock grew %ld ms", ms);
    stop = 1;
    pthread_join(t, NULL);
}

static void cpu_clocks(void) {
    struct timespec a, b, res;
    int r = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
    for (volatile long i = 0; i < 5000000; i++)
        ;
    int r2 = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
    int rr = clock_getres(CLOCK_THREAD_CPUTIME_ID, &res);
    long d = (b.tv_sec - a.tv_sec) * 1000000000L + (b.tv_nsec - a.tv_nsec);
    CHECK(r == 0 && r2 == 0 && d > 0 && rr == 0 && res.tv_sec == 0 && res.tv_nsec == 1,
          "CLOCK_THREAD_CPUTIME_ID advances (%ld ns), resolution %ld ns", d, (long) res.tv_nsec);
    clockid_t c;
    pthread_getcpuclockid(pthread_self(), &c);
    r = clock_gettime(c, &a);
    clock_getcpuclockid(0, &c);
    r2 = clock_gettime(c, &b);
    CHECK(r == 0 && r2 == 0, "pthread_getcpuclockid(self) and clock_getcpuclockid(0) readable");
    r = clock_gettime((clockid_t) ((~99999 << 3) | 6), &a);
    CHECK(r == -1 && errno == EINVAL, "a missing thread's clock is EINVAL");
}

static pthread_mutex_t pi;
static long counter;
static void *pi_work(void *arg) {
    (void) arg;
    for (int i = 0; i < 5000; i++) {
        pthread_mutex_lock(&pi);
        long v = counter;
        if ((i & 63) == 0)
            sched_yield();
        counter = v + 1;
        pthread_mutex_unlock(&pi);
    }
    return NULL;
}
static void *pi_hold(void *arg) {
    (void) arg;
    pthread_mutex_lock(&pi);
    usleep(300000);
    pthread_mutex_unlock(&pi);
    return NULL;
}

static void pi_mutex(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&pi, &a);
    pthread_t t[4];
    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, pi_work, NULL);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    CHECK(counter == 20000, "PI mutex under contention: %ld of 20000", counter);
    pthread_mutex_lock(&pi);
    int r = pthread_mutex_lock(&pi);
    pthread_mutex_unlock(&pi);
    CHECK(r == EDEADLK, "PI relock by the owner: %s", strerror(r));
    pthread_t h;
    pthread_create(&h, NULL, pi_hold, NULL);
    usleep(100000);
    int tr = pthread_mutex_trylock(&pi);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    int tl = pthread_mutex_timedlock(&pi, &ts);
    int un = pthread_mutex_unlock(&pi);
    CHECK(tr == EBUSY && tl == ETIMEDOUT && un == EPERM,
          "PI trylock %s, timedlock %s, unlock by non-owner %s", strerror(tr), strerror(tl), strerror(un));
    r = pthread_mutex_lock(&pi);
    pthread_mutex_unlock(&pi);
    pthread_join(h, NULL);
    CHECK(r == 0, "PI lock after the holder lets go");
}

static int revents(int fd, short events) {
    struct pollfd p = {fd, events, 0};
    return poll(&p, 1, 0) > 0 ? p.revents : 0;
}

static void oneway_socketpair(void) {
    // Chromium's sandbox IPC socket: the renderer's end only sends, the
    // browser's only receives
    int sv[2];
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    shutdown(sv[0], SHUT_RD);
    shutdown(sv[1], SHUT_WR);
    int idle = revents(sv[1], POLLIN);
    int sender = revents(sv[0], POLLIN | POLLOUT);
    write(sv[0], "req", 3);
    int ready = revents(sv[1], POLLIN);
    // the sender's own SHUT_RD makes it readable (at EOF), but no hangup
    CHECK(idle == 0 && sender == (POLLIN | POLLOUT) && ready == POLLIN,
          "one-way socketpair: idle %#x (want 0), sender %#x (want POLLIN|POLLOUT), with data %#x (want POLLIN)",
          idle, sender, ready);
    close(sv[0]);
    // once the peer is gone it is a hangup
    int gone = revents(sv[1], POLLIN);
    CHECK(gone & POLLHUP, "peer closed: POLLHUP (%#x)", gone);
    close(sv[1]);
}

static void proc_fd_links(void) {
    int p[2];
    pipe(p);
    write(p[1], "piped", 5);
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", p[0]);
    struct stat st;
    int r = stat(path, &st);
    CHECK(r == 0 && S_ISFIFO(st.st_mode), "stat %s of a pipe: %s", path, r ? strerror(errno) : "fifo");
    int procfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
    char name[16];
    snprintf(name, sizeof name, "%d", p[1]);
    r = fstatat(procfd, name, &st, 0);
    CHECK(r == 0 && S_ISFIFO(st.st_mode), "fstatat(/proc/self/fd, %s) of a pipe", name);
    int fd = open(path, O_RDONLY);
    char buf[8] = {0};
    ssize_t n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
    CHECK(fd >= 0 && n == 5 && strcmp(buf, "piped") == 0, "open %s and read the pipe: '%s'", path, buf);
    if (fd >= 0)
        close(fd);
    close(procfd);
    close(p[0]);
    close(p[1]);
}

// A signal whose frame cannot be written (its altstack is unmapped) ends the
// process with SIGSEGV. iSH queued that SIGSEGV with the signal lock already
// held and hung the thread, then the whole emulator at exit: Chromium's
// crashpad handler did it on SIGPIPE under `chromium --dump-dom | grep -q`.
static void on_usr1(int sig) { (void) sig; }
static void bad_sigframe(void) {
    for (int segv_handler = 0; segv_handler < 2; segv_handler++) {
        pid_t pid = fork();
        if (pid == 0) {
            size_t size = 64 * 1024;
            void *alt = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            stack_t ss = {.ss_sp = alt, .ss_size = size};
            sigaltstack(&ss, NULL);
            munmap(alt, size);
            struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_ONSTACK};
            sigaction(SIGUSR1, &sa, NULL);
            if (segv_handler) // its frame fails too: then the default action
                sigaction(SIGSEGV, &sa, NULL);
            raise(SIGUSR1);
            _exit(0);
        }
        int status = 0;
        for (int i = 0; i < 100 && waitpid(pid, &status, WNOHANG) == 0; i++)
            usleep(50000);
        if (waitpid(pid, &status, WNOHANG) == 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            CHECK(0, "bad signal frame: the process hangs");
            continue;
        }
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV,
                segv_handler ? "bad signal frame, SIGSEGV handled too: killed by SIGSEGV"
                             : "bad signal frame: killed by SIGSEGV");
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    credentials();
    task_nlink();
    cpu_clocks();
    pi_mutex();
    oneway_socketpair();
    proc_fd_links();
    bad_sigframe();
    printf("%s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
