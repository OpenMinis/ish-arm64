// Socket calls as Linux answers them, also for lengths that no program should
// give but any can: below zero, or past everything. The emulator is the app's own
// process, so what a real kernel answers with an error must not end it, nor hand
// out or write its memory.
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
#include <sys/ptrace.h>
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

static void unix_names(void) {
    struct sockaddr_un name = {AF_UNIX, "/tmp/sockets-name"};
    unlink(name.sun_path);
    int s = socket(AF_UNIX, SOCK_STREAM, 0), t = socket(AF_UNIX, SOCK_STREAM, 0);
    check("bind()", bind(s, (void *) &name, sizeof(name)) == 0);
    check("bind() to a name that is taken: EADDRINUSE", bind(t, (void *) &name, sizeof(name)) < 0 && errno == EADDRINUSE);
    close(s);
    check("connect() where nobody is anymore: ECONNREFUSED", connect(t, (void *) &name, sizeof(name)) < 0 && errno == ECONNREFUSED);
    close(t);
    unlink(name.sun_path);
}

int main(void) {
    alarm(60);
    unix_names();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
