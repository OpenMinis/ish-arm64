// Every mount of devpts has terminals of its own, with its own numbers and options,
// and /dev/ptmx makes them in the one beside it. Has to be root.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int (*test)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        alarm(10);
        _exit(test());
    }
    int st = 0;
    waitpid(child, &st, 0);
    printf("%-60s %s\n", what, st == 1 << 8 ? "ok" : "FAIL");
    if (st == 1 << 8) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)

static int number(int master) {
    int n = -1, zero = 0;
    ioctl(master, TIOCSPTLCK, &zero);
    return ioctl(master, TIOCGPTN, &n) == 0 ? n : -1;
}
static int entries(const char *path) {
    int n = 0;
    DIR *d = opendir(path);
    if (d == NULL)
        return -1;
    while (readdir(d) != NULL)
        n++;
    closedir(d);
    return n;
}
// A place for mounts that nobody else sees, with /tmp/pts.<pid>/dev/{ptmx,pts}.
static char base[64];
static const char *at(const char *path) {
    static char full[4][128];
    static int next;
    char *p = full[next++ % 4];
    snprintf(p, 128, "%s%s", base, path);
    return p;
}
static int prepare(void) {
    snprintf(base, sizeof(base), "/tmp/pts.%d", getpid());
    if (unshare(CLONE_NEWNS) != 0 || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 || mkdir(base, 0755) != 0 || mount("tmpfs", base, "tmpfs", 0, NULL) != 0)
        return 0;
    return mkdir(at("/dev"), 0755) == 0 && mkdir(at("/dev/pts"), 0755) == 0 && mkdir(at("/two"), 0755) == 0;
}

static int own(void) {
    struct stat st, other;
    char buf[8] = "", link[128] = "", path[64];
    SURE(prepare() && mount("devpts", at("/dev/pts"), "devpts", 0, "mode=620,gid=5,ptmxmode=666") == 0 && mount("devpts", at("/two"), "devpts", 0, NULL) == 0);
    SURE(entries(at("/dev/pts")) == 3 && entries(at("/two")) == 3);
    int a = open(at("/dev/pts/ptmx"), O_RDWR | O_NOCTTY), b = open(at("/dev/pts/ptmx"), O_RDWR | O_NOCTTY), c = open(at("/two/ptmx"), O_RDWR | O_NOCTTY);
    SURE(a >= 0 && b >= 0 && c >= 0 && number(a) == 0 && number(b) == 1 && number(c) == 0);
    SURE(entries(at("/dev/pts")) == 5 && entries(at("/two")) == 4);
    SURE(stat(at("/dev/pts/0"), &st) == 0 && st.st_rdev == makedev(136, 0) && (st.st_mode & 07777) == 0620 && st.st_gid == 5 && st.st_uid == 0);
    SURE(stat(at("/two/0"), &other) == 0 && (other.st_mode & 07777) == 0600 && other.st_gid == 0 && other.st_dev != st.st_dev);
    int in_a = open(at("/dev/pts/0"), O_RDWR | O_NOCTTY), in_c = open(at("/two/0"), O_RDWR | O_NOCTTY);
    SURE(in_a >= 0 && in_c >= 0 && write(c, "c\n", 2) == 2 && write(a, "a\n", 2) == 2);
    SURE(read(in_a, buf, 8) == 2 && buf[0] == 'a' && read(in_c, buf, 8) == 2 && buf[0] == 'c');
    sprintf(path, "/proc/self/fd/%d", in_c);
    SURE(readlink(path, link, 127) > 0 && strcmp(link, at("/two/0")) == 0);
    close(a), close(in_a);
    SURE(FAILS(ENOENT, stat(at("/dev/pts/0"), &st)) && stat(at("/two/0"), &st) == 0);
    a = open(at("/dev/pts/ptmx"), O_RDWR | O_NOCTTY);
    SURE(number(a) == 0);
    return 1;
}
static int beside(void) {      // the "pts" next to it, if that is one
    SURE(prepare() && mknod(at("/dev/ptmx"), S_IFCHR | 0666, makedev(5, 2)) == 0);
    if (FAILS(EACCES, open(at("/dev/ptmx"), O_RDWR | O_NOCTTY)))
        SURE(mount(NULL, base, NULL, MS_REMOUNT | MS_BIND, NULL) == 0);
    SURE(FAILS(ENODEV, open(at("/dev/ptmx"), O_RDWR | O_NOCTTY)));
    SURE(mount("devpts", at("/dev/pts"), "devpts", 0, "max=2") == 0);
    int a = open(at("/dev/ptmx"), O_RDWR | O_NOCTTY), b = open(at("/dev/ptmx"), O_RDWR | O_NOCTTY);
    SURE(a >= 0 && b >= 0 && number(a) == 0 && number(b) == 1 && access(at("/dev/pts/1"), F_OK) == 0);
    SURE(FAILS(ENOSPC, open(at("/dev/ptmx"), O_RDWR | O_NOCTTY)));
    close(b);
    SURE((b = open(at("/dev/ptmx"), O_RDWR | O_NOCTTY)) >= 0);
    // a device node with the number of a terminal is none
    SURE(mknod(at("/dev/zero"), S_IFCHR | 0666, makedev(136, 0)) == 0 && FAILS(EIO, open(at("/dev/zero"), O_RDWR | O_NOCTTY)));
    // in a root of its own
    SURE(chroot(base) == 0 && chdir("/") == 0 && (b = open("/dev/ptmx", O_RDWR | O_NOCTTY)) == -1 && errno == ENOSPC);
    close(a);
    SURE((a = open("/dev/ptmx", O_RDWR | O_NOCTTY)) >= 0 && number(a) == 0 && access("/dev/pts/0", F_OK) == 0);
    return 1;
}
static int gone(void) {
    struct stat st;
    SURE(prepare() && mount("devpts", at("/two"), "devpts", 0, NULL) == 0);
    SURE(stat(at("/two/ptmx"), &st) == 0 && st.st_rdev == makedev(5, 2) && (st.st_mode & 0777) == 0 && chmod(at("/two/ptmx"), 0666) == 0 && stat(at("/two/ptmx"), &st) == 0 && (st.st_mode & 0777) == 0666);
    int a = open(at("/two/ptmx"), O_RDWR | O_NOCTTY);
    SURE(a >= 0 && number(a) == 0 && FAILS(EBUSY, umount(at("/two"))));
    int s = open(at("/two/0"), O_RDWR | O_NOCTTY);
    char buf[8];
    SURE(umount2(at("/two"), MNT_DETACH) == 0 && write(a, "x\n", 2) == 2 && read(s, buf, 8) == 2);
    close(a);
    SURE(read(s, buf, 8) == 0);
    close(s);
    SURE(mount("devpts", at("/two"), "devpts", 0, NULL) == 0 && FAILS(ENOENT, stat(at("/two/0"), &st)) && umount(at("/two")) == 0);
    SURE(FAILS(EINVAL, mount("devpts", at("/two"), "devpts", 0, "mode=9")));
    return 1;
}
static int many(void) {
    SURE(prepare());
    for (int i = 0; i < 200; i++) {
        SURE(mount("devpts", at("/two"), "devpts", 0, "ptmxmode=666") == 0);
        int a = open(at("/two/ptmx"), O_RDWR | O_NOCTTY), n = number(a), s = open(at("/two/0"), O_RDWR | O_NOCTTY);
        SURE(n == 0 && s >= 0);
        close(i & 1 ? a : s);
        close(i & 1 ? s : a);
        SURE(umount(at("/two")) == 0);
    }
    return 1;
}

int main(void) {
    check("each has its own", own);
    check("/dev/ptmx takes the one beside it", beside);
    check("taken away", gone);
    check("200 of them, one after the other", many);
    char clean[96];
    snprintf(clean, sizeof(clean), "rmdir /tmp/pts.* 2>/dev/null");
    system(clean);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
