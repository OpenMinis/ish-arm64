// Users and groups by namespace (CLONE_NEWUSER): somebody who is not root is it
// in one of their own, over what belongs to that, and over nothing else.
// Run as root: it becomes a plain user by itself.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static char base[64];
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)); fflush(stdout); return 0; } } while (0)
#define NS_GET_USERNS 0xb701
#define NS_GET_PARENT 0xb702
#define NS_GET_OWNER_UID 0xb704

static int gives(pid_t child) {
    int st = 0;
    pid_t which;
    while ((which = waitpid(child, &st, 0)) == -1 && errno == EINTR);
    return which == child && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static void plain(void) {
    setgroups(1, (gid_t[]) {500}), setresgid(1000, 1000, 1000), setresuid(1000, 1000, 1000);
    prctl(PR_SET_DUMPABLE, 1);
}
static int as_user(int (*what)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        plain();
        _exit(what());
    }
    return gives(child) == 1;
}
static int as_root(int (*what)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0)
        _exit(what());
    return gives(child) == 1;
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
static const char *get(const char *path) {
    static char text[512];
    int f = open(path, O_RDONLY), n = 0, r;
    while (f >= 0 && (r = read(f, text + n, sizeof(text) - 1 - n)) > 0)
        n += r;
    close(f);
    text[n] = 0;
    return text;
}
static unsigned caps(void) {
    unsigned header[2] = {0x20080522}, data[6] = {0};
    syscall(SYS_capget, header, data);
    return data[0];
}
static int owner(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int) st.st_uid : -1;
}
// Into a new one, as its root and nobody else.
static int own(int flags) {
    char map[32];
    int uid = geteuid(), gid = getegid();
    if (unshare(CLONE_NEWUSER | flags) != 0)
        return -1;
    sprintf(map, "0 %d 1", uid);
    if (put("/proc/self/uid_map", map) != 0 || put("/proc/self/setgroups", "deny") != 0)
        return -1;
    sprintf(map, "0 %d 1", gid);
    return put("/proc/self/gid_map", map);
}

static int maps(void) {
    int before = open("mine", O_RDWR);
    SURE(geteuid() == 1000 && caps() == 0 && FAILS(EPERM, unshare(CLONE_NEWUTS)));
    SURE(unshare(CLONE_NEWUSER) == 0 && getuid() == 65534 && getgid() == 65534 && caps() != 0);
    SURE(strcmp(get("/proc/self/uid_map"), "") == 0 && strcmp(get("/proc/self/setgroups"), "allow\n") == 0);
    SURE(FAILS(EINVAL, setuid(1000)) && FAILS(EPERM, setgroups(0, NULL)));
    SURE(FAILS(EPERM, put("/proc/self/uid_map", "0 0 1")) && FAILS(EPERM, put("/proc/self/uid_map", "0 1000 2")) && FAILS(EPERM, put("/proc/self/uid_map", "0 2000 1")));
    SURE(FAILS(EINVAL, put("/proc/self/uid_map", "0 1000")) && FAILS(EINVAL, put("/proc/self/uid_map", "0 1000 0")) && FAILS(EINVAL, put("/proc/self/uid_map", "x")));
    SURE(put("/proc/self/uid_map", "0 1000 1\n") == 0 && getuid() == 0 && geteuid() == 0 && getgid() == 65534);
    SURE(FAILS(EPERM, put("/proc/self/uid_map", "0 1000 1")));
    SURE(FAILS(EPERM, put("/proc/self/gid_map", "7 1000 1")) && put("/proc/self/setgroups", "deny") == 0 && put("/proc/self/gid_map", "7 1000 1") == 0);
    SURE(getgid() == 7 && FAILS(EPERM, setgroups(0, NULL)) && FAILS(EPERM, put("/proc/self/setgroups", "allow")));
    gid_t groups[4];
    SURE(getgroups(4, groups) == 1 && groups[0] == 65534);
    SURE(strcmp(get("/proc/self/uid_map"), "         0       1000          1\n") == 0 && strcmp(get("/proc/self/gid_map"), "         7       1000          1\n") == 0);
    SURE(owner("mine") == 0 && owner("roots") == 65534 && strstr(get("/proc/self/status"), "\nUid:\t0\t0\t0\t0\n") != NULL);
    SURE(fchmod(before, 0600) == 0 && chown("mine", 0, 7) == 0 && FAILS(EINVAL, chown("mine", 5, -1)) && FAILS(EINVAL, chown("mine", -1, 5)));
    SURE(setresuid(0, 0, 0) == 0 && FAILS(EINVAL, setresuid(0, 5, 0)) && getauxval(AT_UID) == 0);
    int f = open("mydir/made", O_CREAT | O_WRONLY, 0600);
    struct stat st;
    SURE(f >= 0 && fstat(f, &st) == 0 && st.st_uid == 0 && st.st_gid == 7 && unlink("mydir/made") == 0);
    return 1;
}
static int not_over_others(void) {
    int outside = getppid();
    SURE(own(0) == 0);
    SURE(FAILS(EACCES, open("secret", O_RDONLY)) && FAILS(EACCES, open("roots", O_WRONLY)) && FAILS(EPERM, chmod("roots", 0777)) && FAILS(EPERM, chown("roots", 0, 0)));
    SURE(FAILS(EACCES, unlink("secret")) && FAILS(EACCES, mkdir("dir/x", 0700)) && FAILS(EACCES, chdir("closed")));
    SURE(FAILS(EPERM, kill(outside, 0)) && FAILS(EPERM, mknod("mydir/dev", S_IFCHR | 0600, 0x103)));
    SURE(FAILS(EPERM, sethostname("x", 1)) && FAILS(EPERM, mount("x", "/mnt", "tmpfs", 0, NULL)) && FAILS(EPERM, syscall(SYS_reboot, 0xfee1dead, 672274793, 0, 0)));
    SURE(FAILS(EPERM, setns(open("/proc/self/ns/uts", O_RDONLY), 0)));
    struct timespec now = {1};
    SURE(FAILS(EPERM, clock_settime(CLOCK_REALTIME, &now)) && FAILS(EACCES, setpriority(PRIO_PROCESS, 0, -5)));
    SURE(chroot("mydir") == 0 && FAILS(EPERM, unshare(CLONE_NEWUSER)));
    return 1;
}
static int with_all_others(void) {
    pid_t child = syscall(SYS_clone, SIGCHLD | CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNET, 0, 0, 0, 0);
    if (child != 0)
        return gives(child);
    SURE(getpid() == 1 && put("/proc/self/uid_map", "0 1000 1") == 0 && put("/proc/self/setgroups", "deny") == 0 && put("/proc/self/gid_map", "0 1000 1") == 0);
    SURE(sethostname("inside", 6) == 0);
    char name[65];
    SURE(gethostname(name, sizeof(name)) == 0 && strcmp(name, "inside") == 0);
    SURE(mount("proc", "/proc", "proc", 0, NULL) == 0 && strcmp(get("/proc/1/uid_map"), "         0       1000          1\n") == 0 && access("/proc/2", F_OK) != 0);
    SURE(FAILS(EINVAL, mount("x", "mydir", "tmpfs", 0, "uid=5")) && mount("x", "mydir", "tmpfs", 0, "uid=0,mode=0755") == 0 && mkdir("mydir/a", 0755) == 0 && owner("mydir") == 0 && owner("mydir/a") == 0);
    SURE(mount("mydir", "/mnt", NULL, MS_BIND, NULL) == 0 && access("/mnt/a", F_OK) == 0 && umount("/mnt") == 0);
    SURE(FAILS(EPERM, mknod("mydir/dev", S_IFCHR | 0600, 0x103)) && mount(NULL, "mydir", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0 && FAILS(EROFS, mkdir("mydir/b", 0755)) && mount(NULL, "mydir", NULL, MS_REMOUNT, NULL) == 0);
    struct ifreq req = {.ifr_name = "lo", .ifr_flags = IFF_UP};
    SURE(ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &req) == 0);
    SURE(FAILS(EPERM, mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL)));
    // an unprivileged one that did not make its processes' namespace does not get to see them
    pid_t inner = fork();
    if (inner == 0) {
        SURE(unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0 && FAILS(EPERM, mount("proc", "/mnt", "proc", 0, NULL)));
        return 1;
    }
    SURE(gives(inner) == 1);
    return 1;
}
static int locked(void) {      // as root, who mounts, and then as a user
    SURE(unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0);
    SURE(mount("x", "dir", "tmpfs", MS_RDONLY | MS_NOSUID, NULL) == 0 && mount("y", "dir2", "tmpfs", 0, NULL) == 0 && mkdir("dir2/under", 0755) == 0 && mkdir("dir2/under/hidden", 0755) == 0 && mount("z", "dir2/under", "tmpfs", 0, NULL) == 0);
    pid_t child = fork();
    if (child == 0) {
        plain();
        SURE(own(CLONE_NEWNS) == 0);
        SURE(FAILS(EINVAL, umount("dir2/under")) && FAILS(EINVAL, umount2("dir2/under", MNT_DETACH)) && FAILS(EINVAL, umount("dir")));
        SURE(FAILS(EPERM, mount(NULL, "dir", NULL, MS_REMOUNT | MS_BIND, NULL)) && FAILS(EPERM, mount(NULL, "dir", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL)) && mount(NULL, "dir", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NOEXEC, NULL) == 0);
        SURE(FAILS(EINVAL, mount("dir2", "mydir", NULL, MS_BIND, NULL)) && mount("dir2", "mydir", NULL, MS_BIND | MS_REC, NULL) == 0 && access("mydir/under/hidden", F_OK) != 0 && FAILS(EINVAL, umount("mydir/under")));
        SURE(FAILS(EINVAL, mount("dir2/under", "dir3", NULL, MS_MOVE, NULL)));
        SURE(umount2("mydir", MNT_DETACH) == 0);
        // the usual way of a container: a root of one's own, and all of the old one goes
        SURE(mount("root", "mydir", "tmpfs", 0, NULL) == 0 && mkdir("mydir/old", 0700) == 0 && chdir("mydir") == 0 && syscall(SYS_pivot_root, ".", "old") == 0 && chdir("/") == 0);
        SURE(umount2("/old", MNT_DETACH) == 0 && rmdir("/old") == 0);
        SURE(mkdir("/new", 0755) == 0 && access("/tmp", F_OK) != 0);
        return 1;
    }
    SURE(gives(child) == 1);
    return 1;
}
static int many_users(void) {  // root writes the maps, as newuidmap does
    int go[2], up[2], pair[2];
    char path[64], byte;
    pipe(go), pipe(up), socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    pid_t child = fork();
    if (child == 0) {
        plain();
        unshare(CLONE_NEWUSER), write(up[1], "x", 1), read(go[0], &byte, 1);
        SURE(setresgid(0, 0, 0) == 0 && setresuid(0, 0, 0) == 0 && getuid() == 0 && setgroups(2, (gid_t[]) {5, 6}) == 0);
        SURE(strcmp(get("/proc/self/uid_map"), "         0     100000       1000\n      1000       1000          1\n      1001     101001      64535\n") == 0);
        chdir("mydir");
        int f = open("theirs", O_CREAT | O_WRONLY, 0666);
        SURE(fchown(f, 33, 44) == 0 && owner("theirs") == 33 && FAILS(EINVAL, fchown(f, 70000, -1)));
        pid_t other = fork();
        if (other == 0) {
            setresgid(44, 44, 44), setresuid(33, 33, 33);
            SURE(caps() == 0 && getuid() == 33 && FAILS(EPERM, setuid(0)));
            write(up[1], "y", 1);
            pause();
        }
        read(go[0], &byte, 1);
        SURE(kill(other, SIGKILL) == 0 && waitpid(other, NULL, 0) == other);
        SURE(setresuid(1000, 1000, 1000) == 0 && getuid() == 1000 && caps() == 0 && owner("../mine") == 1000);
        return 1;
    }
    read(up[0], &byte, 1);
    sprintf(path, "/proc/%d/uid_map", child);
    SURE(FAILS(EINVAL, put(path, "0 100000 1000\n5 200000 1\n")) && FAILS(EINVAL, put(path, "0 100000 1000\n1000 100999 1\n")) && FAILS(EINVAL, put(path, "0 4294967295 1\n")));
    SURE(put(path, "0 100000 1000\n1000 1000 1\n1001 101001 64535\n") == 0);
    sprintf(path, "/proc/%d/gid_map", child);
    SURE(put(path, "0 100000 65536\n") == 0);
    write(go[1], "x", 1), read(up[0], &byte, 1);
    SURE(owner("mydir/theirs") == 100033);
    sprintf(path, "/proc/%d/uid_map", child);
    SURE(strncmp(get(path), "         0     100000       1000\n", 33) == 0);
    write(go[1], "x", 1);
    SURE(gives(child) == 1 && unlink("mydir/theirs") == 0);
    return 1;
}
static volatile sig_atomic_t from;
static void takes(int sig, siginfo_t *info, void *context) { from = info->si_uid + 1; }
static int across(void) {      // what one gets to know of the other's number
    int pair[2], up[2], on = 1;
    char byte;
    struct sigaction act = {.sa_sigaction = takes, .sa_flags = SA_SIGINFO};
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair), pipe(up);
    setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
    sigaction(SIGUSR1, &act, NULL);
    pid_t child = fork();
    if (child == 0) {
        SURE(own(0) == 0);
        struct ucred cred;
        socklen_t n = sizeof(cred);
        SURE(getsockopt(pair[1], SOL_SOCKET, SO_PEERCRED, &cred, &n) == 0 && cred.uid == 0 && cred.gid == 0);
        write(pair[1], "x", 1), kill(getppid(), SIGUSR1);
        while (!from)
            usleep(1000);
        SURE(from == 1);       // it was 1000, who is 0 here
        return 1;
    }
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr c; char room[CMSG_SPACE(sizeof(struct ucred))]; } u;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof(u)};
    ssize_t r;
    while ((r = recvmsg(pair[0], &msg, 0)) == -1 && errno == EINTR);
    struct ucred cred;
    SURE(r == 1 && CMSG_FIRSTHDR(&msg) != NULL);
    memcpy(&cred, CMSG_DATA(CMSG_FIRSTHDR(&msg)), sizeof(cred));
    SURE(cred.uid == 1000 && cred.gid == 1000);
    while (!from)
        usleep(1000);
    SURE(from == 1001);
    kill(child, SIGUSR1);
    siginfo_t info;
    while (waitid(P_PID, child, &info, WEXITED) == -1 && errno == EINTR);
    SURE(info.si_status == 1 && info.si_uid == 1000);
    return 1;
}
static int runs(const char *map) {     // a set-user-ID program of root's in there: euid * 2 + whether it has rights
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        plain();
        unshare(CLONE_NEWUSER);
        if (map != NULL && put("/proc/self/uid_map", map) != 0)
            _exit(99);
        execl("suid", "suid", "ids", NULL);
        _exit(98);
    }
    return gives(child);
}
static int programs(void) {
    SURE(runs("0 1000 1") == 1);        // root in there: stays so
    SURE(runs("5 1000 1") == 10);       // another number: only until here
    SURE(runs(NULL) == 200);            // none
    return 1;
}
static void *waits(void *arg) { pause(); return NULL; }
static int files(void) {
    int first = open("/proc/self/ns/user", O_RDONLY);
    char byte;
    int go[2], up[2];
    pipe(go), pipe(up);
    SURE(FAILS(EINVAL, setns(first, CLONE_NEWUSER)) && FAILS(EPERM, ioctl(first, NS_GET_PARENT)));
    pid_t child = fork();
    if (child == 0) {
        SURE(own(CLONE_NEWUTS) == 0);
        write(up[1], "x", 1), read(go[0], &byte, 1);
        SURE(FAILS(EPERM, setns(first, 0)));   // not back out
        return 1;
    }
    read(up[0], &byte, 1);
    char path[64], a[64] = "", b[64] = "";
    sprintf(path, "/proc/%d/ns/user", child);
    int user = open(path, O_RDONLY);
    sprintf(path, "/proc/%d/ns/uts", child);
    int uts = open(path, O_RDONLY), of = ioctl(uts, NS_GET_USERNS), around = ioctl(user, NS_GET_PARENT);
    unsigned uid = 0;
    struct stat s1, s2;
    SURE(user >= 0 && of >= 0 && around >= 0 && fstat(user, &s1) == 0 && fstat(of, &s2) == 0 && s1.st_ino == s2.st_ino);
    SURE(fstat(first, &s1) == 0 && fstat(around, &s2) == 0 && s1.st_ino == s2.st_ino);
    SURE(ioctl(user, NS_GET_OWNER_UID, &uid) == 0 && uid == 1000 && FAILS(EINVAL, ioctl(uts, NS_GET_OWNER_UID, &uid)) && FAILS(EINVAL, ioctl(uts, NS_GET_PARENT)));
    SURE(FAILS(EPERM, setns(uts, 0)));         // first into the one it belongs to
    pthread_t t;
    pid_t joins = fork();
    if (joins == 0) {
        pthread_create(&t, NULL, waits, NULL);
        SURE(FAILS(EINVAL, setns(user, 0)) && FAILS(EINVAL, unshare(CLONE_NEWUSER)));
        return 1;
    }
    SURE(gives(joins) == 1);
    SURE(setns(user, CLONE_NEWUSER) == 0 && getuid() == 0 && caps() != 0 && setns(uts, 0) == 0 && sethostname("x", 1) == 0);
    readlink("/proc/self/ns/user", a, 63), sprintf(path, "/proc/%d/ns/user", child), readlink(path, b, 63);
    SURE(strcmp(a, b) == 0);
    write(go[1], "x", 1);
    SURE(gives(child) == 1);
    return 1;
}
static int nested(void) {
    int deep = 0;
    for (; deep < 40 && own(0) == 0; deep++)
        SURE(getuid() == 0 && owner("mine") == 0 && owner("roots") == 65534);
    int error = errno;
    if (error != ENOSPC || deep != 33)
        printf("  %d deep, %s\n", deep, strerror(error));
    SURE(error == ENOSPC && deep == 33);
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1)
        return geteuid() == 65534 ? 200 : geteuid() * 2 + (caps() != 0);
    setbuf(stdout, NULL);
    alarm(60);
    umask(022);
    sprintf(base, "/tmp/regress_user_ns.%d", getpid());
    mkdir(base, 0755), chdir(base);
    int f;
#define FILE_OF(name, mode, uid) f = open(name, O_CREAT | O_RDWR, 0600), fchown(f, uid, uid), fchmod(f, mode), close(f)
#define FOLDER(name, mode, uid) mkdir(name, 0700), chown(name, uid, uid), chmod(name, mode)
    FILE_OF("mine", 0644, 1000), FILE_OF("roots", 0644, 0), FILE_OF("secret", 0600, 0);
    FOLDER("dir", 0755, 0), FOLDER("dir2", 0755, 0), FOLDER("dir3", 0755, 0), FOLDER("closed", 0700, 0), FOLDER("mydir", 0777, 1000);
    char buf[65536];
    int in = open("/proc/self/exe", O_RDONLY), out = open("suid", O_CREAT | O_WRONLY, 0600);
    for (ssize_t n; (n = read(in, buf, sizeof(buf))) > 0;)
        write(out, buf, n);
    close(in), close(out), chmod("suid", 04755);

    check("maps", as_user(maps));
    check("over nothing that is outside", as_user(not_over_others));
    check("the other kinds with it", as_user(with_all_others));
    check("mounts from outside stay as they are", as_root(locked));
    check("many users, which root gives", as_root(many_users));
    check("numbers across, in credentials and signals", as_user(across));
    check("programs", as_root(programs));
    check("its files: setns() and ioctl()", as_user(files));
    check("one in another, 33 deep", as_user(nested));
    char command[128];
    sprintf(command, "rm -rf %s", base), chdir("/"), system(command);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
