// Regression: SO_RCVTIMEO and SO_SNDTIMEO as a 64-bit libc numbers them.
//
// aarch64 glibc and musl pass Linux's original numbers (20, 21) with a
// 64-bit timeval; only the newer ones (66, 67) were translated, so every
// setsockopt(SO_RCVTIMEO) failed with EINVAL. The receive timeout must also
// take effect: a recv on an idle socket returns EAGAIN after it.
//
// Usage: regress_sockopt_rcvtimeo
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static long elapsed_ms(struct timespec start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
}

int main(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) {
        printf("FAIL socketpair\n");
        return 1;
    }
    struct timeval timeout = {0, 200 * 1000};
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
        printf("FAIL setsockopt(SO_RCVTIMEO = %d): errno %d\n", SO_RCVTIMEO, errno);
        return 1;
    }
    if (setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
        printf("FAIL setsockopt(SO_SNDTIMEO = %d): errno %d\n", SO_SNDTIMEO, errno);
        return 1;
    }

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    char byte;
    ssize_t got = recv(pair[0], &byte, 1, 0);
    long waited = elapsed_ms(start);
    if (got != -1 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        printf("FAIL recv on an idle socket returned %zd, errno %d\n", got, errno);
        return 1;
    }
    if (waited < 150 || waited > 5000) {
        printf("FAIL recv timed out after %ld ms, not about 200\n", waited);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
