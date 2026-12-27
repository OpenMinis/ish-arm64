// FIFO (named pipe) semantics that programs waiting with poll depend on:
// a reader sees POLLIN for data and POLLHUP once the last writer closed
// (Darwin's own FIFOs never report the hangup, fs/fifo.c does); a blocking
// open waits for the other side; a non-blocking writer with no reader gets
// ENXIO; a writer whose reader is gone gets EPIPE; data goes through intact;
// O_RDWR can both write and read. An open that waits is over when the other
// side has been, gone again or not, and one descriptor outlives any number
// of others on the other side.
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

static volatile int step;
static void on_alarm(int sig) {
    (void) sig;
    static char msg[] = "FAIL: step 0, an open or a read never came back\n";
    msg[11] += step;
    if (write(1, msg, sizeof(msg) - 1) < 0) {}
    _exit(1);
}

// `echo hi > path`: open, write, gone
static pid_t short_writer(const char *data) {
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        int w = open(path, O_WRONLY);
        if (w < 0 || write(w, data, strlen(data)) != (ssize_t) strlen(data)) _exit(30);
        close(w);
        _exit(0);
    }
    return child;
}

static void finish(pid_t child) {
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, on_alarm);
    alarm(60);
    unlink(path);
    CHECK(mkfifo(path, 0600) == 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && S_ISFIFO(st.st_mode));

    step = 1;
    // 1. no reader: a non-blocking writer open fails with ENXIO
    CHECK(open(path, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);

    step = 2;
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

    step = 3;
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

    step = 4;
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

    step = 5;
    // 5. a non-blocking reader before any writer: no hangup, no data
    nb = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(nb >= 0);
    CHECK(poll1(nb, POLLIN, 50) == 0);
    close(nb);

    step = 6;
    // 6. a writer that has come and gone before the waiting reader runs
    // again: the reader's open is over and the data is there. (Not many more
    // rounds: Darwin itself loses an end of file in ten thousand, see
    // fs/fifo.c.)
    for (int i = 0; i < 40; i++) {
        child = short_writer("hi");
        r = open(path, O_RDONLY);
        CHECK(r >= 0);
        CHECK(read(r, buf, sizeof(buf)) == 2 && memcmp(buf, "hi", 2) == 0);
        CHECK(read(r, buf, sizeof(buf)) == 0);
        close(r);
        finish(child);
    }

    step = 7;
    // 7. the same for a waiting writer. A reader that came before the writer
    // got as far as open is none it waits for, so a busy machine may miss some
    int missed = 0;
    for (int i = 0; i < 60; i++) {
        int done[2];
        CHECK(pipe(done) == 0);
        child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            w = open(path, O_WRONLY);
            _exit(w < 0 || write(done[1], "", 1) != 1);
        }
        usleep(5000);
        for (int tries = 0; ; tries++) {
            close(open(path, O_RDONLY | O_NONBLOCK));
            if (poll1(done[0], POLLIN, 500) & POLLIN)
                break;
            missed += tries == 0;
        }
        close(done[0]);
        close(done[1]);
        finish(child);
    }
    CHECK(missed <= 6);

    step = 8;
    // 8. one reader, writers that come and go: end of file after each, what
    // the first left unread stays in front of the second's
    child = short_writer("abc");
    r = open(path, O_RDONLY);
    CHECK(r >= 0);
    finish(child);
    CHECK(read(r, buf, 1) == 1 && buf[0] == 'a');
    finish(short_writer("def"));
    CHECK(read(r, buf, sizeof(buf)) == 5 && memcmp(buf, "bcdef", 5) == 0);
    CHECK(read(r, buf, sizeof(buf)) == 0);
    CHECK(poll1(r, POLLIN, 1000) == POLLHUP);
    child = fork();   // a poll that began before the last writer went
    CHECK(child >= 0);
    if (child == 0) {
        w = open(path, O_WRONLY);
        usleep(200000);
        _exit(w < 0);
    }
    for (int i = 0; i < 1000 && poll1(r, POLLIN, 0) == POLLHUP; i++)
        usleep(1000);
    CHECK(poll1(r, POLLIN, 10000) == POLLHUP);
    finish(child);
    // O_NONBLOCK of one reader is not the other's
    nb = open(path, O_RDONLY | O_NONBLOCK);
    CHECK(nb >= 0);
    CHECK(!(fcntl(r, F_GETFL) & O_NONBLOCK) && fcntl(nb, F_GETFL) & O_NONBLOCK);
    w = open(path, O_WRONLY);
    CHECK(w >= 0);
    CHECK(read(nb, buf, sizeof(buf)) == -1 && errno == EAGAIN);
    child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        usleep(100000);
        _exit(write(w, "late", 4) != 4);
    }
    CHECK(read(r, buf, sizeof(buf)) == 4);
    finish(child);
    close(nb);

    step = 9;
    // 9. one writer, readers that come and go
    close(r);
    CHECK(write(w, "x", 1) == -1 && errno == EPIPE);
    CHECK(poll1(w, POLLOUT, 1000) & POLLERR);
    r = open(path, O_RDONLY);
    CHECK(r >= 0);
    CHECK(write(w, "again", 5) == 5);
    CHECK(read(r, buf, sizeof(buf)) == 5 && memcmp(buf, "again", 5) == 0);
    close(w);
    close(r);

    unlink(path);
    printf("fifo ok\n");
    return 0;
}
