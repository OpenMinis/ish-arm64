// Regression: execve from a multithreaded process ends the other threads
// before it closes the close-on-exec fds, as Linux's de_thread does.
//
// The failure this pins: execve only closed the cloexec fds, so the other
// threads kept running the old program. The official Dart SDK's `dart run`
// execs `dartvm` while dart:io's event handler thread waits in epoll_wait on
// an EPOLL_CLOEXEC fd; once exec closed it, that thread looped on EBADF and
// printed thousands of "Poll failed: Bad file descriptor" lines, and the new
// program could stall on futexes the old threads still touched.
//
// THREADS threads wait in epoll_wait (short timeout, so they come back to the
// kernel often) on a CLOEXEC epoll fd; the main thread then execs itself. A
// surviving thread reports each failed wait on a pipe that stays open across
// exec, and the new program fails if that pipe has anything in it.
//
// Usage: regress_exec_threads
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define THREADS 4
#define REPORT_WRITE 100
#define REPORT_READ 101

static int epoll_fd;

static void *waiter(void *arg) {
    (void) arg;
    struct epoll_event events[4];
    for (;;) {
        int count = epoll_wait(epoll_fd, events, 4, 20);
        if (count < 0 && errno != EINTR) {
            char failed_errno = (char) errno;
            write(REPORT_WRITE, &failed_errno, 1);
            usleep(1000);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "after-exec") == 0) {
        // Give a surviving thread time to show itself.
        usleep(300000);
        fcntl(REPORT_READ, F_SETFL, O_NONBLOCK);
        char reports[256];
        ssize_t failed_waits = read(REPORT_READ, reports, sizeof(reports));
        if (failed_waits > 0) {
            printf("FAIL a thread outlived exec: epoll_wait failed with errno %d\n", reports[0]);
            return 1;
        }
        printf("PASS\n");
        return 0;
    }

    int report[2];
    if (pipe(report) < 0 || dup2(report[1], REPORT_WRITE) < 0 || dup2(report[0], REPORT_READ) < 0) {
        printf("FAIL pipe errno=%d\n", errno);
        return 1;
    }
    fcntl(REPORT_WRITE, F_SETFL, O_NONBLOCK);

    epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    int event_fd = eventfd(0, EFD_CLOEXEC);
    if (epoll_fd < 0 || event_fd < 0) {
        printf("FAIL setup errno=%d\n", errno);
        return 1;
    }
    struct epoll_event event = {.events = EPOLLIN};
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, event_fd, &event);

    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; i++)
        pthread_create(&threads[i], NULL, waiter, NULL);
    usleep(100000);

    execl("/proc/self/exe", argv[0], "after-exec", (char *) NULL);
    printf("FAIL exec errno=%d\n", errno);
    return 1;
}
