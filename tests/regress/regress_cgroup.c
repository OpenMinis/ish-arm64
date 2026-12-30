// Control groups, version 2: the tree and its files, who is in which one, and the
// limits of processes, memory and time. Has to be root.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static char base[128];     // the group all of this is in
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static const char *in(const char *group, const char *file) {
    static char paths[4][256];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, 256, "%s/%s%s%s", base, group, *group ? "/" : "", file);
    return path;
}
static int put(const char *path, const char *text) {
    int f = open(path, O_WRONLY), n = strlen(text);
    if (f < 0)
        return -1;
    int r = write(f, text, n), e = errno;
    close(f);
    errno = e;
    return r == n ? 0 : -1;
}
static int put_n(const char *path, long n) {
    char text[32];
    sprintf(text, "%ld", n);
    return put(path, text);
}
static const char *get(const char *path) {
    static char texts[2][4096];
    static int next;
    char *text = texts[next++ % 2];
    int f = open(path, O_RDONLY), n = 0, r;
    while (f >= 0 && (r = read(f, text + n, 4095 - n)) > 0)
        n += r;
    close(f);
    text[n] = 0;
    return text;
}
static long field(const char *path, const char *name) {
    const char *at = get(path);
    size_t n = strlen(name);
    while (at != NULL && *at != 0) {
        if (strncmp(at, name, n) == 0 && at[n] == ' ')
            return atol(at + n);
        if ((at = strchr(at, '\n')) != NULL)
            at++;
    }
    return -1;
}
// A process that is in the group before it does anything; it does not come back.
static pid_t begin(const char *group) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0 && put(in(group, "cgroup.procs"), "0") != 0)
        _exit(99);
    return child;
}
static int ends(pid_t child) {
    int st = 0;
    while (waitpid(child, &st, 0) == -1 && errno == EINTR);
    return st;
}
static int runs(const char *group, int (*what)(void)) {
    pid_t child = begin(group);
    if (child == 0)
        _exit(what());
    int st = ends(child);
    return st == 1 << 8;
}
static int soon(const char *path, const char *name, long want) {
    for (int i = 0; i < 400; i++) {
        if (field(path, name) == want)
            return 1;
        usleep(5000);
    }
    return 0;
}
static int gone(const char *group) {
    for (int i = 0; i < 400; i++) {
        if (rmdir(in(group, "")) == 0)
            return 1;
        if (errno != EBUSY)
            return 0;
        usleep(5000);
    }
    return 0;
}

static int tree(void) {
    struct statfs fs;
    struct stat st;
    SURE(statfs(base, &fs) == 0 && fs.f_type == 0x63677270);
    SURE(strcmp(get(in("", "cgroup.subtree_control")), "") == 0 && strstr(get(in("", "cgroup.controllers")), "pids") != NULL);
    SURE(mkdir(in("a", ""), 0755) == 0 && access(in("a", "cgroup.procs"), F_OK) == 0 && access(in("a", "cpu.stat"), F_OK) == 0 && access(in("a", "pids.max"), F_OK) != 0);
    SURE(FAILS(EEXIST, mkdir(in("a", ""), 0755)) && FAILS(ENOENT, put(in("a", "cgroup.subtree_control"), "+pids")) && FAILS(EINVAL, put(in("", "cgroup.subtree_control"), "+nothing")));
    SURE(put(in("", "cgroup.subtree_control"), "+pids +memory +cpu") == 0 && strcmp(get(in("a", "pids.max")), "max\n") == 0 && strstr(get(in("", "cgroup.subtree_control")), "memory") != NULL);
    SURE(mkdir(in("a/b", ""), 0755) == 0 && field(in("a", "cgroup.stat"), "nr_descendants") == 1 && FAILS(EBUSY, rmdir(in("a", ""))));
    SURE(put(in("a", "cgroup.subtree_control"), "+pids") == 0 && FAILS(EBUSY, put(in("", "cgroup.subtree_control"), "-pids")) && put(in("a", "cgroup.subtree_control"), "-pids") == 0);
    SURE(put(in("a", "cgroup.max.descendants"), "1") == 0 && FAILS(EAGAIN, mkdir(in("a/c", ""), 0755)) && put(in("a", "cgroup.max.depth"), "0") == 0);
    SURE(rmdir(in("a/b", "")) == 0 && FAILS(EAGAIN, mkdir(in("a/b", ""), 0755)) && put(in("a", "cgroup.max.depth"), "max") == 0);
    SURE(FAILS(ENOTDIR, open(in("a", "cgroup.procs/x"), O_RDONLY)) && unlink(in("a", "cgroup.procs")) == -1 && stat(in("a", "cgroup.procs"), &st) == 0 && (st.st_mode & 0777) == 0644 && stat(in("a", "cgroup.events"), &st) == 0 && (st.st_mode & 0777) == 0444);
    SURE(rmdir(in("a", "")) == 0 && access(in("a", ""), F_OK) != 0);
    return 1;
}
static int members(void) {
    char mine[64], line[256];
    SURE(mkdir(in("a", ""), 0755) == 0);
    pid_t child = begin("a");
    if (child == 0) {
        fork();
        pause();
    }
    SURE(soon(in("a", "cgroup.events"), "populated", 1));
    usleep(50000);
    sprintf(mine, "%d\n", child);
    SURE(strstr(get(in("a", "cgroup.procs")), mine) == get(in("a", "cgroup.procs")) || strstr(get(in("a", "cgroup.procs")), mine) != NULL);
    int count = 0;
    for (const char *at = get(in("a", "cgroup.procs")); *at; at++)
        count += *at == '\n';
    SURE(count == 2);
    snprintf(line, sizeof(line), "/proc/%d/cgroup", child);
    SURE(strncmp(get(line), "0::/", 4) == 0 && strstr(get(line), "/a\n") != NULL);
    SURE(FAILS(EBUSY, rmdir(in("a", ""))) && FAILS(EBUSY, put(in("a", "cgroup.subtree_control"), "+memory")) && put(in("a", "cgroup.subtree_control"), "+pids") == 0 && put(in("a", "cgroup.subtree_control"), "-pids") == 0);
    SURE(FAILS(ESRCH, put(in("a", "cgroup.procs"), "4000000")) && FAILS(EINVAL, put(in("a", "cgroup.procs"), "x")));
    // one that gives controllers to its children has no processes of its own
    SURE(mkdir(in("b", ""), 0755) == 0 && mkdir(in("b/c", ""), 0755) == 0 && put(in("b", "cgroup.subtree_control"), "+memory +pids") == 0 && FAILS(EBUSY, put_n(in("b", "cgroup.procs"), child)) && put_n(in("b/c", "cgroup.procs"), child) == 0);
    SURE(field(in("b/c", "pids.current"), "") == -1 && atoi(get(in("b/c", "pids.current"))) == 1 && atoi(get(in("a", "pids.current"))) == 1);
    SURE(put(in("a", "cgroup.kill"), "1") == 0 && put(in("b", "cgroup.kill"), "1") == 0 && ends(child) == SIGKILL && gone("a") && gone("b/c") && gone("b"));
    return 1;
}
static void *waits(void *arg) { pause(); return NULL; }
static void on_signal(int sig) {}
static int born_in(void) {     // clone3() into a group, and without handlers
    struct { unsigned long long flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; } args = {.flags = 0x300000000ull, .exit_signal = SIGCHLD};
    struct sigaction action;
    SURE(mkdir(in("a", ""), 0755) == 0 && mkdir(in("b", ""), 0755) == 0 && put(in("b", "pids.max"), "0") == 0);
    int folder = open(in("a", ""), O_RDONLY | O_DIRECTORY), full = open(in("b", ""), O_RDONLY | O_DIRECTORY), none = open("/", O_RDONLY | O_DIRECTORY);
    signal(SIGUSR1, on_signal), signal(SIGUSR2, SIG_IGN);
    args.cgroup = none;
    SURE(FAILS(EBADF, syscall(435, &args, sizeof(args))));
    args.cgroup = full;
    SURE(FAILS(EAGAIN, syscall(435, &args, sizeof(args))));
    args.cgroup = folder;
    int child = syscall(435, &args, sizeof(args));
    if (child == 0) {
        sigaction(SIGUSR1, NULL, &action);
        int good = strstr(get("/proc/self/cgroup"), "/a\n") != NULL && action.sa_handler == SIG_DFL;
        sigaction(SIGUSR2, NULL, &action);
        _exit(good && action.sa_handler == SIG_IGN);
    }
    SURE(child > 0 && ends(child) == 1 << 8 && strstr(get("/proc/self/cgroup"), "/a\n") == NULL && gone("a"));
    args.cgroup = folder;
    SURE(FAILS(ENOENT, syscall(435, &args, sizeof(args))) && gone("b"));
    args.flags = 1ull << 40;
    SURE(FAILS(EINVAL, syscall(435, &args, sizeof(args))));
    return 1;
}
static int processes(void) {
    SURE(mkdir(in("p", ""), 0755) == 0 && put(in("p", "pids.max"), "4") == 0 && FAILS(EINVAL, put(in("p", "pids.max"), "-1")));
    pid_t child = begin("p");
    if (child == 0) {
        pthread_t t;
        int threads = 0, good = 1;
        while (threads < 10 && pthread_create(&t, NULL, waits, NULL) == 0)
            threads++;
        good &= threads == 3 && FAILS(EAGAIN, fork());
        good &= put(in("p", "pids.max"), "5") == 0;
        pid_t other = fork();
        if (other == 0)
            _exit(0);
        good &= other > 0;
        waitpid(other, NULL, 0);
        other = fork();     // its number is free again
        if (other == 0)
            _exit(0);
        good &= other > 0;
        waitpid(other, NULL, 0);
        good &= atoi(get(in("p", "pids.current"))) == 4;
        _exit(good);
    }
    SURE(ends(child) == 1 << 8 && field(in("p", "pids.events"), "max") == 2 && atoi(get(in("p", "pids.peak"))) == 5 && atoi(get(in("p", "pids.current"))) == 0 && gone("p"));
    return 1;
}
#define MB (1 << 20)
static int memory(void) {
    int go[2], up[2];
    char byte;
    pipe(go), pipe(up);
    SURE(mkdir(in("m", ""), 0755) == 0 && FAILS(EINVAL, put(in("m", "memory.max"), "x")) && put(in("m", "memory.max"), "64M") == 0 && atol(get(in("m", "memory.max"))) == 64 * MB);
    put(in("m", "memory.swap.max"), "0");
    pid_t child = begin("m");
    if (child == 0) {
        char *room = mmap(NULL, 300 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);     // that is no use yet
        if (room == MAP_FAILED)
            _exit(3);
        memset(room, 1, 30 * MB);
        // what it has in common with a child counts once
        for (int i = 0; i < 2; i++)
            if (fork() == 0) {
                usleep(400000);
                _exit(0);
            }
        usleep(200000);
        write(up[1], "x", 1), read(go[0], &byte, 1);
        while (wait(NULL) > 0);
        munmap(room, 15 * MB);
        write(up[1], "x", 1), read(go[0], &byte, 1);
        for (long at = 0; at < 250 * MB; at += 4096) {
            room[at + 40 * MB] = 1;
            if (at % (10 * MB) == 0)
                usleep(20000), free(malloc(1 * MB));
        }
        sleep(3);
        _exit(4);
    }
    read(up[0], &byte, 1);
    long much = atol(get(in("m", "memory.current")));
    write(go[1], "x", 1), read(up[0], &byte, 1);
    usleep(300000);
    long less = atol(get(in("m", "memory.current")));
    if (much < 30 * MB || much > 40 * MB || less > much - 12 * MB || less < 14 * MB)
        printf("  %ld, then %ld\n", much, less);
    SURE(much >= 30 * MB && much < 40 * MB && less < much - 12 * MB && less >= 14 * MB);
    write(go[1], "x", 1);
    int st = ends(child);
    if (st != SIGKILL)
        printf("  it ended with %x\n", st);
    SURE(st == SIGKILL && field(in("m", "memory.events"), "oom_kill") == 1 && field(in("m", "memory.events"), "oom") >= 1);
    SURE(atol(get(in("m", "memory.peak"))) >= 40 * MB && put(in("m", "memory.max"), "max") == 0 && strcmp(get(in("m", "memory.max")), "max\n") == 0 && gone("m"));
    return 1;
}
static double used(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void burn(double seconds) {     // of the processor, however busy it is
    volatile unsigned x = 0;
    while (used() < seconds)
        for (int i = 0; i < 20000; i++)
            x += i;
}
static int cpu_time(void) {
    SURE(mkdir(in("c", ""), 0755) == 0 && strcmp(get(in("c", "cpu.max")), "max 100000\n") == 0 && atoi(get(in("c", "cpu.weight"))) == 100);
    SURE(FAILS(EINVAL, put(in("c", "cpu.max"), "10 100000")) && FAILS(ERANGE, put(in("c", "cpu.weight"), "0")) && put(in("c", "cpu.weight"), "50") == 0);
    pid_t child = begin("c");
    if (child == 0)
        burn(0.2), _exit(0);
    ends(child);
    long first = field(in("c", "cpu.stat"), "usage_usec");
    SURE(put(in("c", "cpu.max"), "20000 100000") == 0 && strcmp(get(in("c", "cpu.max")), "20000 100000\n") == 0);
    double began = now();
    if ((child = begin("c")) == 0)
        burn(0.3), _exit(0);
    ends(child);
    double took = now() - began;
    long then = field(in("c", "cpu.stat"), "usage_usec") - first;
    if (first < 190000 || first > 300000 || then < 290000 || then > 400000 || took < 1)
        printf("  %ld us, then with a fifth %ld us in %.2f s\n", first, then, took);
    SURE(first >= 190000 && first <= 300000 && then >= 290000 && then <= 400000 && took >= 1);
    // (on a host that is so busy that it got no more anyway there was little to hold back)
    SURE(took > 1.8 || (field(in("c", "cpu.stat"), "nr_throttled") > 2 && field(in("c", "cpu.stat"), "throttled_usec") > 100000));
    SURE(gone("c"));
    return 1;
}
static int freezing(void) {
    volatile long *count = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    SURE(mkdir(in("f", ""), 0755) == 0);
    pid_t child = begin("f");
    if (child == 0) {
        if (fork() == 0)
            for (;;) pause();
        for (;;) count[0]++;
    }
    usleep(100000);
    SURE(count[0] > 0 && field(in("f", "cgroup.events"), "frozen") == 0);
    int f = open(in("f", "cgroup.events"), O_RDONLY);
    char buf[256];
    read(f, buf, sizeof(buf));
    struct pollfd p = {.fd = f, .events = POLLPRI};
    SURE(poll(&p, 1, 0) == 0 && put(in("f", "cgroup.freeze"), "1") == 0 && poll(&p, 1, 3000) == 1 && p.revents & POLLPRI && soon(in("f", "cgroup.events"), "frozen", 1));
    long before = count[0];
    usleep(200000);
    SURE(count[0] == before && put(in("f", "cgroup.freeze"), "0") == 0 && soon(in("f", "cgroup.events"), "frozen", 0));
    usleep(200000);
    SURE(count[0] > before && put(in("f", "cgroup.freeze"), "1") == 0 && soon(in("f", "cgroup.events"), "frozen", 1));
    SURE(put(in("f", "cgroup.kill"), "1") == 0 && ends(child) == SIGKILL && soon(in("f", "cgroup.events"), "populated", 0) && gone("f"));
    lseek(f, 0, SEEK_SET);
    SURE(FAILS(ENODEV, read(f, buf, sizeof(buf))));
    return 1;
}
static int events(void) {
    SURE(mkdir(in("e", ""), 0755) == 0);
    int i = inotify_init1(IN_NONBLOCK), w = inotify_add_watch(i, in("e", "cgroup.events"), IN_MODIFY);
    struct inotify_event got[16];
    SURE(w >= 0 && field(in("e", "cgroup.events"), "populated") == 0);
    pid_t child = begin("e");
    if (child == 0)
        pause();
    struct pollfd p = {.fd = i, .events = POLLIN};
    SURE(poll(&p, 1, 3000) == 1 && read(i, got, sizeof(got)) > 0 && got[0].wd == w && got[0].mask & IN_MODIFY && field(in("e", "cgroup.events"), "populated") == 1);
    kill(child, SIGKILL);
    SURE(poll(&p, 1, 3000) == 1 && ends(child) == SIGKILL && soon(in("e", "cgroup.events"), "populated", 0) && gone("e"));
    return 1;
}
static char outside[64];
static int in_a_namespace(void) {
    SURE(strstr(get("/proc/self/cgroup"), "/n/in\n") != NULL && unshare(CLONE_NEWCGROUP | CLONE_NEWNS) == 0);
    SURE(strcmp(get("/proc/self/cgroup"), "0::/\n") == 0 && strncmp(get(outside), "0::/..", 6) == 0);
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    SURE(mount("cgroup2", "/mnt", "cgroup2", 0, NULL) == 0 && access("/mnt/cgroup.events", F_OK) == 0 && atoi(get("/mnt/cgroup.procs")) == getpid());
    SURE(mkdir("/mnt/x", 0755) == 0 && access(in("n/in/x", ""), F_OK) == 0 && put("/mnt/x/cgroup.procs", "0") == 0 && strcmp(get("/proc/self/cgroup"), "0::/x\n") == 0 && put("/mnt/cgroup.procs", "0") == 0 && rmdir("/mnt/x") == 0);
    return 1;
}
static int namespaces(void) {
    sprintf(outside, "/proc/%d/cgroup", getpid());
    SURE(mkdir(in("n", ""), 0755) == 0 && mkdir(in("n/in", ""), 0755) == 0);
    SURE(runs("n/in", in_a_namespace) && gone("n/in") && gone("n"));
    return 1;
}
static int as_a_user(void) {
    setgroups(0, NULL), setresgid(1000, 1000, 1000), setresuid(1000, 1000, 1000);
    SURE(FAILS(EACCES, put(in("u", "pids.max"), "3")) && FAILS(EACCES, mkdir(in("x", ""), 0755)));
    SURE(mkdir(in("u/a", ""), 0755) == 0 && mkdir(in("u/b", ""), 0755) == 0 && put(in("u/a", "cgroup.procs"), "0") == 0 && put(in("u", "cgroup.subtree_control"), "+pids") == 0 && put(in("u/a", "pids.max"), "10") == 0);
    SURE(put(in("u/b", "cgroup.procs"), "0") == 0 && rmdir(in("u/a", "")) == 0);
    SURE(FAILS(EACCES, put(in("other", "cgroup.procs"), "0")));      // out of what was given
    return 1;
}
static int given_away(void) {  // to a user, with what is below
    SURE(mkdir(in("u", ""), 0755) == 0 && chown(in("u", ""), 1000, 1000) == 0 && chown(in("u", "cgroup.procs"), 1000, 1000) == 0 && chown(in("u", "cgroup.subtree_control"), 1000, 1000) == 0);
    SURE(mkdir(in("other", ""), 0755) == 0 && chmod(in("other", "cgroup.procs"), 0666) == 0);
    SURE(runs("u", as_a_user) && gone("u/b") && gone("u") && gone("other"));
    return 1;
}
// Whatever went wrong: nobody stays, and no group.
static void clear(const char *group) {
    static const char *const all[] = {"a/b", "a", "b/c", "b", "p", "m", "c", "f", "e", "n/in/x", "n/in", "n", "u/a", "u/b", "u", "other"};
    (void) group;
    put(in("", "cgroup.kill"), "1");
    usleep(300000);
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++)
        rmdir(in(all[i], ""));
}
static void too_long(int sig) {
    static const char text[] = "it took too long\n";
    write(1, text, sizeof(text) - 1);
    put(in("", "cgroup.freeze"), "0"), clear("");
    rmdir(base);
    _exit(1);
}

int main(void) {
    setbuf(stdout, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, too_long);
    alarm(45);
    const char *root = "/sys/fs/cgroup";
    struct statfs fs;
    if ((statfs(root, &fs) != 0 || fs.f_type != 0x63677270) && mount("cgroup2", root, "cgroup2", 0, NULL) != 0)
        return printf("cannot mount: %s\n", strerror(errno)), 1;
    char control[128];
    snprintf(control, sizeof(control), "%s/cgroup.subtree_control", root);
    if (strstr(get(control), "memory") == NULL || strstr(get(control), "pids") == NULL || strstr(get(control), "cpu") == NULL)
        put(control, "+cpu +memory +pids");
    snprintf(base, sizeof(base), "%s/regress.%d", root, getpid());
    if (mkdir(base, 0755) != 0)
        return printf("cannot make %s: %s\n", base, strerror(errno)), 1;
    check("the tree and its files", tree());
    check("who is in it", members());
    check("born in one", born_in());
    check("pids", processes());
    check("memory", memory());
    check("CPU time", cpu_time());
    check("freeze", freezing());
    check("events by inotify", events());
    check("its namespace", namespaces());
    check("given to a user", given_away());
    if (failed)
        clear("");
    if (rmdir(base) != 0)
        printf("%s stays: %s\n", base, strerror(errno));
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
