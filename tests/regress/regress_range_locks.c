// Locks of parts of a file (fcntl): two processes with ranges that do not touch do not hinder each other, those that do are
// told whose lock it is and where, also far into the file, as SQLite uses them (0x40000000 and on).
// Passes on hardware; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-60s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }
static int with(int fd, int cmd, int type, off_t start, off_t len, struct flock *out) {
    struct flock l; memset(&l, 0x55, sizeof(l));
    l.l_type = type; l.l_whence = SEEK_SET; l.l_start = start; l.l_len = len; l.l_pid = 0;
    int r = fcntl(fd, cmd, &l); if (out) *out = l; return r < 0 ? -errno : r;
}
int main(void) {
    char name[] = "/tmp/ranges.XXXXXX"; int fd = mkstemp(name), go[2], ready[2]; pipe(go); pipe(ready);
    pid_t holder = fork();
    if (holder == 0) {
        int own = open(name, O_RDWR); char b; close(go[1]);
        with(own, F_SETLK, F_WRLCK, 0x40000001, 1, NULL);           // SQLite's "reserved"
        with(own, F_SETLK, F_RDLCK, 0x40000002, 510, NULL);         // "shared"
        with(own, F_SETLK, F_WRLCK, 0x700000000ll, 100, NULL);
        write(ready[1], "", 1); read(go[0], &b, 1); _exit(0);
    }
    char b; read(ready[0], &b, 1); struct flock l;
    check("another shared lock beside a reserved one", with(fd, F_SETLK, F_RDLCK, 0x40000002, 510, NULL) == 0);
    check("the pending byte is free", with(fd, F_SETLK, F_WRLCK, 0x40000000, 1, NULL) == 0);
    int r = with(fd, F_SETLK, F_WRLCK, 0x40000001, 1, NULL);
    check("the reserved one is not", r == -EAGAIN || r == -EACCES);
    check("the start of the file is free", with(fd, F_SETLK, F_WRLCK, 0, 4096, NULL) == 0);
    r = with(fd, F_GETLK, F_WRLCK, 0x700000032ll, 1, &l);
    check("who has one beyond 4 GB, and where", r == 0 && l.l_type == F_WRLCK && l.l_start == 0x700000000ll && l.l_len == 100 && l.l_pid == holder && l.l_whence == SEEK_SET);
    r = with(fd, F_GETLK, F_WRLCK, 0x700000064ll, 5, &l);
    check("nobody has the one after it", r == 0 && l.l_type == F_UNLCK && l.l_start == 0x700000064ll && l.l_len == 5);
    check("beyond 4 GB beside it", with(fd, F_SETLK, F_WRLCK, 0x700000064ll, 0, NULL) == 0);
    close(go[1]); waitpid(holder, NULL, 0);
    check("free when its process has ended", with(fd, F_SETLK, F_WRLCK, 0x40000001, 1, NULL) == 0);
    unlink(name);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
