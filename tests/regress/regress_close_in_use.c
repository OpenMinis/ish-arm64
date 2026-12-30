// A call that waits goes on with the file it was given when another thread
// closes the number meanwhile, as in Linux: read() from a pipe and recv() from
// a socket get what comes afterwards. The kernel used the file without a
// reference, after it had been freed.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int failed, passed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    ok ? passed++ : failed++;
}

enum how { READ, READV, RECV };
struct wait { int fd; enum how how; char buf[8]; ssize_t got; int err; };
static void *waits(void *arg) {
    struct wait *w = arg;
    struct iovec iov = {w->buf, sizeof(w->buf)};
    w->got = w->how == READ ? read(w->fd, w->buf, sizeof(w->buf)) : w->how == READV ? readv(w->fd, &iov, 1) : recv(w->fd, w->buf, sizeof(w->buf), 0);
    w->err = w->got < 0 ? errno : 0;
    return NULL;
}

static int one(enum how how) {
    int ends[2], late = 0;
again:
    if (how == RECV ? socketpair(AF_UNIX, SOCK_STREAM, 0, ends) : pipe(ends))
        return 0;
    struct wait w = {.fd = ends[0], .how = how};
    pthread_t thread;
    pthread_create(&thread, NULL, waits, &w);
    usleep(20000);
    close(ends[0]);
    int other = dup(1);     // takes the number
    int sent = write(ends[1], "still", 5) == 5;
    pthread_join(thread, NULL);
    close(other);
    close(ends[1]);
    // The host was busy, and the thread had not begun to wait yet.
    if (w.err == EBADF && late++ < 20)
        goto again;
    return sent && w.got == 5 && memcmp(w.buf, "still", 5) == 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    const char *names[] = {"read() from a pipe that is closed meanwhile", "readv() likewise", "recv() from a socket likewise"};
    for (enum how how = READ; how <= RECV; how++) {
        int ok = 1;
        for (int i = 0; i < 10; i++)
            ok &= one(how);
        check(names[how], ok);
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
