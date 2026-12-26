// FIFO (named pipe) semantics that programs waiting with poll depend on:
// a reader sees POLLIN for data and POLLHUP once the last writer closed
// (Darwin's own FIFOs never report the hangup, so iSH carries FIFOs on
// pipes, fs/fifo.c); a blocking open waits for the other side; a
// non-blocking writer with no reader gets ENXIO; a writer whose reader is
// gone gets EPIPE; data goes through intact; O_RDWR can both write and read.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d %s)\n", __LINE__, #c, errno, strerror(errno)); exit(1); } } while (0)
static const char *path = "/tmp/regress_fifo.pipe";

static int poll1(int fd, short ev, int ms) {
    struct pollfd p = {fd, ev, 0};
    int n = poll(&p, 1, ms);
    return n > 0 ? p.revents : n;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    unlink(path);
    CHECK(mkfifo(path, 0600) == 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISFIFO(st.st_mode));

    // 1. no reader: a non-blocking writer open fails with ENXIO
    CHECK(open(path, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);

    // 2. blocking reader waits for the writer; data, then hangup through poll
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        usleep(200000);
        int w = open(path, O_WRONLY);
        if (w < 0) _exit(10);
        char buf[65536];
        memset(buf, 'x', sizeof(buf));
        size_t total = 0;
        while (total < 200000) {
            size_t want = 200000 - total < sizeof(buf) ? 200000 - total : sizeof(buf);
            ssize_t n = write(w, buf, want);
            if (n <= 0) _exit(11);
            total += n;
        }
        close(w);
        _exit(0);
    }
    int r = open(path, O_RDONLY);
    CHECK(r >= 0);
    CHECK(fstat(r, &st) == 0 && S_ISFIFO(st.st_mode));
    size_t got = 0;
    int hup = 0;
    for (int i = 0; i < 2000 && !hup; i++) {
        int ev = poll1(r, POLLIN, 1000);
        CHECK(ev > 0);
        if (ev & POLLIN) {
            char buf[32768];
            ssize_t n = read(r, buf, sizeof(buf));
            CHECK(n >= 0);
            if (n == 0) hup = 1;
            got += n;
        } else if (ev & POLLHUP) {
            char buf[16];
            CHECK(read(r, buf, sizeof(buf)) == 0);
            hup = 1;
        }
    }
    CHECK(hup && got == 200000);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(r);

    // 3. the reader gone: a writer gets EPIPE
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int rr = open(path, O_RDONLY);
        if (rr < 0) _exit(20);
        char c;
        if (read(rr, &c, 1) != 1) _exit(21);
        close(rr);
        _exit(0);
    }
    int w = open(path, O_WRONLY);
    CHECK(w >= 0);
    CHECK(write(w, "a", 1) == 1);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ssize_t n;
    for (int i = 0; i < 100; i++) {
        n = write(w, "b", 1);
        if (n < 0) break;
        usleep(10000);
    }
    CHECK(n == -1 && errno == EPIPE);
    close(w);

    // 4. O_RDWR never waits, reads back its own write, no hangup while open
    int rw = open(path, O_RDWR);
    CHECK(rw >= 0);
    CHECK(poll1(rw, POLLIN, 50) == 0);
    CHECK(write(rw, "hello", 5) == 5);
    CHECK(poll1(rw, POLLIN, 1000) & POLLIN);
    char buf[16] = {0};
    CHECK(read(rw, buf, sizeof(buf)) == 5 && memcmp(buf, "hello", 5) == 0);
    // a second reader gets what a writer puts in after the O_RDWR holder
    int nb = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(nb >= 0);
    CHECK(write(rw, "yo", 2) == 2);
    CHECK(poll1(nb, POLLIN, 1000) & POLLIN);
    CHECK(read(nb, buf, sizeof(buf)) == 2);
    close(nb);
    close(rw);

    // 5. a non-blocking reader before any writer: no hangup, no data
    nb = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(nb >= 0);
    CHECK(poll1(nb, POLLIN, 50) == 0);
    close(nb);

    unlink(path);
    printf("fifo ok\n");
    return 0;
}
