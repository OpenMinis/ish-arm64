// Entries of /proc and /sys reached by more than one path.
//
// A table of proc entries belongs to one directory, as each entry points to
// its parent (fs/proc.h). /proc/net and /proc/<pid>/net shared one, and so did
// the three directories in /proc/sys/net/ipv6/conf: a program that looked into
// one and then into another ended all of ish with an assertion failure
// (`cat /proc/net/route /proc/self/net/route`; `claude -p` 9 times in 10).
//
// Which directory comes first matters, and the first look is the only one that
// sets the parent, so every mode needs an ish of its own:
//   root-first   /proc/net, then self, pid, another process and a thread
//   pid-first    the other way round
//   concurrent   threads and processes that start on different paths at once
//   tree         every name in /proc and /sys, twice; an open file's path in
//                /proc/self/fd is the path it was opened by. This finds the
//                next table that is shared.
//
// Prints "PASS <mode>", or a line per failure. No output: ish itself ended.
//
// Build: aarch64-linux-musl-gcc -static -O1 -Wall -pthread -o regress_proc_tree regress_proc_tree.c
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static atomic_int *failures; // shared with the child processes
#define FAIL(...) do { atomic_fetch_add(failures, 1); printf("FAIL: " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static const char *net_files[] = {"arp", "dev", "if_inet6", "route", "tcp", "tcp6", "udp",
    "udp6", "unix", "sockstat", "sockstat6", "snmp", "netstat"};
#define NET_FILES (sizeof(net_files) / sizeof(net_files[0]))

// The path of an open file as /proc/self/fd has it: the kernel makes it from
// the entry's parents, so a wrong parent shows here.
static void check_path(int fd, const char *path) {
    char link[64], got[512];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, got, sizeof(got) - 1);
    if (n < 0) {
        FAIL("readlink %s of %s: %s", link, path, strerror(errno));
        return;
    }
    got[n] = '\0';
    if (strcmp(got, path) != 0)
        FAIL("%s is open as %s", path, got);
}

// First line of the file into line, its path checked if it is a real one
static void look(const char *dir, const char *file, char line[256], int real) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    line[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        FAIL("open %s: %s", path, strerror(errno));
        return;
    }
    ssize_t n = read(fd, line, 255);
    if (n < 0)
        FAIL("read %s: %s", path, strerror(errno));
    line[n < 0 ? 0 : n] = '\0';
    line[strcspn(line, "\n")] = '\0';
    if (real)
        check_path(fd, path);
    close(fd);
}

static void net_dir(const char *dir, int real) {
    for (size_t i = 0; i < NET_FILES; i++) {
        char line[256];
        look(dir, net_files[i], line, real);
        // files whose first line is a header, the same through every path
        const char *want = strcmp(net_files[i], "route") == 0 ? "Iface\t" :
            strcmp(net_files[i], "dev") == 0 ? "Inter-|" :
            strcmp(net_files[i], "tcp") == 0 ? "  sl  local_address" : "";
        if (strncmp(line, want, strlen(want)) != 0)
            FAIL("%s/%s starts with \"%s\"", dir, net_files[i], line);
    }
    int n = 0;
    DIR *d = opendir(dir);
    if (d == NULL) {
        FAIL("opendir %s: %s", dir, strerror(errno));
        return;
    }
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        n += e->d_name[0] != '.';
    closedir(d);
    if (n < (int) NET_FILES)
        FAIL("%s lists %d names", dir, n);
}

static void conf_dir(const char *name) {
    char dir[128], line[256];
    snprintf(dir, sizeof(dir), "/proc/sys/net/ipv6/conf/%s", name);
    look(dir, "disable_ipv6", line, 1);
    look(dir, "forwarding", line, 1);
}

static atomic_int helper_tid, helper_stop;
static void *helper(void *arg) {
    helper_tid = (int) syscall(SYS_gettid);
    while (!helper_stop)
        usleep(1000);
    return arg;
}

static void ordered(int root_first) {
    pthread_t t;
    pthread_create(&t, NULL, helper, NULL);
    while (helper_tid == 0)
        usleep(1000);
    pid_t child = fork();
    if (child == 0) {
        for (;;)
            pause();
    }
    char self[64], other[64], thread[64];
    snprintf(self, sizeof(self), "/proc/%d/net", getpid());
    snprintf(other, sizeof(other), "/proc/%d/net", child);
    snprintf(thread, sizeof(thread), "/proc/%d/net", (int) helper_tid);
    struct { const char *dir; int real; } dirs[] = {
        {"/proc/net", 1}, {"/proc/self/net", 0}, {self, 1}, {other, 1}, {thread, 1},
    };
    const char *confs[] = {"all", "default", "lo"};
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 5; i++) {
            int k = root_first ? i : 4 - i;
            net_dir(dirs[k].dir, dirs[k].real);
        }
        for (int i = 0; i < 3; i++)
            conf_dir(confs[root_first ? i : 2 - i]);
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    helper_stop = 1;
    pthread_join(t, NULL);
}

// Everybody waits for go, so that the first looks come at the same time.
struct shared { atomic_int ready, go; };
static struct shared *shared;
#define THREADS 4
#define PROCS 3
#define ROUNDS 25

static void *walker(void *arg) {
    int n = (int) (long) arg;
    char self[64];
    snprintf(self, sizeof(self), "/proc/%d/net", getpid());
    const char *dirs[] = {"/proc/net", self, "/proc/self/net"};
    const char *confs[] = {"all", "default", "lo"};
    atomic_fetch_add(&shared->ready, 1);
    while (!shared->go)
        ;
    for (int i = 0; i < ROUNDS; i++) {
        int k = (n + i) % 3;
        net_dir(dirs[k], k != 2);
        conf_dir(confs[k]);
    }
    return NULL;
}

static void run_walkers(int base) {
    pthread_t t[THREADS];
    for (long i = 0; i < THREADS; i++)
        pthread_create(&t[i], NULL, walker, (void *) (base + i));
    for (int i = 0; i < THREADS; i++)
        pthread_join(t[i], NULL);
}

static void concurrent(void) {
    pid_t pids[PROCS];
    for (int p = 0; p < PROCS; p++) {
        pids[p] = fork();
        if (pids[p] == 0) {
            run_walkers(p);
            _exit(0);
        }
    }
    while (shared->ready < THREADS * PROCS)
        usleep(1000);
    shared->go = 1;
    for (int p = 0; p < PROCS; p++) {
        int st = -1;
        waitpid(pids[p], &st, 0);
        if (st != 0)
            FAIL("process %d ended with 0x%x", p, st);
    }
}

static int names;
static void walk(const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (d == NULL) {
        FAIL("opendir %s: %s", dir, strerror(errno));
        return;
    }
    check_path(dirfd(d), dir);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        // the listing's own descriptor and those opened here come and go
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(path, &st) < 0) {
            if (strstr(path, "/fd") == NULL)
                FAIL("lstat %s: %s", path, strerror(errno));
            continue;
        }
        names++;
        if (S_ISDIR(st.st_mode) && depth < 16) {
            walk(path, depth + 1);
        } else if (S_ISREG(st.st_mode) && (st.st_mode & 0444)) {
            int fd = open(path, O_RDONLY);
            if (fd >= 0) {
                check_path(fd, path);
                close(fd);
            }
        }
    }
    closedir(d);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "tree";
    void *mem = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    failures = mem;
    shared = (void *) ((char *) mem + 64);
    if (strcmp(mode, "root-first") == 0) {
        ordered(1);
    } else if (strcmp(mode, "pid-first") == 0) {
        ordered(0);
    } else if (strcmp(mode, "concurrent") == 0) {
        concurrent();
    } else {
        for (int i = 0; i < 2; i++) {
            walk("/proc", 0);
            walk("/sys", 0);
        }
        printf("%d names\n", names);
        if (names < 500)
            FAIL("only %d names", names);
    }
    if (*failures == 0)
        printf("PASS %s\n", mode);
    return *failures != 0;
}
