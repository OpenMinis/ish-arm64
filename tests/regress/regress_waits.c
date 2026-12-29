// Waiting calls and signals as Linux answers them, also for arguments that no
// program should give but any can: a time that is none, more descriptors than
// there are, a signal below zero. The emulator is the app's own process, so what a
// real kernel answers with an error must not end it, nor stop it, nor hand out or
// write its memory.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int good) {
    printf("%-64s %s\n", what, good ? "ok" : "FAIL");
    fflush(stdout);
    good ? passed++ : failed++;
}
// the result and errno of one call
static __attribute__((unused)) long r;
#define CALL(...) (errno = 0, r = (long) syscall(__VA_ARGS__))
#define FAILS(error, ...) (CALL(__VA_ARGS__) == -1 && errno == (error))

static void selects(void) {
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    write(pair[1], "x", 1);
    fd_set r, w;
    FD_ZERO(&r);
    FD_ZERO(&w);
    FD_SET(pair[0], &r);
    FD_SET(pair[0], &w);
    struct timeval now = {0};
    check("select(): one that can be read and written counts twice", select(pair[0] + 1, &r, &w, NULL, &now) == 2);
    close(pair[0]), close(pair[1]);
}

int main(void) {
    alarm(60);
    selects();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
