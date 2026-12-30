// What somebody who is not root may do with the files, processes, sockets and
// shared memory of others. Run as root: it becomes a plain user by itself.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int passed, failed, good;
static void ok_(int line, const char *what, long result) {
    if (result == -1)
        printf("  line %d: %s: %s\n", line, what, strerror(errno)), good = 0;
}
static void no_(int line, const char *what, long result, int got, int want) {
    if (result == -1 && got == want)
        return;
    printf("  line %d: %s: %s, not ", line, what, result != -1 ? "allowed" : strerror(got));
    printf("%s\n", strerror(want)), good = 0;
}
static long result_;
#define OK(call) ok_(__LINE__, #call, (long) (call))
#define NO(want, call) (errno = 0, result_ = (long) (call), no_(__LINE__, #call, result_, errno, want))
static void done(const char *what) {
    printf("%-64s %s\n", what, good ? "ok" : "FAIL");
    if (good) passed++; else failed++;
    good = 1;
}
static void file(const char *path, int mode, int uid, int gid) {
    close(open(path, O_CREAT | O_RDWR, 0600)), chown(path, uid, gid), chmod(path, mode);
}
static void folder(const char *path, int mode, int uid, int gid) {
    mkdir(path, 0700), chown(path, uid, gid), chmod(path, mode);
}
static int mode_of(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int) (st.st_mode & 07777) : -1;
}
static int size_of(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int) st.st_size : -1;
}
static int listens(const char *path, int mode) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    strcpy(at.sun_path, path);
    if (bind(s, (void *) &at, sizeof(at)) != 0 || listen(s, 5) != 0)
        printf("  %s: %s\n", path, strerror(errno));
    chmod(path, mode);
    return s;
}
static int calls(const char *path) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un at = {.sun_family = AF_UNIX};
    strcpy(at.sun_path, path);
    int r = connect(s, (void *) &at, sizeof(at)), e = errno;
    close(s);
    errno = e;
    return r;
}

int main(void) {
    alarm(60);
    setbuf(stdout, NULL);
    good = 1;
    char base[64], path[128], text[16];
    sprintf(base, "/tmp/regress_permissions.%d", getpid());
    umask(022);
    folder(base, 0755, 0, 0), chdir(base);
    file("theirs", 0644, 0, 0), file("secret", 0600, 0, 0), file("open", 0666, 0, 0), file("mine", 0644, 1000, 1000);
    file("group", 0640, 0, 500), file("not-group", 0604, 0, 500), file("other-group", 0660, 0, 77), file("closed", 0, 1000, 1000);
    file("sgid", 02755, 1000, 1000), file("suid", 04755, 1000, 1000), file("root-suid", 06755, 0, 0), chown("root-suid", 1, 1);
    folder("dir", 0755, 0, 0), folder("dir/sub", 0777, 0, 0), file("dir/mine", 0666, 1000, 1000);
    folder("private", 0700, 0, 0), file("private/f", 0666, 0, 0), folder("listed", 0744, 0, 0), file("listed/f", 0666, 0, 0);
    folder("entered", 0711, 0, 0), file("entered/f", 0644, 0, 0);
    folder("my", 0755, 1000, 1000), file("my/theirs", 0600, 0, 0), folder("my/dir", 0755, 0, 0), folder("my/other", 0755, 1000, 1000);
    folder("sticky", 01777, 0, 0), file("sticky/theirs", 0666, 2000, 2000), file("sticky/mine", 0666, 1000, 1000);
    int f = open("theirs", O_WRONLY);
    write(f, "12345", 5), close(f);
    listens("socket", 0600), listens("open-socket", 0666);
    int shared = shmget(IPC_PRIVATE, 4096, 0600), readable = shmget(IPC_PRIVATE, 4096, 0644);
    int reads = open("theirs", O_RDONLY), writes = open("secret", O_RDWR);
    pid_t other = fork();
    if (other == 0) {
        pause();
        _exit(0);
    }
    if (mode_of("root-suid") != 0755)
        good = 0, printf("  mode %o\n", mode_of("root-suid"));
    done("root: a program that changes hands is not set-user-ID");

    pid_t user = fork();
    if (user != 0) {
        int st = 0;
        waitpid(user, &st, 0), kill(other, SIGKILL), waitpid(other, NULL, 0);
        shmctl(shared, IPC_RMID, NULL), shmctl(readable, IPC_RMID, NULL);
        chdir("/"), sprintf(path, "rm -rf %s", base), system(path);
        int all = WIFEXITED(st) ? WEXITSTATUS(st) : 100;
        printf("%d failed\n", all + failed);
        return all + failed != 0;
    }
    gid_t groups[] = {500, 1000};
    setgroups(2, groups), setresgid(1000, 1000, 1000), setresuid(1000, 1000, 1000);

    OK(open("theirs", O_RDONLY)), OK(open("open", O_RDWR)), OK(open("mine", O_RDWR)), OK(open("group", O_RDONLY)), OK(access("group", R_OK));
    NO(EACCES, open("secret", O_RDONLY)), NO(EACCES, open("theirs", O_WRONLY)), NO(EACCES, open("group", O_WRONLY)), NO(EACCES, open("other-group", O_RDONLY));
    NO(EACCES, open("not-group", O_RDONLY)), NO(EACCES, open("closed", O_RDONLY)), NO(EACCES, access("theirs", W_OK));
    done("the owner's bits, a group's, everybody's");
    NO(EACCES, open("theirs", O_WRONLY | O_TRUNC)), NO(EACCES, open("theirs", O_RDONLY | O_TRUNC)), NO(EACCES, truncate("theirs", 0));
    NO(EINVAL, ftruncate(reads, 0)), OK(ftruncate(writes, 3)), OK(truncate("mine", 0));
    if (size_of("theirs") != 5)
        good = 0, printf("  %d bytes left\n", size_of("theirs"));
    done("who may not write does not empty it");
    NO(EACCES, open("private/f", O_RDONLY)), NO(EACCES, open("listed/f", O_RDONLY)), OK(open("entered/f", O_RDONLY)), OK(open("listed", O_RDONLY)), NO(EACCES, open("entered", O_RDONLY));
    NO(EACCES, chdir("private")), NO(EACCES, chdir("listed")), OK(chdir("entered")), OK(chdir("..")), NO(EACCES, fchdir(open("listed", O_RDONLY))), NO(ENOTDIR, fchdir(reads));
    done("through a directory, and into it");
    NO(EACCES, open("dir/new", O_CREAT | O_WRONLY, 0600)), NO(EACCES, mkdir("dir/new", 0700)), NO(EACCES, symlink("x", "dir/new")), NO(EACCES, mknod("dir/new", S_IFIFO | 0600, 0)), NO(EACCES, link("mine", "dir/new"));
    struct sockaddr_un at = {AF_UNIX, "dir/new"};
    NO(EACCES, bind(socket(AF_UNIX, SOCK_STREAM, 0), (void *) &at, sizeof(at)));
    NO(EACCES, unlink("dir/mine")), NO(EACCES, rmdir("dir/sub")), NO(EACCES, rename("dir/mine", "my/x")), NO(EACCES, rename("mine", "dir/x"));
    NO(EEXIST, mkdir("dir/sub", 0700)), NO(EEXIST, symlink("x", "dir/sub")), NO(EEXIST, open("dir/mine", O_CREAT | O_EXCL | O_WRONLY, 0600)), NO(ENOENT, unlink("dir/none")), OK(open("dir/mine", O_CREAT | O_RDWR, 0600));
    done("names in somebody else's directory");
    OK(open("my/new", O_CREAT | O_WRONLY, 0600)), OK(mkdir("my/d", 0700)), OK(link("mine", "my/l")), OK(unlink("my/theirs")), OK(rmdir("my/d"));
    OK(f = open("my/ro", O_CREAT | O_EXCL | O_WRONLY, 0444)), OK(write(f, "x", 1)), NO(EACCES, open("my/ro", O_WRONLY));
    NO(EACCES, rename("my/dir", "my/other/dir")), OK(rename("my/dir", "my/dir2"));
    NO(EPERM, unlink("sticky/theirs")), NO(EPERM, rename("sticky/theirs", "sticky/x")), NO(EPERM, rename("sticky/mine", "sticky/theirs")), OK(unlink("sticky/mine"));
    done("in one's own, and in one that is sticky");
    NO(EPERM, chmod("theirs", 0777)), NO(EPERM, chmod("open", 0600)), NO(EPERM, fchmod(reads, 0666)), OK(chmod("mine", 0600)), OK(fchmod(open("mine", O_RDONLY), 0644));
    NO(EPERM, chown("theirs", 1000, 1000)), NO(EPERM, fchown(reads, 1000, 1000)), NO(EPERM, chown("mine", 2000, -1)), NO(EPERM, chown("mine", -1, 77));
    OK(chown("mine", 1000, -1)), OK(chown("mine", -1, 500)), OK(lchown("mine", -1, 1000)), OK(chown("sgid", -1, 500)), OK(chown("suid", -1, 500));
    if (mode_of("sgid") != 0755 || mode_of("suid") != 0755)
        good = 0, printf("  modes %o %o\n", mode_of("sgid"), mode_of("suid"));
    done("modes and owners");
    struct timespec old[2] = {{1}, {1}}, now[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_NOW}};
    NO(EACCES, utimensat(AT_FDCWD, "theirs", now, 0)), NO(EACCES, utimensat(AT_FDCWD, "theirs", NULL, 0)), NO(EACCES, futimens(reads, NULL)), NO(EPERM, futimens(reads, old));
    NO(EPERM, utimensat(AT_FDCWD, "open", old, 0)), OK(utimensat(AT_FDCWD, "open", NULL, 0)), OK(utimensat(AT_FDCWD, "open", now, 0)), OK(utimensat(AT_FDCWD, "mine", old, 0));
    done("times");
    NO(EACCES, calls("socket")), OK(calls("open-socket"));
    NO(EACCES, shmat(shared, NULL, 0)), NO(EACCES, shmat(readable, NULL, 0)), OK(shmat(readable, NULL, SHM_RDONLY)), NO(EPERM, shmctl(readable, IPC_RMID, NULL));
    struct shmid_ds seg;
    NO(EACCES, shmctl(shared, IPC_STAT, &seg)), OK(shmctl(readable, IPC_STAT, &seg));
    done("sockets with a name, shared memory");
    char *const inside[] = {"mem", "environ", "auxv", "maps", "smaps", "io", "fd", "fdinfo", "fd/0", "cwd/theirs", "root/etc/passwd"};
    for (unsigned i = 0; i < sizeof(inside) / sizeof(*inside); i++)
        sprintf(path, "/proc/%d/%s", other, inside[i]), NO(EACCES, open(path, O_RDONLY));
    char *const links[] = {"cwd", "root", "exe", "ns/mnt", "fd/0"};
    for (unsigned i = 0; i < sizeof(links) / sizeof(*links); i++)
        sprintf(path, "/proc/%d/%s", other, links[i]), NO(EACCES, readlink(path, text, sizeof(text)));
    char *const all[] = {"stat", "status", "cmdline", "limits", "mountinfo", "task"};
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++)
        sprintf(path, "/proc/%d/%s", other, all[i]), OK(open(path, O_RDONLY));
    prctl(PR_SET_DUMPABLE, 1);
    OK(open("/proc/self/maps", O_RDONLY)), OK(readlink("/proc/self/cwd", text, sizeof(text))), OK(open("/proc/self/fd", O_RDONLY));
    int st, sig;
    sigset_t set;
    sigemptyset(&set), sigaddset(&set, SIGUSR1), sigprocmask(SIG_BLOCK, &set, NULL);
    pid_t child = fork();
    if (child == 0) {
        for (int i = 0; i < 2; i++) {
            sprintf(path, "/proc/%d/cwd", getppid());
            if (i == 0) {
                OK(readlink(path, text, sizeof(text)));
                kill(getppid(), SIGUSR1);
                for (int n = 0; n < 200 && readlink(path, text, sizeof(text)) >= 0; n++)
                    usleep(5000);
            } else {
                NO(EACCES, readlink(path, text, sizeof(text)));
            }
        }
        _exit(good);
    }
    sigwait(&set, &sig), prctl(PR_SET_DUMPABLE, 0);
    waitpid(child, &st, 0);
    if (st != 1 << 8)
        good = 0;
    done("inside of another's process");
    NO(EPERM, setpriority(PRIO_PROCESS, other, 5)), NO(EPERM, kill(other, 0));
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(0, &cpus);
    struct rlimit limit;
    NO(EPERM, sched_setaffinity(other, sizeof(cpus), &cpus)), NO(EPERM, syscall(SYS_prlimit64, other, RLIMIT_NOFILE, NULL, &limit)), OK(syscall(SYS_prlimit64, getpid(), RLIMIT_NOFILE, NULL, &limit));
    done("how another's process runs");
    NO(EPERM, setgroups(1, (gid_t[]) {0})), NO(EPERM, setuid(0)), NO(EPERM, chroot("my")), NO(EPERM, mount("x", "my", "tmpfs", 0, NULL)), NO(EPERM, umount("/proc")), NO(EPERM, mknod("my/dev", S_IFCHR | 0600, 0x103));
    done("what only root does");
    _exit(failed);
}
