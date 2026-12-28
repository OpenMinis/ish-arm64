// open() of a FIFO, flock() and fcntl(F_SETLKW) wait while a signal comes every
// millisecond. With SA_RESTART they begin again and give no EINTR, without it
// they do. Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

static volatile int count;
static void on(int sig) { (void) sig, count++; }
static void every_ms(int flags) {
    struct sigaction action = {.sa_handler = on, .sa_flags = flags};
    sigaction(SIGALRM, &action, NULL);
    struct itimerval timer = {{0, 1000}, {0, 1000}};
    count = 0;
    setitimer(ITIMER_REAL, &timer, NULL);
}
// The end of it. Whether the call had to wait, and there were signals.
static int waited(void) {
    int saved = errno;
    struct itimerval timer = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &timer, NULL);
    errno = saved;
    return count > 5;
}
static void nap(int ms) {
    struct timespec t = {0, ms * 1000000L};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
static void join(pid_t pid) {
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

static char fifo[] = "/tmp/restart.fXXXXXX", file[] = "/tmp/restart.lXXXXXX";

static pid_t opens(int flags) {
    pid_t pid = fork();
    if (pid == 0) {
        nap(150);
        close(open(fifo, flags));
        _exit(0);
    }
    return pid;
}
// Another process has the lock, for 150 ms.
static pid_t locks(int by_flock) {
    int ready[2];
    char byte;
    if (pipe(ready) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(file, O_RDWR);
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (by_flock)
            flock(fd, LOCK_EX);
        else
            fcntl(fd, F_SETLK, &lock);
        if (write(ready[1], "", 1) == 1)
            nap(150);
        _exit(0);
    }
    if (read(ready[0], &byte, 1) != 1)
        return -1;
    close(ready[0]), close(ready[1]);
    return pid;
}

int main(void) {
    close(mkstemp(fifo)), unlink(fifo);
    int fd = mkstemp(file);
    if (fd < 0) {
        perror(file);
        return 1;
    }
    pid_t other;
    int got, fifos = mkfifo(fifo, 0600) == 0;
    if (!fifos) {
        printf("skipped: no FIFO here (%s)\n", strerror(errno));   // on a Windows host
    } else {
        other = opens(O_WRONLY);
        every_ms(SA_RESTART);
        got = open(fifo, O_RDONLY);
        check("open a FIFO to read", waited() && got >= 0);
        close(got), join(other);
        other = opens(O_RDONLY);
        every_ms(SA_RESTART);
        got = open(fifo, O_WRONLY);
        check("open a FIFO to write", waited() && got >= 0);
        close(got), join(other);
    }

    other = locks(1);
    every_ms(SA_RESTART);
    int result = flock(fd, LOCK_EX);
    check("flock", waited() && result == 0);
    flock(fd, LOCK_UN), join(other);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    other = locks(0);
    every_ms(SA_RESTART);
    result = fcntl(fd, F_SETLKW, &lock);
    check("fcntl(F_SETLKW)", waited() && result == 0);
    join(other);

    if (fifos) {
        every_ms(0);
        got = open(fifo, O_RDONLY);
        waited();
        check("open without SA_RESTART: EINTR", got == -1 && errno == EINTR);
        close(got);
    }
    other = locks(1);
    every_ms(0);
    result = flock(fd, LOCK_EX);
    waited();
    check("flock without it: EINTR", result == -1 && errno == EINTR);
    join(other);
    other = opens(O_WRONLY);
    struct timespec t = {0, 100000000};
    every_ms(SA_RESTART);
    result = nanosleep(&t, NULL);
    waited();
    check("nanosleep is never begun again", result == -1 && errno == EINTR);
    got = open(fifo, O_RDONLY);
    close(got), join(other);
    unlink(fifo), unlink(file);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
