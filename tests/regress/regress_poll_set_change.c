// A thread waiting in epoll_wait while another thread changes the same epoll
// set (tokio's runtime does this all the time: codex).
//
// poll_wait counted each socket in the set into sockrestart's per-task
// listen-wait count before the wait, and after the wait took the count down
// again by walking the set as it was then. When a socket was removed during
// the wait the count stayed above 0, the thread stayed linked on
// sockrestart's global listen_tasks after it exited and was freed, and the
// next poll anywhere linked itself in by writing through that dangling link.
// On a Linux host (musl gives the memory back) ish died with SIGSEGV in
// sockrestart_begin_listen_wait in the middle of a codex session; on macOS
// it wrote into freed memory without a crash.
//
// Pass: every round finishes and the process exits 0.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 40
#define SOCKS 4

struct round {
    int ep;
    int socks[SOCKS][2];
    volatile int waiting;
};

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static void *waiter(void *arg) {
    struct round *r = arg;
    struct epoll_event ev[4];
    r->waiting = 1;
    // Woken by the write the changer does last; 2 s is only a backstop.
    epoll_wait(r->ep, ev, 4, 2000);
    return NULL;
}

int main(void) {
    for (int round = 0; round < ROUNDS; round++) {
        struct round r = {0};
        r.ep = epoll_create1(0);
        for (int i = 0; i < SOCKS; i++) {
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, r.socks[i]) < 0) {
                perror("socketpair");
                return 2;
            }
            struct epoll_event ev = {.events = EPOLLIN, .data.u32 = i};
            epoll_ctl(r.ep, EPOLL_CTL_ADD, r.socks[i][0], &ev);
        }
        pthread_t t;
        pthread_create(&t, NULL, waiter, &r);
        while (!r.waiting)
            nap_ms(1);
        nap_ms(20); // let it get into the host wait
        // Shrink the set under the waiter, then wake it.
        for (int i = 1; i < SOCKS; i++)
            epoll_ctl(r.ep, EPOLL_CTL_DEL, r.socks[i][0], NULL);
        write(r.socks[0][1], "x", 1);
        pthread_join(t, NULL);
        for (int i = 0; i < SOCKS; i++) {
            close(r.socks[i][0]);
            close(r.socks[i][1]);
        }
        close(r.ep);
    }
    // The waiters are gone; a poll now links this thread into listen_tasks.
    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    for (int i = 0; i < 50; i++) {
        int ep = epoll_create1(0);
        struct epoll_event ev = {.events = EPOLLIN};
        epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev);
        epoll_wait(ep, &ev, 1, 1);
        close(ep);
        // and some allocation churn so freed tasks get reused or returned
        free(malloc(1 << 20));
        pthread_t t;
        struct round dummy = {0};
        dummy.ep = epoll_create1(0);
        epoll_ctl(dummy.ep, EPOLL_CTL_ADD, sv[0], &ev);
        pthread_create(&t, NULL, waiter, &dummy);
        while (!dummy.waiting)
            nap_ms(1);
        write(sv[1], "y", 1);
        pthread_join(t, NULL);
        char c;
        read(sv[0], &c, 1);
        close(dummy.ep);
    }
    printf("PASS: %d rounds of epoll set changes under a waiter\n", ROUNDS);
    return 0;
}
