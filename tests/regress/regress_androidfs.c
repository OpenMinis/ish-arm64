// androidfs, on a provider that behaves like Android's (androidfs_host.c); started by
// run_androidfs.sh: regress_androidfs MOUNTED HOST CONTROL, where HOST is the same
// folder as the host has it, and CONTROL has the files "log" and "fail".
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *top, *host, *control;
static int passed, failed;
static void check(const char *what, int (*test)(void)) {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        alarm(40);
        _exit(chdir(top) == 0 && test());
    }
    int st = 0;
    waitpid(child, &st, 0);
    if (st != 1 << 8) {     // nothing of it for the next one
        char cmd[600];
        snprintf(cmd, sizeof(cmd), "ls -RA %s | head -20; rm -rf %s/* %s/.[!.]*; sleep 1.1", host, host, host);
        system(cmd);
    }
    printf("%-60s %s\n", what, st == 1 << 8 ? "ok" : "FAIL");
    if (st == 1 << 8) passed++; else failed++;
}
#define FAILS(want, call) (errno = 0, (long) (call) == -1 && errno == (want))
#define SURE(what) do { errno = 0; if (!(what)) { int e_ = errno; printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(e_)); fflush(stdout); return 0; } } while (0)

static const char *h(const char *name) {       // on the host
    static char paths[4][512];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, 512, "%s/%s", host, name);
    return path;
}
static int put(const char *path, const char *text) {
    int f = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644), n = strlen(text);
    if (f < 0)
        return 0;
    int ok = write(f, text, n) == n;
    return close(f) == 0 && ok;
}
static int says(const char *path, const char *text) {
    char buf[256];
    int f = open(path, O_RDONLY), n = f < 0 ? -1 : read(f, buf, 255);
    if (f >= 0)
        close(f);
    if (n < 0)
        return 0;
    buf[n] = 0;
    return strcmp(buf, text) == 0;
}
static int count(const char *path) {           // names in it
    DIR *d = opendir(path);
    int n = 0;
    if (d == NULL)
        return -1;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        n += strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
    closedir(d);
    return n;
}
static int there(const char *path) { struct stat st; return lstat(path, &st) == 0; }
static int size(const char *path) { struct stat st; return stat(path, &st) == 0 ? (int) st.st_size : -1; }
static void fail(const char *what) {
    char path[512];
    snprintf(path, sizeof(path), "%s/fail", control);
    if (what == NULL)
        unlink(path);
    else
        put(path, what);
}
static int asked(const char *what) {           // how often since the last time; NULL: anything
    char path[512], line[1024];
    snprintf(path, sizeof(path), "%s/log", control);
    FILE *f = fopen(path, "r");
    int n = 0;
    while (f != NULL && fgets(line, sizeof(line), f))
        n += what == NULL || (strncmp(line, what, strlen(what)) == 0 && line[strlen(what)] == ' ');
    if (f != NULL)
        fclose(f);
    return n;
}
static void forget(void) {
    char path[512];
    snprintf(path, sizeof(path), "%s/log", control);
    put(path, "");
}

static int files(void) {
    char buf[16] = "";
    struct stat st;
    SURE(put("a", "hello") && says("a", "hello") && says(h("a"), "hello") && size("a") == 5);
    int f = open("a", O_RDWR | O_APPEND);
    SURE(write(f, " all", 4) == 4 && size("a") == 9 && fstat(f, &st) == 0 && st.st_size == 9 && pread(f, buf, 4, 6) == 3 && lseek(f, 0, SEEK_SET) == 0 && read(f, buf, 5) == 5 && memcmp(buf, "hello", 5) == 0);
    close(f);
    SURE(says("a", "hello all") && FAILS(EEXIST, open("a", O_CREAT | O_EXCL | O_WRONLY, 0644)) && truncate("a", 4) == 0 && says("a", "hell") && size("a") == 4);
    // to the end, whoever else writes, and also if that is asked for later
    f = open("a", O_WRONLY | O_APPEND);
    int g = open("a", O_RDWR);
    SURE(write(f, "1", 1) == 1 && write(g, "H", 1) == 1 && write(f, "2", 1) == 1 && says("a", "Hell12") && fcntl(g, F_GETFL) == (O_RDWR | (fcntl(g, F_GETFL) & O_LARGEFILE)) && (fcntl(f, F_GETFL) & (O_APPEND | O_ACCMODE)) == (O_APPEND | O_WRONLY));
    SURE(fcntl(g, F_SETFL, O_APPEND) == 0 && fcntl(g, F_GETFL) & O_APPEND && write(g, "3", 1) == 1 && write(f, "4", 1) == 1 && write(g, "5", 1) == 1 && says("a", "Hell12345") && fcntl(g, F_SETFL, 0) == 0 && lseek(g, 0, SEEK_SET) == 0 && write(g, "h", 1) == 1 && says("a", "hell12345") && ftruncate(g, 4) == 0);
    close(f), close(g);
    f = open("a", O_WRONLY);
    SURE(FAILS(EBADF, read(f, buf, 1)) && FAILS(EBADF, pread(f, buf, 1, 0)) && (fcntl(f, F_GETFL) & O_ACCMODE) == O_WRONLY && ftruncate(f, 2) == 0 && fstat(f, &st) == 0 && st.st_size == 2);
    close(f);
    f = open("a", O_RDONLY);
    SURE(FAILS(EBADF, write(f, "x", 1)));
    close(f);
    f = open("m", O_CREAT | O_RDWR, 0600);
    SURE(ftruncate(f, 10000) == 0);
    char *m = mmap(NULL, 10000, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
    SURE(m != MAP_FAILED);
    strcpy(m + 5000, "mapped");
    SURE(msync(m, 10000, MS_SYNC) == 0 && pread(f, buf, 6, 5000) == 6 && memcmp(buf, "mapped", 6) == 0 && size(h("m")) == 10000);
    munmap(m, 10000), close(f);
    SURE(FAILS(ENOENT, open("none", O_RDONLY)) && FAILS(ENOENT, open("none/x", O_CREAT | O_WRONLY, 0644)) && FAILS(ENOTDIR, open("a/x", O_RDONLY)) && FAILS(EISDIR, open(".", O_WRONLY)));
    SURE(unlink("a") == 0 && unlink("m") == 0 && !there("a") && !there(h("a")) && FAILS(ENOENT, unlink("a")) && mknod("node", S_IFREG | 0644, 0) == 0 && size("node") == 0 && unlink("node") == 0 && count(".") == 0);
    return 1;
}
static int folders(void) {
    SURE(mkdir("d", 0755) == 0 && FAILS(EEXIST, mkdir("d", 0755)) && mkdir("d/e", 0755) == 0 && mkdir("d/e/f", 0755) == 0 && put("d/e/f/x", "deep") && says(h("d/e/f/x"), "deep"));
    SURE(count("d") == 1 && count("d/e/f") == 1 && FAILS(ENOTEMPTY, rmdir("d")) && FAILS(EISDIR, unlink("d")) && FAILS(ENOTDIR, rmdir("d/e/f/x")) && there(h("d/e/f/x")));
    SURE(unlink("d/e/f/x") == 0 && count("d/e/f") == 0);
    // the host puts something in, which is not known here yet: it must not go
    SURE(put(h("d/e/f/new"), "of the host") && FAILS(ENOTEMPTY, rmdir("d/e/f")) && says(h("d/e/f/new"), "of the host") && says("d/e/f/new", "of the host"));
    SURE(unlink("d/e/f/new") == 0 && rmdir("d/e/f") == 0 && rmdir("d/e") == 0 && rmdir("d") == 0 && count(".") == 0 && FAILS(EBUSY, rmdir(top)));
    return 1;
}
static int names(void) {
    char longer[300];
    memset(longer, 'x', 299), longer[299] = 0;
    SURE(put("name.txt", "small") && FAILS(EEXIST, open("NAME.txt", O_CREAT | O_WRONLY, 0644)) && FAILS(EEXIST, mkdir("Name.txt", 0755)) && count(h("")) == 1);
    // one that the host has made, and nobody here knows
    SURE(count(".") == 1 && put(h("later"), "of the host") && FAILS(EEXIST, open("later", O_CREAT | O_EXCL | O_WRONLY, 0644)) && says(h("later"), "of the host") && says("later", "of the host") && !there(h("later (1)")));
    SURE(put("other", "o") && FAILS(EEXIST, rename("other", "NAME.TXT")) && says("other", "o") && says("name.txt", "small") && count(h("")) == 3);
    SURE(FAILS(EINVAL, open("a:b", O_CREAT | O_WRONLY, 0644)) && FAILS(EINVAL, rename("other", "a?b")) && says("other", "o") && FAILS(ENAMETOOLONG, open(longer, O_CREAT | O_WRONLY, 0644)));
    SURE(put("ü 日本 'q' %41", "strange") && says(h("ü 日本 'q' %41"), "strange") && unlink("ü 日本 'q' %41") == 0);
    SURE(unlink("name.txt") == 0 && unlink("other") == 0 && unlink("later") == 0 && count(h("")) == 0);
    return 1;
}
static int renames(void) {
    SURE(mkdir("p", 0755) == 0 && mkdir("q", 0755) == 0 && put("p/a", "a") && rename("p/a", "p/b") == 0 && says("p/b", "a") && !there("p/a") && says(h("p/b"), "a"));
    SURE(put("p/old", "old") && rename("p/b", "p/old") == 0 && says("p/old", "a") && count(h("p")) == 1);
    SURE(rename("p/old", "q/old") == 0 && says("q/old", "a") && count("p") == 0 && rename("q/old", "p/new") == 0 && says("p/new", "a") && count("q") == 0);
    SURE(put("q/x", "x") && rename("p/new", "q/x") == 0 && says("q/x", "a") && count(h("q")) == 1 && count(h("p")) == 0);
    // with one that is open, and one of the same name on the way
    SURE(put("p/x", "stays") && put("q/y", "y"));
    int f = open("q/x", O_RDWR);
    char link[300] = "", path[64], want[300];
    SURE(rename("q/x", "p/y") == 0 && says("p/x", "stays") && says("p/y", "a") && write(f, "b", 1) == 1 && says("p/y", "b") && says(h("p/y"), "b"));
    sprintf(path, "/proc/self/fd/%d", f), sprintf(want, "%s/p/y", top);
    SURE(readlink(path, link, 299) > 0 && strcmp(link, want) == 0 && unlink("p/y") == 0 && write(f, "c", 1) == 1);
    memset(link, 0, 300);
    SURE(readlink(path, link, 299) > 0 && strstr(link, "/p/y (deleted)") != NULL);
    close(f);
    // folders: all below has other ids then
    SURE(mkdir("p/in", 0755) == 0 && mkdir("p/in/deep", 0755) == 0 && put("p/in/deep/z", "z") && rename("p/in", "q/out") == 0 && says("q/out/deep/z", "z") && put("q/out/deep/w", "w") && says(h("q/out/deep/w"), "w"));
    SURE(chdir("q/out/deep") == 0 && rename("../../../q", "../../../r") == 0 && says("z", "z") && put("v", "v") && says(h("r/out/deep/v"), "v"));
    char cwd[300];
    sprintf(want, "%s/r/out/deep", top);
    SURE(getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, want) == 0 && chdir(top) == 0);
    SURE(FAILS(EINVAL, rename("r", "r/out/r")) && FAILS(ENOTEMPTY, rename("p", "r")) && mkdir("empty", 0755) == 0 && rename("r", "empty") == 0 && says("empty/out/deep/z", "z") && !there("r"));
    SURE(put("file", "f") && FAILS(EISDIR, rename("file", "empty")) && FAILS(ENOTDIR, rename("empty", "file")) && FAILS(ENOENT, rename("none", "file")) && says("file", "f") && rename("file", "file") == 0);
    SURE(FAILS(EEXIST, syscall(276, AT_FDCWD, "file", AT_FDCWD, "p/x", 1)) && says("p/x", "stays"));
    SURE(says("empty/y", "y") && unlink("empty/y") == 0 && unlink("empty/out/deep/z") == 0 && unlink("empty/out/deep/w") == 0 && unlink("empty/out/deep/v") == 0 && rmdir("empty/out/deep") == 0 && rmdir("empty/out") == 0 && rmdir("empty") == 0 && unlink("file") == 0 && unlink("p/x") == 0 && rmdir("p") == 0 && count(h("")) == 0);
    return 1;
}
// Whichever step fails: both files are there afterwards, under their names, or the
// new one has taken the place, and there is nothing else.
static int failures(void) {
    static const char *const when[] = {"rename", "rename+1", "rename+2", "rename+3", "move", "remove"};
    SURE(mkdir("p", 0755) == 0 && mkdir("q", 0755) == 0);
    for (unsigned i = 0; i < sizeof(when) / sizeof(*when); i++) {
        for (int other = 0; other < 2; other++) {
            const char *to = other ? "q/to" : "p/to";
            SURE(put("p/from", "new") && put(to, "old"));
            fail(when[i]);
            int r = rename("p/from", to), e = errno;
            fail(NULL);
            usleep(1100000);        // from the host
            int moved = says(to, "new") && !there("p/from"), stayed = says(to, "old") && says("p/from", "new");
            if (!moved && !stayed) {
                printf("  %s, %s: %d (%s); ", when[i], other ? "to another folder" : "in one", r, strerror(e));
                fflush(stdout);
                system("ls -A p q | tr '\\n' ' '; echo");
            }
            SURE(r == 0 ? moved : stayed);
            // (what could not be removed is left under a name of its own)
            if (strcmp(when[i], "remove") != 0)
                SURE(count(h("p")) + count(h("q")) == (r == 0 ? 1 : 2));
            system("rm -rf p/* p/.[!.]* q/* q/.[!.]*");
            SURE(count("p") == 0 && count("q") == 0);
        }
    }
    fail("create"); SURE(FAILS(EIO, open("x", O_CREAT | O_WRONLY, 0644))); fail(NULL);
    SURE(rmdir("p") == 0 && rmdir("q") == 0 && count(h("")) == 0);
    return 1;
}
static int by_others(void) {
    SURE(put("a", "1") && mkdir("d", 0755) == 0 && put("d/x", "x") && count(".") == 2 && !there("b"));
    SURE(put(h("b"), "of the host") && put(h("a"), "longer") && unlink(h("d/x")) == 0);
    usleep(1200000);
    SURE(says("b", "of the host") && size("a") == 6 && !there("d/x") && count(".") == 3);
    // another folder in the place of the one that is known
    SURE(rename(h("d"), h("moved")) == 0 && mkdir(h("d"), 0755) == 0 && put(h("d/other"), "other"));
    usleep(1200000);
    SURE(says("d/other", "other") && count("moved") == 0 && count(".") == 4);
    // what is gone at once, before anybody looks again
    SURE(count(".") == 4 && unlink(h("b")) == 0 && FAILS(ENOENT, open("b", O_RDONLY)) && !there("b"));
    // and what the host says at once
    char changed[512];
    snprintf(changed, sizeof(changed), "%s/changed", control);
    SURE(!there("told") && put(h("told"), "told") && put(changed, ""));
    for (int i = 0; i < 50 && there(changed); i++)
        usleep(10000);
    SURE(says("told", "told") && unlink("told") == 0);
    SURE(unlink("d/other") == 0 && rmdir("d") == 0 && rmdir("moved") == 0 && unlink("a") == 0 && count(h("")) == 0);
    return 1;
}
static int not_there(void) {
    struct stat st;
    struct statfs fs;
    SURE(put("a", "a") && stat("a", &st) == 0 && (st.st_mode & 07777) == 0644 && st.st_uid == 0 && st.st_nlink == 1 && st.st_ino != 0);
    SURE(FAILS(EPERM, symlink("a", "l")) && FAILS(EPERM, link("a", "l")) && FAILS(EPERM, mkfifo("l", 0644)) && FAILS(EPERM, chmod("a", 0600)) && chmod("a", 0644) == 0 && FAILS(EPERM, chown("a", 5, 5)) && chown("a", 0, 0) == 0 && count(h("")) == 1);
    struct timespec t[2] = {{1000000000, 0}, {1000000000, 0}};
    SURE(utimensat(AT_FDCWD, "a", t, 0) == 0 && stat("a", &st) == 0 && st.st_mtime == 1000000000 && utimensat(AT_FDCWD, "a", NULL, 0) == 0 && stat("a", &st) == 0 && st.st_mtime > 1000000000);
    SURE(statfs(".", &fs) == 0 && fs.f_blocks == (64ll << 30) / 4096 && fs.f_bavail == (5ll << 30) / 4096 && FAILS(EACCES, execl("./a", "a", NULL)));
    SURE(chmod(h("a"), 0444) == 0);
    usleep(1200000);
    SURE(stat("a", &st) == 0 && (st.st_mode & 0222) == 0 && FAILS(EACCES, open("a", O_WRONLY)) && says("a", "a") && chmod(h("a"), 0644) == 0);
    usleep(1200000);
    SURE(unlink("a") == 0);
    return 1;
}
static int few_questions(void) {
    char name[32];
    struct stat st;
    SURE(mkdir("many", 0755) == 0);
    forget();
    for (int i = 0; i < 200; i++) {
        sprintf(name, "many/f%d", i);
        SURE(put(name, "x"));
    }
    int all = asked(NULL);
    if (all > 420)
        printf("  200 files made: %d questions\n", all);
    SURE(all <= 420);
    usleep(1200000);
    forget();
    DIR *d = opendir("many");
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        n += fstatat(dirfd(d), e->d_name, &st, 0) == 0;
    closedir(d);
    if (asked(NULL) > 4)
        printf("  a list with details of 200: %d questions\n", asked(NULL));
    SURE(n == 202 && asked(NULL) <= 4 && asked("list") >= 1);
    SURE(system("rm -r many") == 0 && count(h("")) == 0);
    return 1;
}
static void *busy(void *arg) {
    long me = (long) arg;
    unsigned seed = me;
    char a[64], b[64];
    for (int i = 0; i < 60; i++) {
        sprintf(a, "s%u/f%u", rand_r(&seed) % 3, rand_r(&seed) % 6), sprintf(b, "s%u/f%u", rand_r(&seed) % 3, rand_r(&seed) % 6);
        int f;
        switch (rand_r(&seed) % 6) {
            case 0: case 1: f = open(a, O_CREAT | O_RDWR, 0644); if (f >= 0) write(f, a, strlen(a)), close(f); break;
            case 2: rename(a, b); break;
            case 3: unlink(a); break;
            case 4: count("s1"), size(a); break;
            case 5: sprintf(a, "s%u", rand_r(&seed) % 3), rename(a, "s9"), rename("s9", a); break;
        }
    }
    return NULL;
}
static int at_once(void) {
    pthread_t t[8];
    mkdir("s0", 0755), mkdir("s1", 0755), mkdir("s2", 0755);
    for (long i = 0; i < 8; i++)
        pthread_create(&t[i], NULL, busy, (void *) i);
    for (int i = 0; i < 8; i++)
        pthread_join(t[i], NULL);
    usleep(1200000);
    // both sides agree on what there is
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "(find . | sort) > /tmp/androidfs.1; (cd %s; find . | sort) > /tmp/androidfs.2; cmp /tmp/androidfs.1 /tmp/androidfs.2 && ! grep '~\\|(1)' /tmp/androidfs.2; r=$?; rm -f /tmp/androidfs.[12]; exit $r", host);
    SURE(system(cmd) == 0 && system("rm -r s*") == 0 && count(h("")) == 0);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 4)
        return 2;
    top = argv[1], host = argv[2], control = argv[3];
    fail(NULL);
    check("files", files);
    check("folders", folders);
    check("names that are taken, and bad ones", names);
    check("renaming", renames);
    check("when a step fails", failures);
    check("what others change", by_others);
    check("what there is not", not_there);
    check("few questions", few_questions);
    check("many at once", at_once);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
