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

static char big[1 << 20];
static void waiting(void) {
    struct pollfd p = {.fd = -1};
    check("poll of 1 G descriptors", FAILS(EINVAL, SYS_ppoll, &p, 1u << 30, NULL, NULL, 8));
    struct timespec none = {0, 0}, bad = {0, 2000000000}, before = {-1, 0};
    check("select of less than nothing", FAILS(EINVAL, SYS_pselect6, -1, NULL, NULL, NULL, &none, NULL));
    check("select of 2 G", CALL(SYS_pselect6, INT_MAX, NULL, NULL, NULL, &none, NULL) == 0);
    int e = epoll_create1(0), f = eventfd(1, 0);
    struct epoll_event ev = {.events = EPOLLIN}, *evs = (void *) big;
    epoll_ctl(e, EPOLL_CTL_ADD, f, &ev);
    check("epoll with room for 1 M", CALL(SYS_epoll_pwait, e, evs, 1 << 20, 0, NULL, 8) == 1);
    check("epoll with room for none", FAILS(EINVAL, SYS_epoll_pwait, e, evs, 0, 0, NULL, 8));
    close(e), close(f);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    check("sigtimedwait with a time that is none", FAILS(EINVAL, SYS_rt_sigtimedwait, &set, NULL, &bad, 8) && FAILS(EINVAL, SYS_rt_sigtimedwait, &set, NULL, &before, 8));
    check("nanosleep", FAILS(EINVAL, SYS_nanosleep, &bad, NULL) && FAILS(EINVAL, SYS_nanosleep, &before, NULL));
    check("ppoll", FAILS(EINVAL, SYS_ppoll, &p, 1, &bad, NULL, 8));
    timer_t t;
    timer_create(CLOCK_MONOTONIC, NULL, &t);
    struct itimerspec its = {.it_value = bad};
    check("timer_settime", FAILS(EINVAL, SYS_timer_settime, (int) (intptr_t) t, 0, &its, NULL));
    // a child has none of its parent's timers
    its.it_value = (struct timespec) {100, 0};
    timer_settime(t, 0, &its, NULL);
    pid_t child = fork();
    if (child == 0)
        _exit(FAILS(EINVAL, SYS_timer_gettime, (int) (intptr_t) t, &its) && FAILS(EINVAL, SYS_timer_delete, (int) (intptr_t) t) ? 0 : 1);
    int st = -1;
    waitpid(child, &st, 0);
    check("a parent's timer in a child", st == 0 && timer_gettime(t, &its) == 0 && its.it_value.tv_sec > 50 && timer_delete(t) == 0);
}

static void signals(void) {
    uint64_t action[4] = {0}, old[4];
    memset(old, 0x55, sizeof(old));
    int numbers[] = {0, -1, -2, -1000, -100000, INT_MIN, 65, INT_MAX}, bad = 0;
    for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++)
        bad += !FAILS(EINVAL, SYS_rt_sigaction, numbers[i], NULL, old, 8) || !FAILS(EINVAL, SYS_rt_sigaction, numbers[i], action, NULL, 8);
    check("sigaction of no signal", bad == 0 && old[0] == 0x5555555555555555);
    check("kill of a group that is not there", kill(-0x3ffffff, 0) == -1 && errno == ESRCH && kill(-0x3ffffff, SIGTERM) == -1 && errno == ESRCH);
    pid_t child = fork();
    if (child == 0)
        _exit(7);
    int st = -1;
    waitpid(child, &st, 0);
    check("and processes go on", WIFEXITED(st) && WEXITSTATUS(st) == 7);
}

int main(void) {
    alarm(60);
    selects();
    waiting();
    signals();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
