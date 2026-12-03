// Regression: ppoll's timeout below a millisecond, and select's count.
//
// sys_ppoll rounded its timespec down to poll's milliseconds, so a 500 us
// ppoll returned at once and a loop around it spun. select returned the
// number of ready fds, so an fd ready to read and to write counted once;
// Linux returns the bits set across the three sets.
//
// Usage: regress_ppoll_select
// Prints one line per case and "PASS" or "FAIL". Exit status 0 on pass.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(const char *name, int ok, long value) {
    printf("%s %s (%ld)\n", ok ? "ok  " : "FAIL", name, value);
    if (!ok)
        failures++;
}

static long now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

int main(void) {
    int pipe_fds[2];
    pipe(pipe_fds);
    struct pollfd idle = {.fd = pipe_fds[0], .events = POLLIN};
    struct timespec half_ms = {0, 500 * 1000};
    long start = now_us();
    int ready = ppoll(&idle, 1, &half_ms, NULL);
    long waited = now_us() - start;
    check("ppoll(500 us) waits about 500 us", ready == 0 && waited >= 400, waited);

    int calls = 0;
    start = now_us();
    while (now_us() - start < 100 * 1000) {
        ppoll(&idle, 1, &half_ms, NULL);
        calls++;
    }
    check("a loop of 500 us ppolls doesn't spin (calls in 100 ms)", calls <= 250, calls);

    struct timespec invalid = {0, 1000000000};
    errno = 0;
    check("ppoll with tv_nsec of a second is EINVAL", ppoll(&idle, 1, &invalid, NULL) == -1 && errno == EINVAL,
          errno);

    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    write(pair[1], "x", 1);
    fd_set readable, writable;
    FD_ZERO(&readable);
    FD_ZERO(&writable);
    FD_SET(pair[0], &readable);
    FD_SET(pair[0], &writable);
    struct timeval none = {0, 0};
    int bits = select(pair[0] + 1, &readable, &writable, NULL, &none);
    check("select counts an fd ready to read and to write twice", bits == 2, bits);

    printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
