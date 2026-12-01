// Regression: timerfd_settime while the timer fires must not deadlock.
//
// sys_timerfd_settime held fd->lock while timer_set took timer->lock; the
// timer's thread holds timer->lock while it runs timerfd_callback, which
// takes fd->lock: the opposite order. A timerfd re-armed as it fired froze
// both threads (`dart pub get` hung on it). A fast periodic timer re-armed
// in a loop hits the window within a few thousand calls; SIGALRM ends a
// frozen run.
//
// Usage: regress_timerfd_settime_race
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define REARMS 20000

static void on_alarm(int sig) {
    (void) sig;
    static const char message[] = "FAIL timerfd_settime froze while the timer fired\n";
    write(1, message, sizeof(message) - 1);
    _exit(1);
}

int main(void) {
    signal(SIGALRM, on_alarm);
    alarm(60);

    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timer < 0) {
        printf("FAIL timerfd_create\n");
        return 1;
    }
    struct itimerspec fast = {.it_value = {0, 1000}, .it_interval = {0, 1000}};
    for (int i = 0; i < REARMS; i++) {
        if (timerfd_settime(timer, 0, &fast, NULL) < 0) {
            printf("FAIL timerfd_settime\n");
            return 1;
        }
    }
    alarm(0);
    printf("PASS\n");
    return 0;
}
