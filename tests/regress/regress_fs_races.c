// Processes that create, remove, link and move the same names at once.
//
// On a fakefs each of these is a host call and a change of meta.db; were the
// two not kept together per path, a file would be left without its row (it
// "does not exist" but cannot be created) or a row without its file. Also a
// FIFO opened with O_CREAT, which waits for its other end and must not keep
// anybody else out meanwhile, and a rmdir that fails, during which the
// directory must not seem gone.
// Prints "PASS" or "FAIL: <why>" as its last line.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 6
#define NAMES 5
static char fail[200];
static void bad(const char *what, const char *path) {
    if (fail[0] == '\0')
        snprintf(fail, sizeof(fail), "%s %s: %s", what, path, strerror(errno));
}
static void put(const char *path) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
            _exit(1);
        close(fd);
    } else if (errno != ENOENT && errno != EISDIR && errno != ELOOP) {
        _exit(2);
    }
}

static void worker(int seed, time_t end) {
    unsigned r = seed * 7919 + 1;
    char a[64], b[64], m[64];
    while (time(NULL) < end) {
        for (int i = 0; i < 50; i++) {
            r = r * 1103515245 + 12345;
            snprintf(a, sizeof(a), "d/n%u", (r >> 16) % NAMES);
            snprintf(b, sizeof(b), "d/n%u", (r >> 20) % NAMES);
            snprintf(m, sizeof(m), "m%u/c%d", (r >> 24) % 2, seed);
            switch ((r >> 8) % 8) {
                case 0: case 1: put(a); break;
                case 2: unlink(a); break;
                case 3: rename(a, b); break;
                case 4: link(a, b); break;
                case 5: symlink("nowhere/at/all", a); break;
                case 6: put(m); unlink(m); break;
                case 7: // the directory the children above come and go in
                    rename("m0", "m1");
                    rename("m1", "m0");
                    break;
            }
        }
    }
    _exit(0);
}

int main(void) {
    char dir[] = "/tmp/fsraceXXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) < 0)
        return 1;
    mkdir("d", 0755); mkdir("m0", 0755); mkdir("full", 0755); mkdir("full/x", 0755);
    mkfifo("fifo", 0644);
    // waits for a reader that never comes until the end
    pid_t waits = fork();
    if (waits == 0)
        _exit(open("fifo", O_CREAT | O_WRONLY, 0644) < 0);
    time_t end = time(NULL) + 5;
    pid_t pids[WORKERS + 1];
    for (int i = 0; i < WORKERS; i++)
        if ((pids[i] = fork()) == 0)
            worker(i, end);
    if ((pids[WORKERS] = fork()) == 0) {
        while (time(NULL) < end)
            if (rmdir("full") == 0 || errno != ENOTEMPTY)
                _exit(4);
        _exit(0);
    }
    while (time(NULL) < end) {
        struct stat st;
        if (stat("full", &st) < 0)
            bad("a directory rmdir could not remove was gone", "full");
        if (stat("fifo", &st) < 0)
            bad("stat", "fifo");
    }
    for (int i = 0; i <= WORKERS; i++) {
        int status;
        waitpid(pids[i], &status, 0);
        if (status != 0 && fail[0] == '\0')
            snprintf(fail, sizeof(fail), "worker %d: status %#x", i, status);
    }
    int r = open("fifo", O_RDONLY | O_NONBLOCK), status;
    waitpid(waits, &status, 0);
    if (status != 0)
        bad("open", "fifo");
    close(r);

    // every name can be made, seen and removed; then the directories are empty
    char p[64];
    for (int i = 0; i < NAMES; i++) {
        struct stat st;
        snprintf(p, sizeof(p), "d/n%d", i);
        if (unlink(p) < 0 && errno != ENOENT)
            bad("unlink", p);
        int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0)
            bad("create", p);
        close(fd);
        if (stat(p, &st) < 0 || (st.st_mode & 07777) != 0600 || st.st_nlink != 1)
            bad("stat", p);
        if (unlink(p) < 0)
            bad("unlink", p);
    }
    if (rmdir("d") < 0)
        bad("rmdir", "d");
    if (rename("m1", "m0") < 0 && errno != ENOENT)
        bad("rename", "m1");
    for (int i = 0; i < WORKERS; i++) {
        snprintf(p, sizeof(p), "m0/c%d", i);
        if (unlink(p) < 0 && errno != ENOENT)
            bad("unlink", p);
        int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0)
            bad("create", p);
        close(fd);
        unlink(p);
    }
    if (rmdir("m0") < 0)
        bad("rmdir", "m0");
    unlink("fifo"); rmdir("full/x"); rmdir("full"); rmdir(dir);
    if (fail[0]) {
        printf("FAIL: %s\n", fail);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
