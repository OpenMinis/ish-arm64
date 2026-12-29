// Mounts by namespace, and what makes a sandbox's root of them: bind mounts, also
// read-only ones, moving, taking away what is in use, pivot_root().
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define DIR "/tmp/regress_mount_ns"

static int away(const char *path, const struct stat *st, int kind, struct FTW *ftw) { return remove(path); }

// In a process and a mount namespace of its own, in an empty folder that is
// mounted on itself. A step that is wrong ends it, with its line.
static int apart(int (*what)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 || mount(DIR, DIR, NULL, MS_BIND, NULL) != 0 || chdir(DIR) != 0) {
            perror("a namespace");
            _exit(2);
        }
        _exit(what());
    }
    int st = 0;
    waitpid(child, &st, 0);
    nftw(DIR, away, 16, FTW_DEPTH | FTW_PHYS);
    mkdir(DIR, 0755);
    return WIFEXITED(st) && WEXITSTATUS(st) == 1;
}
#define SURE(what) do { if (!(what)) { printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)); fflush(stdout); return 0; } } while (0)

static int put(const char *path, const char *text) {
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0)
        return -1;
    write(f, text, strlen(text));
    return close(f);
}
static int says(const char *path, const char *text) {
    char got[256] = "";
    int f = open(path, O_RDONLY);
    if (f < 0)
        return 0;
    read(f, got, sizeof(got) - 1);
    close(f);
    return strcmp(got, text) == 0;
}
static int is_there(const char *path) { return access(path, F_OK) == 0; }
static int mounted(const char *point, const char *root) {     // by /proc/self/mountinfo; root: how it ends
    char line[4096], r[512], p[512];
    int found = 0;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    while (fgets(line, sizeof(line), f))
        found += sscanf(line, "%*d %*d %*s %511s %511s", r, p) == 2 && strcmp(p, point) == 0 && (root == NULL || (strlen(r) >= strlen(root) && strcmp(r + strlen(r) - strlen(root), root) == 0));
    fclose(f);
    return found;
}

static int by_itself(void) {
    mkdir("m", 0755);
    SURE(mount("inner", "m", "tmpfs", 0, NULL) == 0);
    SURE(put("m/file", "inner") == 0);
    SURE(mounted(DIR "/m", "/"));
    pid_t child = fork();       // a child has the same ones
    if (child == 0)
        _exit(says("m/file", "inner") && umount("m") == 0);
    int st;
    waitpid(child, &st, 0);
    SURE(WEXITSTATUS(st) == 1);
    SURE(!is_there("m/file") && !mounted(DIR "/m", NULL));
    return 1;
}
static int binds(void) {
    struct stat a, b;
    mkdir("from", 0755), mkdir("from/sub", 0755), mkdir("to", 0755), mkdir("deep", 0755), mkdir("part", 0755);
    put("from/file", "one"), put("onto", "");
    SURE(mount("nested", "from/sub", "tmpfs", 0, NULL) == 0);
    put("from/sub/in", "nested");
    SURE(mount("from", "to", NULL, MS_BIND, NULL) == 0);
    SURE(says("to/file", "one") && put("to/new", "two") == 0 && says("from/new", "two"));
    SURE(stat("from/file", &a) == 0 && stat("to/file", &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev);
    SURE(is_there("to/sub") && !is_there("to/sub/in"));       // not what is mounted in it
    SURE(mount("from", "deep", NULL, MS_BIND | MS_REC, NULL) == 0);
    SURE(says("deep/sub/in", "nested"));
    SURE(mounted(DIR "/to", "/from") && mounted(DIR "/deep/sub", "/"));
    SURE(mount("to/sub", "part", NULL, MS_BIND, NULL) == 0 && mounted(DIR "/part", "/from/sub"));
    // a file
    SURE(mount("from/file", "onto", NULL, MS_BIND, NULL) == 0 && says("onto", "one"));
    SURE(put("onto", "three") == 0 && says("from/file", "three"));
    SURE(FAILS(EBUSY, unlink("onto")) && is_there("from/file") && FAILS(EBUSY, rename("from/new", "onto")));
    SURE(FAILS(EXDEV, rename("from/new", "to/other")) && FAILS(EXDEV, link("from/new", "to/other")));
    SURE(FAILS(ENOTDIR, mount("from", "onto", NULL, MS_BIND, NULL)) && FAILS(ENOENT, mount("nothing", "to", NULL, MS_BIND, NULL)));
    SURE(umount("to") == 0 && !is_there("to/file"));
    return 1;
}
static int read_only(void) {
    mkdir("from", 0755), mkdir("from/folder", 0755), mkdir("view", 0755);
    put("from/file", "text");
    SURE(mount("from", "view", NULL, MS_BIND, NULL) == 0);
    int before = open("view/file", O_RDONLY);
    SURE(mount(NULL, "view", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0);
    SURE(says("view/file", "text"));
    SURE(FAILS(EROFS, open("view/file", O_WRONLY)) && FAILS(EROFS, open("view/file", O_RDONLY | O_TRUNC)) && FAILS(EROFS, open("view/new", O_WRONLY | O_CREAT, 0600)));
    int f = open("view/file", O_RDONLY | O_CREAT, 0600);
    SURE(f >= 0);
    SURE(FAILS(EROFS, mkdir("view/x", 0700)) && FAILS(EEXIST, mkdir("view/folder", 0700)) && FAILS(EROFS, unlink("view/file")) && FAILS(EROFS, unlink("view/none")) && FAILS(ENOENT, chmod("view/none", 0600)));
    SURE(FAILS(EROFS, rmdir("view/folder")) && FAILS(EROFS, rename("view/file", "view/other")) && FAILS(EROFS, symlink("x", "view/link")) && FAILS(EROFS, link("view/file", "view/other")));
    SURE(FAILS(EROFS, chmod("view/file", 0600)) && FAILS(EROFS, chown("view/file", 1, 1)) && FAILS(EROFS, truncate("view/file", 0)) && FAILS(EROFS, utimensat(AT_FDCWD, "view/file", NULL, 0)));
    SURE(FAILS(EROFS, mknod("view/fifo", S_IFIFO | 0600, 0)) && FAILS(EROFS, access("view/file", W_OK)) && access("view/file", R_OK) == 0);
    SURE(FAILS(EROFS, fchmod(f, 0600)) && FAILS(EROFS, fchown(f, 1, 1)) && FAILS(EROFS, futimens(f, NULL)) && FAILS(EROFS, fchmod(before, 0600)));
    SURE(put("from/file", "changed") == 0 && says("view/file", "changed"));    // only there
    SURE(mount(NULL, "view", NULL, MS_BIND | MS_REMOUNT, NULL) == 0 && put("view/file", "again") == 0);
    // a whole file system
    mkdir("whole", 0755);
    SURE(mount("none", "whole", "tmpfs", MS_RDONLY, NULL) == 0 && FAILS(EROFS, mkdir("whole/x", 0700)));
    SURE(mount(NULL, "whole", NULL, MS_REMOUNT, NULL) == 0 && mkdir("whole/x", 0700) == 0);
    return 1;
}
static int no_programs_no_devices(void) {
    mkdir("m", 0755);
    SURE(mount("m", "m", NULL, MS_BIND, NULL) == 0 && mount(NULL, "m", NULL, MS_BIND | MS_REMOUNT | MS_NOEXEC | MS_NODEV | MS_NOSUID, NULL) == 0);
    int to = open("m/program", O_WRONLY | O_CREAT, 0755), from = open("/proc/self/exe", O_RDONLY);
    char buf[65536];
    ssize_t n;
    while ((n = read(from, buf, sizeof(buf))) > 0)
        write(to, buf, n);
    close(to);
    SURE(FAILS(EACCES, execl("m/program", "m/program", "nothing", NULL)));
    SURE(mknod("m/null", S_IFCHR | 0666, makedev(1, 3)) == 0 && FAILS(EACCES, open("m/null", O_RDONLY)));
    SURE(mount(NULL, "m", NULL, MS_BIND | MS_REMOUNT, NULL) == 0 && open("m/null", O_RDONLY) >= 0);
    return 1;
}
static int in_use(void) {
    char cwd[256];
    mkdir("m", 0755);
    SURE(mount("none", "m", "tmpfs", 0, NULL) == 0);
    mkdir("m/folder", 0755), put("m/folder/file", "kept");
    int f = open("m/folder/file", O_RDWR), d = open("m/folder", O_RDONLY | O_DIRECTORY);
    SURE(FAILS(EBUSY, umount("m")));
    SURE(mount("none", "m/folder", "tmpfs", 0, NULL) == 0);
    close(f), close(d);
    SURE(FAILS(EBUSY, umount("m")) && umount("m/folder") == 0);
    d = open("m/folder", O_RDONLY | O_DIRECTORY);
    SURE(chdir("m/folder") == 0 && umount2(DIR "/m", MNT_DETACH) == 0);
    SURE(!is_there(DIR "/m/folder") && !mounted(DIR "/m", NULL));
    // and who is in it goes on
    SURE(says("file", "kept") && put("another", "file") == 0 && says("./another", "file") && faccessat(d, "another", F_OK, 0) == 0 && mkdirat(d, "x", 0700) == 0 && is_there("./x"));
    SURE(syscall(SYS_getcwd, cwd, sizeof(cwd)) < 0 || strcmp(cwd, "/tmp") != 0);
    SURE(chdir(DIR) == 0 && !is_there("another"));
    close(d);
    SURE(FAILS(EINVAL, umount("m")) && FAILS(ENOENT, umount("none")) && FAILS(ENODEV, mount("x", "m", "nofs", 0, NULL)));
    // nor does it stay in use because somebody was refused there
    SURE(mkdir(DIR "/refused", 0755) == 0 && mount("tmpfs", DIR "/refused", "tmpfs", 0, "mode=755") == 0);
    pid_t user = fork();
    if (user == 0)
        _exit(setresuid(1000, 1000, 1000) == 0 && open(DIR "/refused/new", O_CREAT | O_WRONLY, 0644) == -1 && errno == EACCES ? 7 : 1);
    int how;
    SURE(waitpid(user, &how, 0) == user && how == 7 << 8 && umount(DIR "/refused") == 0 && rmdir(DIR "/refused") == 0);
    return 1;
}
static int over_each_other(void) {
    mkdir("m", 0755), mkdir("n", 0755);
    SURE(mount("1", "m", "tmpfs", 0, NULL) == 0);
    mkdir("m/sub", 0755), put("m/which", "first");
    SURE(mount("s", "m/sub", "tmpfs", 0, NULL) == 0);
    put("m/sub/in", "first's");
    SURE(mount("2", "m", "tmpfs", 0, NULL) == 0);
    mkdir("m/sub", 0755), put("m/which", "second");
    SURE(says("m/which", "second") && !is_there("m/sub/in"));     // what the first has is covered, too
    SURE(umount("m") == 0 && says("m/which", "first") && says("m/sub/in", "first's"));
    // moved with what is in it
    SURE(mount("m", "n", NULL, MS_MOVE, NULL) == 0 && says("n/sub/in", "first's") && !is_there("m/which"));
    SURE(FAILS(ELOOP, mount("n", "n/sub", NULL, MS_MOVE, NULL)) && FAILS(EINVAL, mount("m", "n", NULL, MS_MOVE, NULL)));
    return 1;
}
static int new_root(void) {
    char cwd[256];
    mkdir("root", 0755);
    SURE(mount("root", "root", "tmpfs", 0, NULL) == 0);
    mkdir("root/old", 0755), mkdir("root/proc", 0755), put("root/here", "new");
    SURE(mount("/proc", "root/proc", NULL, MS_BIND | MS_REC, NULL) == 0);
    int outside = open(DIR, O_RDONLY | O_DIRECTORY);
    SURE(FAILS(EINVAL, syscall(SYS_pivot_root, "root/old", "root/old")) && FAILS(EBUSY, syscall(SYS_pivot_root, "root", "/tmp")) && FAILS(EINVAL, syscall(SYS_pivot_root, "root", DIR)));
    SURE(chdir("/") == 0);
    SURE(syscall(SYS_pivot_root, DIR "/root", DIR "/root/old") == 0);
    SURE(says("/here", "new") && is_there("/old" DIR "/root") && !is_there("/tmp"));
    SURE(getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/") == 0 && says("here", "new"));
    SURE(mounted("/", "/") && mounted("/proc", "/"));
    SURE(put("/old" DIR "/written", "from inside") == 0 && faccessat(outside, "written", F_OK, 0) == 0);
    SURE(umount2("/old", MNT_DETACH) == 0 && !is_there("/old/tmp") && faccessat(outside, "written", F_OK, 0) == 0);
    SURE(!is_there("/../old/tmp") && !mounted("/old", NULL));
    return 1;
}
static int new_root_in_place(void) {     // as runc, crun and bwrap do it
    mkdir("root", 0755);
    put("root/here", "new");
    SURE(mount("root", "root", NULL, MS_BIND | MS_REC, NULL) == 0);
    int old = open("/", O_RDONLY | O_DIRECTORY);
    SURE(chdir("root") == 0 && syscall(SYS_pivot_root, ".", ".") == 0);
    SURE(fchdir(old) == 0 && mount(NULL, ".", NULL, MS_SLAVE | MS_REC, NULL) == 0);
    SURE(umount2(".", MNT_DETACH) == 0 && chdir("/") == 0);
    close(old);
    SURE(says("/here", "new") && !is_there("/tmp") && !is_there("/proc/self"));
    // and without going back
    mkdir("/again", 0755), put("/again/here", "newer");
    SURE(mount("/again", "/again", NULL, MS_BIND, NULL) == 0 && chdir("/again") == 0);
    SURE(syscall(SYS_pivot_root, ".", ".") == 0 && umount2(".", MNT_DETACH) == 0);
    SURE(says("/here", "newer") && !is_there("/again"));
    return 1;
}
static int for_another(void) {
    int go[2], back[2];
    char byte, path[128];
    pipe(go), pipe(back);
    mkdir("m", 0755), mkdir("m2", 0755);
    pid_t child = fork();
    if (child == 0) {
        unshare(CLONE_NEWNS), mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
        mount("inner", "m", "tmpfs", 0, NULL), mkdir("m/n", 0755), put("m/file", "theirs");
        mount("nested", "m/n", "tmpfs", 0, NULL), put("m/n/file", "nested");
        write(back[1], "x", 1), read(go[0], &byte, 1);
        _exit(0);
    }
    read(back[0], &byte, 1);
    SURE(!is_there("m/file"));
    snprintf(path, sizeof(path), "/proc/%d/root" DIR "/m/file", child);
    SURE(says(path, "theirs"));
    snprintf(path, sizeof(path), "/proc/%d/cwd/m/n/file", child);
    SURE(says(path, "nested"));
    snprintf(path, sizeof(path), "/proc/%d/root" DIR "/m", child);
    int d = open(path, O_RDONLY | O_DIRECTORY);
    SURE(faccessat(d, "n/file", F_OK, 0) == 0 && FAILS(ENOENT, faccessat(d, "n/other", F_OK, 0)));
    snprintf(path, sizeof(path), "/proc/%d/ns/mnt", child);
    int f = open(path, O_RDONLY);
    pid_t shares = syscall(SYS_clone, SIGCHLD | CLONE_FS, 0, 0, 0, 0);
    if (shares == 0)
        _exit(FAILS(EINVAL, setns(f, CLONE_NEWNS)));
    int st;
    waitpid(shares, &st, 0);
    SURE(WEXITSTATUS(st) == 1);
    SURE(setns(f, CLONE_NEWNS) == 0);
    char cwd[128];
    SURE(getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/") == 0 && says(DIR "/m/file", "theirs"));
    write(go[1], "x", 1);
    waitpid(child, NULL, 0);
    SURE(says(DIR "/m/n/file", "nested"));
    return 1;
}
static int one_file(void) {    // a file is one, wherever it is seen
    mkdir("a", 0755), mkdir("b", 0755);
    SURE(mount("a", "b", NULL, MS_BIND, NULL) == 0);
    put("a/lock", "");
    int f = open("a/lock", O_RDONLY), g = open("b/lock", O_RDONLY);
    SURE(flock(f, LOCK_EX) == 0 && FAILS(EWOULDBLOCK, flock(g, LOCK_EX | LOCK_NB)));
    struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "a/socket"}, other = {.sun_family = AF_UNIX, .sun_path = "b/socket"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
    SURE(bind(s, (void *) &name, sizeof(name)) == 0 && listen(s, 1) == 0 && connect(c, (void *) &other, sizeof(other)) == 0);
    mkfifo("a/fifo", 0600);
    pid_t child = fork();
    if (child == 0) {
        unshare(CLONE_NEWNS);
        int w = open("b/fifo", O_WRONLY);
        write(w, "through", 7);
        _exit(0);
    }
    char got[16] = "";
    int r = open("a/fifo", O_RDONLY);
    SURE(read(r, got, 15) == 7 && strcmp(got, "through") == 0);
    waitpid(child, NULL, 0);
    return 1;
}
static int not_root(void) {
    mkdir("m", 0777);
    setresuid(65534, 65534, 65534);
    SURE(FAILS(EPERM, mount("x", "m", "tmpfs", 0, NULL)) && FAILS(EPERM, mount("/", "m", NULL, MS_BIND, NULL)) && FAILS(EPERM, umount("m")) && FAILS(EPERM, unshare(CLONE_NEWNS)));
    SURE(FAILS(EPERM, syscall(SYS_pivot_root, ".", ".")));
    return 1;
}
static int many(void) {
    char path[64];
    mkdir("m", 0755), put("m/file", "x");
    for (int i = 0; i < 200; i++) {
        snprintf(path, sizeof(path), "to%d", i);
        mkdir(path, 0755);
        SURE(mount("m", path, NULL, MS_BIND, NULL) == 0);
    }
    for (int i = 0; i < 50; i++) {
        pid_t child = fork();
        if (child == 0)
            _exit(unshare(CLONE_NEWNS) == 0 && says("to199/file", "x") && umount("to0") == 0 && !is_there("to0/file"));
        int st;
        waitpid(child, &st, 0);
        SURE(WEXITSTATUS(st) == 1);
    }
    SURE(says("to0/file", "x"));
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1)
        return 0;
    alarm(100);
    mkdir("/tmp", 0777), nftw(DIR, away, 16, FTW_DEPTH | FTW_PHYS), mkdir(DIR, 0755);
    check("mounts of one's own", apart(by_itself));
    check("they do not show outside", !is_there(DIR "/m") && !mounted(DIR, NULL));
    check("bind mounts", apart(binds));
    check("read-only", apart(read_only));
    check("noexec and nodev", apart(no_programs_no_devices));
    check("umount of what is in use", apart(in_use));
    check("one over the other, and moved", apart(over_each_other));
    check("pivot_root()", apart(new_root));
    check("pivot_root(\".\", \".\")", apart(new_root_in_place));
    check("another process's namespace", apart(for_another));
    check("a file is one, wherever it is seen", apart(one_file));
    check("only root", apart(not_root));
    check("two hundred mounts, in fifty namespaces", apart(many));
    rmdir(DIR);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
