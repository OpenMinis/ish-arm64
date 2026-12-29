// What a tmpfs can do: everything that any other file system can. Has to be
// root.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static char at[] = "/tmp/tmpfsXXXXXX", base[64];     // where it is mounted, and "w" in it
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)); return 0; } } while (0)
static int put(const char *path, const char *text) {
    int f = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644), n = strlen(text);
    return f >= 0 && write(f, text, n) == n && close(f) == 0;
}
static int holds(const char *path, const char *want) {
    char text[64] = "";
    int f = open(path, O_RDONLY), n = read(f, text, sizeof(text) - 1);
    close(f);
    return n == (int) strlen(want) && strcmp(text, want) == 0;
}
static int names(const char *path) {
    DIR *d = opendir(path);
    int n = 0;
    while (d != NULL && readdir(d) != NULL)
        n++;
    closedir(d);
    return n;
}

static int root_folder(void) {
    struct stat st, up;
    struct statfs fs;
    SURE(stat(".", &st) == 0 && (st.st_mode & 07777) == 01777 && st.st_nlink == 2 && stat("/tmp", &up) == 0 && st.st_dev != up.st_dev);
    SURE(statfs(".", &fs) == 0 && fs.f_type == 0x01021994 && names(".") == 2);
    return 1;
}
static int contents(void) {
    char text[32] = "";
    struct stat st;
    SURE(put("f", "0123456789") && holds("f", "0123456789") && put("f", "abc") && holds("f", "abc"));
    int f = open("f", O_RDWR);
    SURE(pwrite(f, "XY", 2, 5) == 2 && fstat(f, &st) == 0 && st.st_size == 7 && pread(f, text, 32, 0) == 7 && memcmp(text, "abc\0\0XY", 7) == 0);
    SURE(lseek(f, 0, SEEK_CUR) == 0 && lseek(f, -2, SEEK_END) == 5 && read(f, text, 32) == 2 && read(f, text, 32) == 0);
    SURE(ftruncate(f, 2) == 0 && holds("f", "ab") && truncate("f", 4) == 0 && stat("f", &st) == 0 && st.st_size == 4);
    int a = open("f", O_WRONLY | O_APPEND);
    SURE(write(a, "end", 3) == 3 && pread(f, text, 32, 4) == 3 && memcmp(text, "end", 3) == 0 && FAILS(EBADF, read(a, text, 1)));
    char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0), *own = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
    SURE(shared != MAP_FAILED && own != MAP_FAILED);
    own[0] = 'p', shared[1] = 'S';
    SURE(pread(f, text, 2, 0) == 2 && text[0] == 'a' && text[1] == 'S');
    SURE(pwrite(f, "Q", 1, 2) == 1 && shared[2] == 'Q' && fsync(f) == 0 && fallocate(f, 0, 0, 100) <= 0);
    SURE(flock(f, LOCK_EX | LOCK_NB) == 0 && FAILS(EWOULDBLOCK, flock(a, LOCK_EX | LOCK_NB)));
    close(f), close(a);
    SURE(FAILS(EEXIST, open("f", O_CREAT | O_EXCL | O_WRONLY, 0600)) && FAILS(ENOENT, open("none", O_RDONLY)) && FAILS(ENOTDIR, open("f/x", O_RDONLY)) && FAILS(EISDIR, open(".", O_WRONLY)));
    return 1;
}
static int removing(void) {
    char text[8];
    struct stat st;
    SURE(put("gone", "still") && mkdir("d", 0755) == 0 && put("d/x", "") && FAILS(EISDIR, unlink("d")) && FAILS(ENOTDIR, rmdir("gone")) && FAILS(ENOTEMPTY, rmdir("d")));
    int f = open("gone", O_RDWR);
    SURE(unlink("gone") == 0 && access("gone", F_OK) != 0 && fstat(f, &st) == 0 && st.st_nlink == 0 && st.st_size == 5);
    SURE(read(f, text, 8) == 5 && memcmp(text, "still", 5) == 0 && write(f, "!", 1) == 1 && fstat(f, &st) == 0 && st.st_size == 6 && put("gone", "new") && holds("gone", "new"));
    SURE(unlink("d/x") == 0 && chdir("d") == 0 && rmdir("../d") == 0 && FAILS(ENOENT, open("y", O_CREAT | O_WRONLY, 0600)) && chdir(base) == 0);
    SURE(FAILS(ENOENT, unlink("none")) && FAILS(ENOENT, rmdir("none")));
    return 1;
}
static int links(void) {
    struct stat a, b;
    char text[32] = "";
    SURE(put("one", "same") && link("one", "two") == 0 && stat("one", &a) == 0 && stat("two", &b) == 0 && a.st_ino == b.st_ino && b.st_nlink == 2);
    SURE(put("two", "changed") && holds("one", "changed") && unlink("one") == 0 && holds("two", "changed") && stat("two", &b) == 0 && b.st_nlink == 1);
    SURE(FAILS(EEXIST, link("two", "two")) && mkdir("d", 0755) == 0 && FAILS(EPERM, link("d", "e")) && FAILS(EEXIST, symlink("x", "two")));
    SURE(symlink("../two", "d/s") == 0 && holds("d/s", "changed") && readlink("d/s", text, 32) == 6 && lstat("d/s", &a) == 0 && S_ISLNK(a.st_mode) && a.st_size == 6 && readlink("d/s", text, 3) == 3);
    SURE(FAILS(EINVAL, readlink("two", text, 32)) && FAILS(ELOOP, open("d/s", O_RDONLY | O_NOFOLLOW)) && unlink("d/s") == 0 && rmdir("d") == 0 && access("two", F_OK) == 0);
    return 1;
}
static int renaming(void) {
    struct stat st;
    char here[256], want[256];
    SURE(put("a", "a") && put("b", "b") && rename("a", "b") == 0 && holds("b", "a") && access("a", F_OK) != 0);
    SURE(mkdir("p", 0755) == 0 && mkdir("q", 0755) == 0 && mkdir("p/in", 0755) == 0 && put("p/in/f", "deep"));
    SURE(FAILS(EINVAL, rename("p", "p/in/p")) && FAILS(EISDIR, rename("b", "p")) && FAILS(ENOTDIR, rename("p", "b")) && FAILS(ENOTEMPTY, rename("q", "p")));
    SURE(stat("p", &st) == 0 && st.st_nlink == 3 && chdir("p/in") == 0 && rename("../in", "../../q/moved") == 0);
    snprintf(want, sizeof(want), "%s/q/moved", base);
    SURE(getcwd(here, sizeof(here)) != NULL && strcmp(here, want) == 0 && holds("f", "deep") && chdir(base) == 0 && holds("q/moved/f", "deep"));
    SURE(stat("p", &st) == 0 && st.st_nlink == 2 && stat("q", &st) == 0 && st.st_nlink == 3 && rename("q", "p") == 0 && holds("p/moved/f", "deep") && access("q", F_OK) != 0);
    SURE(put("x", "x") && link("x", "y") == 0 && rename("x", "y") == 0 && access("x", F_OK) == 0 && FAILS(ENOENT, rename("none", "n")));
    return 1;
}
static int owners_and_times(void) {
    struct stat st, before;
    struct timespec t[2] = {{100, 5}, {200, 6}}, only[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_NOW}};
    umask(022);
    int f = open("m", O_CREAT | O_RDWR, 0666);
    SURE(fstat(f, &st) == 0 && (st.st_mode & 07777) == 0644 && st.st_uid == 0 && time(NULL) - st.st_mtime < 5);
    SURE(chmod("m", 0600) == 0 && fchown(f, 7, 8) == 0 && stat("m", &st) == 0 && st.st_mode == (S_IFREG | 0600) && st.st_uid == 7 && st.st_gid == 8);
    SURE(utimensat(AT_FDCWD, "m", t, 0) == 0 && stat("m", &st) == 0 && st.st_atim.tv_sec == 100 && st.st_mtim.tv_sec == 200 && st.st_mtim.tv_nsec == 6);
    SURE(futimens(f, only) == 0 && fstat(f, &st) == 0 && st.st_atim.tv_sec == 100 && time(NULL) - st.st_mtime < 5);
    SURE(mkdir("sg", 0755) == 0 && chown("sg", 0, 9) == 0 && chmod("sg", 02775) == 0 && put("sg/f", "") && mkdir("sg/d", 0755) == 0);
    SURE(stat("sg/f", &st) == 0 && st.st_gid == 9 && stat("sg/d", &st) == 0 && st.st_gid == 9 && st.st_mode & S_ISGID);
    SURE(utimensat(AT_FDCWD, "sg", t, 0) == 0 && stat("sg", &before) == 0 && before.st_mtime == 200 && put("sg/new", "") && stat("sg", &st) == 0 && st.st_mtime > 200);
    SURE(symlink("nowhere", "l") == 0 && lchown("l", 3, 4) == 0 && lstat("l", &st) == 0 && st.st_uid == 3);
    return 1;
}
static int other_kinds(void) {
    struct stat st;
    char byte = 0;
    SURE(mknod("null", S_IFCHR | 0666, makedev(1, 3)) == 0 && stat("null", &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3));
    int n = open("null", O_RDWR);
    SURE(n >= 0 && write(n, "x", 1) == 1 && read(n, &byte, 1) == 0 && close(n) == 0);
    SURE(mkfifo("pipe", 0600) == 0);
    pid_t child = fork();
    if (child == 0) {
        int w = open("pipe", O_WRONLY);
        _exit(write(w, "p", 1) != 1);
    }
    int r = open("pipe", O_RDONLY), st_child;
    SURE(read(r, &byte, 1) == 1 && byte == 'p' && read(r, &byte, 1) == 0 && waitpid(child, &st_child, 0) == child && st_child == 0 && unlink("pipe") == 0);
    struct sockaddr_un a = {AF_UNIX, "sock"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
    SURE(bind(s, (void *) &a, sizeof(a)) == 0 && listen(s, 1) == 0 && stat("sock", &st) == 0 && S_ISSOCK(st.st_mode) && connect(c, (void *) &a, sizeof(a)) == 0);
    SURE(FAILS(ENXIO, open("sock", O_RDWR)) && FAILS(EADDRINUSE, bind(socket(AF_UNIX, SOCK_STREAM, 0), (void *) &a, sizeof(a))));
    // a program is run from there
    char buf[65536];
    int in = open("/proc/self/exe", O_RDONLY), out = open("run", O_CREAT | O_WRONLY, 0755);
    for (ssize_t m; (m = read(in, buf, sizeof(buf))) > 0;)
        write(out, buf, m);
    close(in), close(out);
    child = fork();
    if (child == 0)
        execl("./run", "run", "42", NULL), _exit(1);
    SURE(waitpid(child, &st_child, 0) == child && WEXITSTATUS(st_child) == 42);
    return 1;
}
static int listing(void) {
    char name[32];
    SURE(mkdir("many", 0755) == 0 && chdir("many") == 0);
    for (int i = 0; i < 1000; i++) {
        sprintf(name, "n%d", i);
        SURE(close(open(name, O_CREAT | O_WRONLY, 0600)) == 0);
    }
    SURE(names(".") == 1002);
    // all are removed while they are listed, and each is there once
    DIR *d = opendir(".");
    struct dirent *e;
    int seen[1000] = {0}, good = 1;
    long half = 0;
    for (int n = 0; (e = readdir(d)) != NULL; n++) {
        if (e->d_name[0] == '.')
            continue;
        good &= unlink(e->d_name) == 0 && !seen[atoi(e->d_name + 1)]++;
    }
    for (int i = 0; i < 1000; i++)
        good &= seen[i] == 1;
    SURE(good && names(".") == 2);
    closedir(d);
    for (int i = 0; i < 300; i++)
        sprintf(name, "%d", i), close(open(name, O_CREAT | O_WRONLY, 0600));
    d = opendir(".");
    for (int i = 0; i < 150; i++)
        readdir(d);
    half = telldir(d);
    char next[32];
    strcpy(next, readdir(d)->d_name);
    while (readdir(d) != NULL);
    seekdir(d, half);
    SURE(strcmp(readdir(d)->d_name, next) == 0);
    rewinddir(d);
    int n = 0;
    while (readdir(d) != NULL)
        n++;
    SURE(n == 302 && closedir(d) == 0 && chdir(base) == 0);
    return 1;
}
static void *works(void *arg) {
    char a[32], b[32];
    long bad = 0;
    for (int i = 0; i < 300; i++) {
        sprintf(a, "t%ld", (long) arg), sprintf(b, "shared%d", i % 7);
        bad += !put(a, "x");
        rename(a, b);
        put(b, "y"), unlink(b);
    }
    return (void *) bad;
}
static int threads(void) {
    pthread_t t[6];
    long bad = 0;
    for (long i = 0; i < 6; i++)
        pthread_create(&t[i], NULL, works, (void *) i);
    for (int i = 0; i < 6; i++) {
        void *r;
        pthread_join(t[i], &r);
        bad += (long) r;
    }
    SURE(bad == 0);
    return 1;
}
static int options(void) {
    struct stat st;
    struct statfs fs;
    static char block[65536];
    SURE(mkdir("small", 0755) == 0 && mount("x", "small", "tmpfs", 0, "size=256k,mode=0750,uid=5,gid=6") == 0);
    SURE(stat("small", &st) == 0 && (st.st_mode & 07777) == 0750 && st.st_uid == 5 && st.st_gid == 6 && statfs("small", &fs) == 0 && fs.f_blocks * fs.f_bsize == 256 << 10);
    int f = open("small/f", O_CREAT | O_RDWR, 0600);
    long total = 0;
    ssize_t n;
    while ((n = write(f, block, sizeof(block))) > 0)
        total += n;
    if (n != -1 || errno != ENOSPC || total != 256 << 10)
        printf("  %ld bytes, then %ld %s\n", total, (long) n, strerror(errno));
    SURE(total == 256 << 10 && FAILS(ENOSPC, pwrite(f, "x", 1, total)) && pwrite(f, "x", 1, 0) == 1);
    SURE(ftruncate(f, 1000) == 0 && write(open("small/g", O_CREAT | O_WRONLY, 0600), block, 4096) == 4096 && close(f) == 0 && unlink("small/f") == 0 && put("small/h", "x"));
    SURE(FAILS(EINVAL, mount("x", "small", "tmpfs", 0, "size=nothing")) && FAILS(EBUSY, umount("small")));
    return 1;
}

int main(int argc, char **argv) {
    if (argc > 1)
        return atoi(argv[1]);
    setbuf(stdout, NULL);
    alarm(60);
    if (mkdtemp(at) == NULL || mount("none", at, "tmpfs", 0, NULL) != 0 || chdir(at) != 0)
        return printf("cannot mount: %s\n", strerror(errno)), 1;
    int (*const all[])(void) = {root_folder, contents, removing, links, renaming, owners_and_times, other_kinds, listing, threads, options};
    const char *const what[] = {"its root", "contents", "removing", "links", "renaming", "owners, modes and times", "devices, pipes, sockets, programs", "listing", "many at once", "options"};
    snprintf(base, sizeof(base), "%s/w", at);
    for (unsigned i = 0; i < sizeof(all) / sizeof(*all); i++) {
        if (i > 0)
            mkdir("w", 0777), chdir("w");
        check(what[i], all[i]());
        chdir(at);
        system("umount w/small 2>/dev/null; rm -rf w");
    }
    chdir("/");
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
