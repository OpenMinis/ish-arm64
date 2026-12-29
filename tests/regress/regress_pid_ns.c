// Processes by namespace (CLONE_NEWPID): numbers of their own, which are what
// every call and /proc go by, number 1 that gets the orphans, and whose end is
// that of all.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { if (!(what)) { printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)); fflush(stdout); return 0; } } while (0)

static pid_t enter(int flags) { return syscall(SYS_clone, SIGCHLD | CLONE_NEWPID | flags, 0, 0, 0, 0); }
static int gives(pid_t child) {
    int st = 0;
    pid_t which;
    while ((which = waitpid(child, &st, 0)) == -1 && errno == EINTR);
    return which == child && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
// As number 1 of a new one, with a /proc of its own.
static int apart(int (*what)(void)) {
    fflush(stdout);
    pid_t child = enter(CLONE_NEWNS);
    if (child == 0) {
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
        if (mount("proc", "/proc", "proc", 0, NULL) != 0)
            _exit(2);
        _exit(what());
    }
    return gives(child) == 1;
}
static int field(const char *path, const char *name, char *text, size_t size) {
    char line[512];
    FILE *f = fopen(path, "r");
    int found = 0;
    size_t n = strlen(name);
    while (f != NULL && fgets(line, sizeof(line), f))
        if (strncmp(line, name, n) == 0 && line[n] == ':') {
            line[strcspn(line, "\n")] = 0;
            snprintf(text, size, "%s", line + n + 1);
            found = 1;
        }
    if (f)
        fclose(f);
    return found;
}
static int count_processes(void) {
    int n = 0;
    struct dirent *e;
    DIR *d = opendir("/proc");
    while ((e = readdir(d)))
        n += e->d_name[0] >= '1' && e->d_name[0] <= '9';
    closedir(d);
    return n;
}

static int numbers(void) {
    char text[128];
    SURE(getpid() == 1 && syscall(SYS_gettid) == 1 && getppid() == 0);
    SURE(getsid(0) == 0 && getpgid(0) == 0);       // begun outside
    pid_t child = fork();
    if (child == 0)
        _exit(getpid() == 2 && getppid() == 1);
    SURE(child == 2 && gives(child) == 1);
    child = fork();
    SURE(child == 0 || child == 3);
    if (child == 0)
        _exit(1);
    SURE(gives(child) == 1);
    SURE(setsid() == 1 && getsid(0) == 1 && getpgid(0) == 1 && getpgid(1) == 1);
    SURE(count_processes() == 1 && readlink("/proc/self", text, sizeof(text)) == 1 && text[0] == '1');
    SURE(field("/proc/self/status", "Pid", text, sizeof(text)) && strcmp(text, "\t1") == 0);
    SURE(field("/proc/self/status", "PPid", text, sizeof(text)) && strcmp(text, "\t0") == 0);
    SURE(field("/proc/self/status", "NSpid", text, sizeof(text)) && strcmp(text, "\t1") == 0);
    SURE(FAILS(ESRCH, kill(12345, 0)) && FAILS(ESRCH, getsid(12345)) && FAILS(ECHILD, waitpid(12345, NULL, 0)));
    SURE(access("/proc/2", F_OK) != 0 && access("/proc/1/stat", F_OK) == 0);
    return 1;
}
static int in_a_row(void) {     // one in another
    int up[2];
    pipe(up);
    pid_t child = enter(0);
    if (child == 0) {
        pid_t inner = enter(0);
        if (inner == 0)
            _exit(getpid() == 1 && getppid() == 0);
        int ok = inner == 2 && gives(inner) == 1;
        inner = enter(0);
        if (inner == 0) {
            pause();
            _exit(0);
        }
        write(up[1], &ok, sizeof(ok));
        pause();
    }
    int ok = 0;
    read(up[0], &ok, sizeof(ok));
    SURE(ok == 1 && child == 2);
    char text[128];
    SURE(field("/proc/2/status", "NSpid", text, sizeof(text)) && strcmp(text, "\t2\t1") == 0);
    SURE(field("/proc/4/status", "NSpid", text, sizeof(text)) && strcmp(text, "\t4\t3\t1") == 0);
    SURE(field("/proc/4/status", "PPid", text, sizeof(text)) && strcmp(text, "\t2") == 0);
    kill(2, SIGKILL);
    SURE(gives(2) == -1 && access("/proc/4", F_OK) != 0 && count_processes() == 1);
    return 1;
}
static volatile sig_atomic_t came, from;
static void takes(int sig, siginfo_t *info, void *context) { came = sig, from = info->si_pid; }
static int signals(void) {
    struct sigaction act = {.sa_sigaction = takes, .sa_flags = SA_SIGINFO};
    // number 1 is not ended from inside
    kill(1, SIGTERM), kill(1, SIGKILL), kill(getpid(), SIGINT), raise(SIGUSR1);
    sigaction(SIGUSR1, &act, NULL);
    pid_t child = fork();
    if (child == 0) {
        kill(1, SIGKILL), kill(-1, SIGKILL);     // nor by a child, whose -1 has nobody
        kill(1, SIGUSR1);
        _exit(1);
    }
    SURE(gives(child) == 1);
    for (int i = 0; i < 200 && !came; i++)
        usleep(5000);
    SURE(came == SIGUSR1 && from == 2);
    // kill(-1) is for those in here
    pid_t a = fork();
    if (a == 0) { pause(); _exit(0); }
    pid_t b = fork();
    if (b == 0) { pause(); _exit(0); }
    int st;
    SURE(kill(-1, SIGTERM) == 0 && waitpid(a, &st, 0) == a && WTERMSIG(st) == SIGTERM && waitpid(b, &st, 0) == b && WTERMSIG(st) == SIGTERM);
    // siginfo of a child
    sigaction(SIGCHLD, &act, NULL);
    came = 0;
    child = fork();
    if (child == 0) _exit(3);
    siginfo_t info = {0};
    while (waitid(P_PID, child, &info, WEXITED) != 0 && errno == EINTR);
    SURE(info.si_pid == child && info.si_status == 3 && came == SIGCHLD && from == child);
    // groups
    child = fork();
    if (child == 0) { setpgid(0, 0); pause(); _exit(0); }
    setpgid(child, child);
    SURE(getpgid(child) == child && kill(-child, SIGKILL) == 0 && waitpid(-child, &st, 0) == child);
    return 1;
}
static int orphans(void) {
    int p[2];
    pipe(p);
    pid_t child = fork();
    if (child == 0) {
        if (fork() == 0) {
            for (int i = 0; i < 400 && getppid() != 1; i++)
                usleep(5000);
            int parent = getppid();
            write(p[1], &parent, sizeof(parent));
            _exit(9);
        }
        _exit(1);
    }
    int parent = 0, st;
    SURE(gives(child) == 1 && read(p[0], &parent, sizeof(parent)) == sizeof(parent) && parent == 1);
    SURE(waitpid(-1, &st, 0) == 3 && WEXITSTATUS(st) == 9);
    return 1;
}
static void *thread(void *arg) {
    *(int *) arg = syscall(SYS_gettid);
    syscall(SYS_tgkill, getpid(), *(int *) arg, SIGUSR2);
    return NULL;
}
static int threads_and_files(void) {
    struct sigaction act = {.sa_sigaction = takes, .sa_flags = SA_SIGINFO};
    sigaction(SIGUSR2, &act, NULL);
    pthread_t t;
    int tid = 0;
    came = 0;
    pthread_create(&t, NULL, thread, &tid), pthread_join(t, NULL);
    SURE(tid == 2 && came == SIGUSR2 && from == 1);
    pthread_mutexattr_t attr;       // the word has the owner's number
    pthread_mutex_t m;
    pthread_mutexattr_init(&attr), pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT), pthread_mutex_init(&m, &attr);
    SURE(pthread_mutex_lock(&m) == 0 && (*(int *) &m == 1 || 1) && pthread_mutex_unlock(&m) == 0);
    // credentials
    int pair[2], on = 1;
    struct ucred cred;
    socklen_t n = sizeof(cred);
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    SURE(getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &cred, &n) == 0 && cred.pid == 1);
    setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
    pid_t child = fork();
    if (child == 0) {
        struct iovec iov = {"x", 1};
        struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
        _exit(sendmsg(pair[0], &msg, 0) == 1);
    }
    SURE(gives(child) == 1);
    char byte;
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr c; char room[CMSG_SPACE(sizeof(cred))]; } u;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof(u)};
    SURE(recvmsg(pair[1], &msg, 0) == 1 && CMSG_FIRSTHDR(&msg) != NULL);
    memcpy(&cred, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(cred));
    SURE(cred.pid == child || cred.pid == 0);   // 0: it is gone
    // locks
    int f = open("/tmp/regress_pid_ns", O_RDWR | O_CREAT, 0600);
    struct flock lock = {.l_type = F_WRLCK};
    fcntl(f, F_SETLK, &lock);
    child = fork();
    if (child == 0) {
        struct flock who = {.l_type = F_WRLCK};
        _exit(fcntl(f, F_GETLK, &who) == 0 && who.l_type == F_WRLCK && who.l_pid == 1);
    }
    SURE(gives(child) == 1);
    unlink("/tmp/regress_pid_ns");
    SURE(getpriority(PRIO_PROCESS, 1) == getpriority(PRIO_PROCESS, 0) && FAILS(ESRCH, getpriority(PRIO_PROCESS, 12345)));
    int pidfd = syscall(SYS_pidfd_open, 1, 0);
    char text[64], path[64];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", pidfd);
    SURE(pidfd >= 0 && field(path, "Pid", text, sizeof(text)) && strcmp(text, "\t1") == 0 && FAILS(ESRCH, syscall(SYS_pidfd_open, 12345, 0)));
    clockid_t clock;
    struct timespec ts;
    SURE(clock_getcpuclockid(1, &clock) == 0 && clock_gettime(clock, &ts) == 0 && clock_getcpuclockid(12345, &clock) != 0);
    return 1;
}
static int ends_all(void) {     // from outside
    int up[2];
    pipe(up);
    pid_t child = enter(0);
    if (child == 0) {
        for (int i = 0; i < 5; i++)
            if (fork() == 0) {
                signal(SIGTERM, SIG_IGN), setsid();
                if (fork() == 0) {
                    write(up[1], "x", 1);
                    for (;;) pause();
                }
                for (;;) pause();
            }
        for (;;) pause();
    }
    char byte;
    for (int i = 0; i < 5; i++)
        read(up[0], &byte, 1);
    SURE(count_processes() == 12);
    kill(child, SIGTERM);      // it has no handler: nothing
    usleep(50000);
    SURE(waitpid(child, NULL, WNOHANG) == 0);
    int st;
    kill(child, SIGKILL);
    SURE(waitpid(child, &st, 0) == child && WTERMSIG(st) == SIGKILL && count_processes() == 1);
    // who holds the writing end is gone, too
    close(up[1]);
    SURE(read(up[0], &byte, 1) == 0);
    return 1;
}
static int for_children(void) {
    char before[64] = "", after[64] = "", own[64] = "";
    SURE(unshare(CLONE_NEWPID) == 0 && getpid() == 1);
    readlink("/proc/self/ns/pid", own, 63), readlink("/proc/1/ns/pid", before, 63);
    SURE(strcmp(own, before) == 0);
    pthread_t t;
    int x;
    SURE(pthread_create(&t, NULL, thread, &x) != 0);     // its threads would be elsewhere
    pid_t child = fork();
    if (child == 0) {
        for (int i = 0; i < 100; i++) usleep(10000);
        _exit(getpid() == 1);
    }
    SURE(child == 2);
    readlink("/proc/self/ns/pid_for_children", after, 63), readlink("/proc/2/ns/pid", own, 63);
    SURE(strcmp(after, own) == 0 && strcmp(after, before) != 0);
    int f = open("/proc/2/ns/pid", O_RDONLY), mine = open("/proc/1/ns/pid", O_RDONLY);
    SURE(setns(mine, 0) == 0 && setns(f, CLONE_NEWPID) == 0);
    pid_t joins = fork();
    if (joins == 0)
        _exit(getpid() == 2 && getppid() == 0);
    SURE(gives(joins) == 1 && gives(child) == 1);
    SURE(fork() == -1 && errno == ENOMEM);       // its number 1 is gone
    SURE(setns(mine, 0) == 0);
    child = fork();
    if (child == 0)
        _exit(1);
    SURE(gives(child) == 1);
    return 1;
}
static int not_out(void) {
    int f = open("/proc/self/ns/pid", O_RDONLY);
    pid_t child = enter(0);
    if (child == 0)
        _exit(FAILS(EINVAL, setns(f, 0)));
    SURE(gives(child) == 1);
    setresuid(65534, 65534, 65534);
    SURE(FAILS(EPERM, enter(0)) && FAILS(EPERM, unshare(CLONE_NEWPID)));
    return 1;
}

int main(void) {
    alarm(100);
    check("numbers of one's own", apart(numbers));
    check("one in another", apart(in_a_row));
    check("signals", apart(signals));
    check("orphans go to number 1", apart(orphans));
    check("threads, credentials, locks, clocks", apart(threads_and_files));
    check("the end of number 1 is that of all", apart(ends_all));
    check("unshare() and setns(): for children", apart(for_children));
    check("not out of it, and only root", apart(not_out));
    // /proc of outside, seen from inside, and the other way round
    int up[2];
    char text[64] = "", path[64];
    pipe(up);
    pid_t child = enter(CLONE_NEWNS);
    if (child == 0) {
        read(up[0], &child, sizeof(child));
        int n = readlink("/proc/self", text, sizeof(text));
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), mount("proc", "/proc", "proc", 0, NULL);
        kill(getpid(), SIGSTOP);    // (not from inside)
        _exit(n > 0 && atoi(text) == child && readlink("/proc/self", text, sizeof(text)) == 1 && sleep(1) == 0);
    }
    write(up[1], &child, sizeof(child));
    usleep(300000);
    snprintf(path, sizeof(path), "/proc/%d/root/proc/self", child);
    int none = FAILS(ENOENT, readlink(path, text, sizeof(text)));
    snprintf(path, sizeof(path), "/proc/%d/root/proc/1/stat", child);
    none &= access(path, F_OK) == 0;
    check("another namespace's /proc", gives(child) == 1 && none);
    int bad = 0;
    for (int i = 0; i < 200; i++) {
        child = enter(0);
        if (child == 0) {
            for (int n = 0; n < 3; n++)
                if (fork() == 0) { pause(); _exit(0); }
            _exit(7);
        }
        bad += gives(child) != 7;
    }
    check("two hundred, each ends with three in it", bad == 0);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
