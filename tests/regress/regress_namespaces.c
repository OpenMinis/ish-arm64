// Namespaces: unshare(), setns(), clone() with CLONE_NEW..., and their files in
// /proc/<pid>/ns. Of the kinds the host name (UTS) and System V's shared memory
// (IPC); each of the others has a test of its own.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
// In a process of its own: whether it says 1.
static int apart(int (*what)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0)
        _exit(what());
    int st = 0;
    return waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 1;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))

static char *of(const char *who, const char *kind) {
    static char texts[4][64];
    static int next;
    char path[64], *text = texts[next++ % 4];
    snprintf(path, sizeof(path), "/proc/%s/ns/%s", who, kind);
    ssize_t n = readlink(path, text, sizeof(texts[0]) - 1);
    text[n < 0 ? 0 : n] = '\0';
    return text;
}
static char *host(void) {
    static struct utsname names;
    uname(&names);
    return names.nodename;
}

static char before[70];
static int own_name(void) {
    char was[64];
    strcpy(was, of("self", "uts"));
    if (unshare(CLONE_NEWUTS) != 0 || strcmp(host(), before) != 0 || strcmp(was, of("self", "uts")) == 0)
        return 2;
    if (sethostname("elsewhere", 9) != 0 || setdomainname("domain", 6) != 0 || strcmp(host(), "elsewhere") != 0)
        return 3;
    struct utsname names;
    uname(&names);
    char text[80] = "";
    int f = open("/proc/sys/kernel/hostname", O_RDONLY);
    read(f, text, sizeof(text) - 1);
    return strcmp(names.domainname, "domain") == 0 && strcmp(text, "elsewhere\n") == 0;
}
static int name_goes_to_children(void) {
    unshare(CLONE_NEWUTS), sethostname("parent", 6);
    pid_t child = fork();
    if (child == 0) {
        int same = strcmp(host(), "parent") == 0;
        sethostname("child", 5);
        _exit(same);
    }
    int st;
    waitpid(child, &st, 0);
    return WEXITSTATUS(st) == 1 && strcmp(host(), "child") == 0;
}
static int name_lengths(void) {
    char longest[70];
    memset(longest, 'n', sizeof(longest));
    unshare(CLONE_NEWUTS);
    return sethostname(longest, 64) == 0 && strlen(host()) == 64 && FAILS(EINVAL, sethostname(longest, 65)) && FAILS(EINVAL, syscall(SYS_sethostname, longest, -1)) &&
           FAILS(EFAULT, syscall(SYS_sethostname, 8, 5)) && strlen(host()) == 64;
}
static int joins(void) {
    int go[2], back[2];
    char byte;
    pipe(go), pipe(back);
    pid_t other = fork();
    if (other == 0) {
        unshare(CLONE_NEWUTS | CLONE_NEWIPC), sethostname("other", 5);
        write(back[1], "x", 1), read(go[0], &byte, 1);
        _exit(0);
    }
    read(back[0], &byte, 1);
    char path[64], who[16];
    snprintf(who, sizeof(who), "%d", other);
    snprintf(path, sizeof(path), "/proc/%d/ns/uts", other);
    int f = open(path, O_RDONLY | O_CLOEXEC), mine = open("/proc/self/ns/uts", O_RDONLY);
    int wrong = FAILS(EINVAL, setns(f, CLONE_NEWIPC)) && FAILS(EBADF, setns(-1, 0)) && FAILS(EINVAL, setns(go[0], 0));
    int there = setns(f, CLONE_NEWUTS) == 0 && strcmp(host(), "other") == 0 && strcmp(of("self", "uts"), of(who, "uts")) == 0 && strcmp(of("self", "ipc"), of(who, "ipc")) != 0;
    write(go[1], "x", 1);
    waitpid(other, NULL, 0);
    int stays = strcmp(host(), "other") == 0;   // its process is gone
    int home = setns(mine, 0) == 0 && strcmp(host(), before) == 0;
    int again = setns(f, 0) == 0 && strcmp(host(), "other") == 0;    // the file kept it
    return wrong && there && stays && home && again;
}
static int files(void) {
    struct stat link, st, fst;
    struct statfs fs;
    unsigned number = 0;
    int f = open("/proc/self/ns/uts", O_RDONLY);
    sscanf(of("self", "uts"), "uts:[%u]", &number);
    char path[64], text[64] = "";
    snprintf(path, sizeof(path), "/proc/self/fd/%d", f);
    readlink(path, text, sizeof(text) - 1);
    return lstat("/proc/self/ns/uts", &link) == 0 && S_ISLNK(link.st_mode) && stat("/proc/self/ns/uts", &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == number &&
           fstat(f, &fst) == 0 && fst.st_ino == number && fst.st_dev == st.st_dev && fstatfs(f, &fs) == 0 && fs.f_type == 0x6e736673 &&
           strcmp(text, of("self", "uts")) == 0 && ioctl(f, 0xb703 /* NS_GET_NSTYPE */) == CLONE_NEWUTS;
}
static int not_root(void) {
    int f = open("/proc/self/ns/uts", O_RDONLY);
    setresuid(65534, 65534, 65534);
    return FAILS(EPERM, unshare(CLONE_NEWUTS)) && FAILS(EPERM, unshare(CLONE_NEWIPC)) && FAILS(EPERM, setns(f, 0)) && FAILS(EPERM, sethostname("x", 1)) &&
           FAILS(EPERM, syscall(SYS_clone, SIGCHLD | CLONE_NEWUTS, 0, 0, 0, 0));
}
static int by_clone(void) {
    char was[64];
    strcpy(was, of("self", "uts"));
    pid_t child = syscall(SYS_clone, SIGCHLD | CLONE_NEWUTS | CLONE_NEWIPC, 0, 0, 0, 0);
    if (child == 0)
        _exit(sethostname("cloned", 6) == 0 && strcmp(was, of("self", "uts")) != 0);
    int st;
    waitpid(child, &st, 0);
    return child > 0 && WEXITSTATUS(st) == 1 && strcmp(host(), before) == 0;
}
static int memory(void) {
    int id = shmget(0x1234567, 4096, IPC_CREAT | 0600);
    char *here = shmat(id, NULL, 0);
    strcpy(here, "seen");
    if (unshare(CLONE_NEWIPC) != 0)
        return 2;
    struct shmid_ds ds;
    int hidden = FAILS(ENOENT, shmget(0x1234567, 0, 0)) && FAILS(EINVAL, shmctl(id + 1000, IPC_STAT, &ds));
    int own = shmget(0x1234567, 8192, IPC_CREAT | IPC_EXCL | 0600);
    char *there = shmat(own, NULL, 0);
    int works = own >= 0 && there != (void *) -1 && there[0] == 0 && strcmp(here, "seen") == 0;
    shmdt(here);
    // and what its processes leave behind goes with it
    return hidden && works;
}

static void *waits(void *arg) { pause(); return arg; }
static int with_threads(void) {
    pthread_t t;
    pthread_create(&t, NULL, waits, NULL);
    return FAILS(EINVAL, unshare(CLONE_THREAD)) && FAILS(EINVAL, unshare(CLONE_VM)) && unshare(CLONE_NEWUTS) == 0;
}
static void *goes(void *arg) {
    unshare(CLONE_NEWUTS), sethostname("thread", 6);
    strcpy(arg, host());
    return NULL;
}
static int one_thread(void) {
    char theirs[70];
    pthread_t t;
    pthread_create(&t, NULL, goes, theirs);
    pthread_join(t, NULL);
    return strcmp(theirs, "thread") == 0 && strcmp(host(), before) == 0;
}
static int leaves(void *arg) {
    if (unshare(CLONE_FS | CLONE_FILES) != 0)
        return 1;
    chdir("/proc");
    close(*(int *) arg);
    return 7;
}
static int cwd_of_its_own(void) {
    // from a process that shares both with it
    static char stack[65536] __attribute__((aligned(16)));
    chdir("/");
    int f = dup(0), st = 0;
    pid_t child = clone(leaves, stack + sizeof(stack), SIGCHLD | CLONE_FS | CLONE_FILES | CLONE_VM | CLONE_VFORK, &f);
    waitpid(child, &st, 0);
    char cwd[64];
    return WEXITSTATUS(st) == 7 && strcmp(getcwd(cwd, sizeof(cwd)), "/") == 0 && fcntl(f, F_GETFD) != -1;
}
static int nonsense(void) {
    return FAILS(EINVAL, unshare(1)) && FAILS(EINVAL, unshare(CLONE_SETTLS)) && unshare(0) == 0 && unshare(CLONE_FILES | CLONE_FS | CLONE_SYSVSEM) == 0;
}

int main(void) {
    alarm(60);
    strcpy(before, host());
    check("a host name of one's own", apart(own_name));
    check("it is still the old one outside", strcmp(host(), before) == 0);
    check("a child has its parent's", apart(name_goes_to_children));
    check("names of 64 bytes and of more", apart(name_lengths));
    check("setns() to another process's, which stays with its file", apart(joins));
    check("the files in /proc/self/ns", apart(files));
    check("only root", apart(not_root));
    check("clone() with CLONE_NEWUTS and CLONE_NEWIPC", apart(by_clone));
    check("shared memory by namespace", apart(memory));
    shmctl(shmget(0x1234567, 0, 0), IPC_RMID, NULL);
    check("a process with threads", apart(with_threads));
    check("a thread for itself", apart(one_thread));
    check("unshare() of folder and descriptors", apart(cwd_of_its_own));
    check("flags that are none", apart(nonsense));
    // many come and go
    int bad = 0;
    for (int i = 0; i < 300; i++)
        bad += !apart(by_clone);
    check("three hundred of them", bad == 0);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
