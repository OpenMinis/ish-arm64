// What alarm(), getitimer() and setitimer() say of the time that is left: nothing of a
// timer that has gone off, or that a child would have of its parent.
// Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    ok ? passed++ : failed++;
}
static volatile sig_atomic_t got;
static void on_alarm(int sig) { (void) sig; got++; }

static double left(double *interval) {
    struct itimerval it;
    memset(&it, 0xff, sizeof(it));
    if (getitimer(ITIMER_REAL, &it) != 0)
        return -1;
    *interval = it.it_interval.tv_sec + it.it_interval.tv_usec / 1e6;
    return it.it_value.tv_sec + it.it_value.tv_usec / 1e6;
}
static double set(double value, double interval) {      // what was left before
    struct itimerval it = {.it_value = {value, (value - (long) value) * 1e6}, .it_interval = {interval, (interval - (long) interval) * 1e6}}, old;
    memset(&old, 0xff, sizeof(old));
    if (setitimer(ITIMER_REAL, &it, &old) != 0)
        return -1;
    return old.it_value.tv_sec + old.it_value.tv_usec / 1e6;
}
static void until_it_goes_off(void) {
    for (int i = 0; i < 500 && !got; i++)
        usleep(10000);
    got = 0;
}

int main(void) {
    signal(SIGALRM, on_alarm);
    double every = -1, is = left(&every);
    check("none was set", is == 0 && every == 0 && alarm(0) == 0 && set(0, 0) == 0);
    check("one that is set", set(100, 2.5) == 0 && (is = left(&every)) > 90 && is <= 100 && every == 2.5);
    check("alarm() replaces it, and says what was left", alarm(50) >= 90 && (is = left(&every)) > 40 && is <= 50 && every == 0);
    pid_t child = fork();
    if (child == 0)
        _exit(left(&every) == 0 && alarm(0) == 0 ? 0 : 1);
    int status = -1;
    waitpid(child, &status, 0);
    check("a child has none", status == 0);
    check("less than a second is one", set(0.4, 0) > 30 && alarm(0) == 1 && left(&every) == 0 && !got);
    alarm(1), until_it_goes_off(), usleep(20000);
    check("after it went off: getitimer()", left(&every) == 0 && every == 0);
    check("alarm()", alarm(0) == 0);
    set(0.01, 0), until_it_goes_off(), usleep(20000);
    check("setitimer()", set(0, 0) == 0);
    set(0.01, 60), until_it_goes_off();
    check("the next time of one that goes on", (is = left(&every)) > 50 && is <= 60 && every == 60 && set(0, 0) > 50);
    timer_t timer;
    struct sigevent event = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGALRM};
    struct itimerspec soon = {.it_value = {0, 10000000}}, none = {0}, old;
    memset(&old, 0xff, sizeof(old));
    timer_create(CLOCK_MONOTONIC, &event, &timer);
    timer_settime(timer, 0, &soon, NULL), until_it_goes_off(), usleep(20000);
    check("timer_settime()", timer_settime(timer, 0, &none, &old) == 0 && old.it_value.tv_sec == 0 && old.it_value.tv_nsec == 0);
    struct itimerval it;
    check("bad arguments", syscall(SYS_getitimer, 7, &it) == -1 && errno == EINVAL && syscall(SYS_getitimer, ITIMER_REAL, -4096l) == -1 && errno == EFAULT);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
