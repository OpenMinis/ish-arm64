// [T-ish-openat-inode-early-ref] A successful open() must yield a working fd
// even when another process is unlinking and recreating that very path
// concurrently: fstat() on it must succeed (Linux keeps the inode alive; fakefs
// must keep its metadata row until the last close). This is the interleaving
// the 2019 inodes_lock fix (d57b6d26) guards, re-run at high rate.
//
// Build for the guest (static): aarch64-linux-musl-gcc -static -O0 -o race regress_open_unlink_race.c
// Run inside iSH:              ish -f <rootfs> /bin/sh -c 'cat >/tmp/race; chmod +x /tmp/race; /tmp/race' < race
// Exit 0 when every worker saw only clean opens; 1 otherwise.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PATH "/tmp/open_unlink_race"
#define WORKERS 8
#define ITERS 3000
static time_t deadline;     // of the workers
static volatile int *over;  // how many of them are done

static int worker(void) {
    int bad = 0, opened = 0;
    // On a busy machine all of them may fall in one of the moments without a file: on until it was there at least once.
    for (int i = 0; i < ITERS || (opened == 0 && time(NULL) < deadline); i++) {
        int fd = open(PATH, O_RDONLY);
        if (fd < 0) {
            if (errno == ENOENT) continue;   // raced the unlink: legitimate
            printf("worker: open failed: %s\n", strerror(errno)); bad++; continue;
        }
        opened++;
        struct stat st;
        if (fstat(fd, &st) < 0) { printf("DOOMED FD: fstat after successful open: %s\n", strerror(errno)); bad++; }
        char b;
        if (read(fd, &b, 1) < 0) { printf("worker: read on open fd: %s\n", strerror(errno)); bad++; }
        close(fd);
    }
    if (opened == 0) { printf("worker: never opened the file (test not exercised)\n"); return 1; }
    return bad;
}

int main(void) {
    int fd = open(PATH, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) { perror("create"); return 1; }
    write(fd, "x", 1); close(fd);
    deadline = time(NULL) + 20;
    over = mmap(NULL, sizeof(*over), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid_t pids[WORKERS];
    for (int w = 0; w < WORKERS; w++) {
        pids[w] = fork();
        if (pids[w] == 0) {
            int bad = worker();
            __atomic_fetch_add(over, 1, __ATOMIC_SEQ_CST);
            _exit(bad ? 1 : 0);
        }
    }
    for (int i = 0; i < ITERS || (*over < WORKERS && time(NULL) <= deadline); i++) {   // churn: the deletion side of the race
        unlink(PATH);
        int f = open(PATH, O_CREAT | O_WRONLY, 0644);
        if (f >= 0) { write(f, "y", 1); close(f); }
    }
    int fails = 0;
    for (int w = 0; w < WORKERS; w++) {
        int st; waitpid(pids[w], &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
    }
    unlink(PATH);
    printf("open_unlink_race: %d/%d workers clean\n", WORKERS - fails, WORKERS);
    return fails ? 1 : 0;
}
