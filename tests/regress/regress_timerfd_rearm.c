// Regression: a timerfd armed far in the future, then set again to fire
// soon from another thread, fires soon.
//
// The failure this pins: each timer's host thread slept toward its deadline
// in nanosleep, and timer_set woke it with SIGUSR1. In the iOS app that
// signal never interrupted the sleep, so a timer set again slept to its old
// deadline. Flutter's event loops park their timerfd at the largest time
// when idle and set it to now for each task posted, so the engine's threads
// never woke: Raccoon's runner hung in FlutterEngineRun, every thread
// waiting. The thread now waits on a condition timer_set signals. The
// signal's loss can't be staged from inside, so this pins the behaviour.
//
// Usage: regress_timerfd_rearm
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int timer;

static void *rearm_soon(void *unused) {
    (void)unused;
    usleep(100 * 1000);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct itimerspec soon = {.it_value = now};
    timerfd_settime(timer, TFD_TIMER_ABSTIME, &soon, NULL);
    return NULL;
}

int main(void) {
    timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec far = {.it_value = {.tv_sec = 1000000000}};
    timerfd_settime(timer, TFD_TIMER_ABSTIME, &far, NULL);

    int poll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN};
    epoll_ctl(poll, EPOLL_CTL_ADD, timer, &event);

    pthread_t thread;
    pthread_create(&thread, NULL, rearm_soon, NULL);
    struct epoll_event fired;
    int count = epoll_wait(poll, &fired, 1, 3000);
    pthread_join(thread, NULL);
    if (count != 1) {
        printf("FAIL the timer set again did not fire within 3 s\n");
        return 1;
    }
    uint64_t expirations = 0;
    if (read(timer, &expirations, sizeof(expirations)) != sizeof(expirations) || expirations == 0) {
        printf("FAIL no expiration to read\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
