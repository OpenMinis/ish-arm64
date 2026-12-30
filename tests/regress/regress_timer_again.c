// A timer that is set again: at once in the signal's handler or right after it, and to an earlier time than before.
// (The thread behind it was on its way out when the program heard of the signal, and what was set then was lost: the signal
// never came. One that was set twice in a row could go by the first time.)
// Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t got;
static volatile int again;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void set(int us) {
    struct itimerval it = {.it_value = {us / 1000000, us % 1000000}};
    setitimer(ITIMER_REAL, &it, NULL);
}
static void on_alarm(int sig) {
    (void) sig;
    got++;
    if (again > 0) {
        again--;
        set(500);
    }
}
// Until `count` signals came, or for two seconds.
static int wait_for(int count) {
    double end = now() + 2;
    while (got < count && now() < end)
        poll(NULL, 0, 5);
    return got >= count;
}

static int right_after(void) {
    for (int i = 0; i < 400; i++) {
        got = 0;
        set(300 + i * 7919 % 3000);
        if (!wait_for(1))
            return 0;
    }
    return 1;
}
static int in_the_handler(void) {
    got = 0;
    again = 400;
    set(500);
    double end = now() + 10;
    for (int last = -1; got < 401 && got != last && now() < end; ) {
        last = got;
        for (int i = 0; i < 100 && got == last; i++)
            poll(NULL, 0, 10);
    }
    again = 0;
    return got == 401;
}
static int earlier(void) {
    for (int i = 0; i < 200; i++) {
        got = 0;
        set(50 * 1000000);
        if (i & 1)
            usleep(i * 5);
        set(1000);
        if (!wait_for(1))
            return 0;
    }
    return 1;
}
static int stopped(void) {
    for (int i = 0; i < 100; i++) {
        struct timespec from, to;
        got = 0;
        clock_gettime(CLOCK_MONOTONIC, &from);
        set(3000);
        set(0);
        clock_gettime(CLOCK_MONOTONIC, &to);
        if (i % 10 == 0)
            poll(NULL, 0, 10);
        // On a busy machine the signal may be due before the second call.
        if (got && (to.tv_sec - from.tv_sec) * 1000000 + (to.tv_nsec - from.tv_nsec) / 1000 < 3000)
            return 0;
    }
    return 1;
}
static int with_posix_timers(void) {
    timer_t t;
    struct sigevent e = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
    if (timer_create(CLOCK_MONOTONIC, &e, &t) < 0)
        return 0;
    for (int i = 0; i < 400; i++) {
        got = 0;
        struct itimerspec s = {.it_value = {0, 300000 + i * 7919 % 3000 * 1000}};
        timer_settime(t, 0, &s, NULL);
        if (!wait_for(1))
            return 0;
    }
    return timer_delete(t) == 0;
}
// What it counted by the time that it had before is not for who sets it again.
static int counts_anew(void) {
    int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec soon = {.it_value = {0, 1000000}, .it_interval = {0, 1000000}}, far = {.it_value = {1000, 0}}, never = {0};
    unsigned long long n;
    struct pollfd p = {t, POLLIN, 0};
    for (int i = 0; i < 40; i++) {
        if (timerfd_settime(t, 0, &soon, NULL) != 0 || poll(&p, 1, 2000) != 1)
            return 0;
        timerfd_settime(t, 0, i & 1 ? &far : &never, NULL);
        if (poll(&p, 1, 0) != 0 || read(t, &n, sizeof(n)) != -1)
            return 0;
        // And nothing of the new time is lost, as short as it may be.
        struct itimerspec now = {.it_value = {0, 1}};
        timerfd_settime(t, 0, &now, NULL);
        if (poll(&p, 1, 2000) != 1 || read(t, &n, sizeof(n)) != sizeof(n) || n != 1)
            return 0;
    }
    return 1;
}
// One that goes off faster than anybody can follow: all are counted, and it can be set all the same.
static int too_fast(void) {
    int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec fast = {.it_value = {0, 100}, .it_interval = {0, 100}};
    unsigned long long n = 0;
    double from = now();
    for (int i = 0; i < 500; i++)
        timerfd_settime(t, 0, &fast, NULL);
    if (now() - from > 5)
        return 0;
    from = now();
    timerfd_settime(t, 0, &fast, NULL);
    usleep(100000);
    double before = now() - from;
    if (read(t, &n, sizeof(n)) != sizeof(n))
        return 0;
    double after = now() - from;
    return n >= before * 1e7 / 2 && n <= after * 1e7 + 1;
}

int main(void) {
    static const struct { const char *name; int (*run)(void); } all[] = {
        {"set again right after the signal", right_after}, {"set again in the handler", in_the_handler},
        {"set to an earlier time", earlier}, {"stopped", stopped}, {"timer_settime right after the signal", with_posix_timers},
        {"a timerfd counts anew", counts_anew},
        {"one of 100 ns", too_fast}};
    int passed = 0, failed = 0;
    // Each three times at once.
    pid_t pids[7][3];
    for (int i = 0; i < 7; i++) {
        for (int k = 0; k < 3; k++) {
            if ((pids[i][k] = fork()) == 0) {
                struct sigaction sa = {.sa_handler = on_alarm};
                sigaction(SIGALRM, &sa, NULL);
                _exit(!all[i].run());
            }
        }
    }
    for (int i = 0; i < 7; i++) {
        int bad = 0, st;
        for (int k = 0; k < 3; k++)
            bad += waitpid(pids[i][k], &st, 0) < 0 || st != 0;
        printf("%-42s %s\n", all[i].name, bad ? "FAIL" : "ok");
        bad ? failed++ : passed++;
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
