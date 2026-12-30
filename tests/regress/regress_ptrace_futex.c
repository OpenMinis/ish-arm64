// ptrace() and futexes, also with arguments that no program should give but any
// can: a word that is not at its place, a futex moved onto itself, a child that is
// asked for what is not there. What a real kernel answers with an error must not
// end the emulator, which is the app's own process, nor stop it.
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

static void *traced(void *arg) {
    ptrace(PTRACE_TRACEME, 0, 0, 0);
    syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
    return arg;
}
static void traced_thread(void) {
    pid_t child = fork();
    if (child == 0) {
        pthread_t t;
        pthread_create(&t, NULL, traced, NULL);
        pthread_join(t, NULL);
        _exit(1);
    }
    usleep(300000);
    int st = -1, killed = kill(child, SIGKILL);
    pid_t w;    // (the thread is this process's to wait for, as its tracer)
    while ((w = waitpid(-1, &st, __WALL)) > 0 && w != child);
    check("a traced thread that has a signal can be killed", killed == 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

static _Alignas(64) uint32_t word[16];
static void *waiter(void *arg) {
    (void) arg;
    struct timespec limit = {5, 0};
    syscall(SYS_futex, &word[0], FUTEX_WAIT_PRIVATE, 0, &limit);
    return NULL;
}
static void futexes(void) {
    char *odd = (char *) word + 1;
    struct timespec bad = {0, 2000000000}, soon = {0, 1000000};
    check("a futex between two words", FAILS(EINVAL, SYS_futex, odd, FUTEX_WAIT_PRIVATE, 0, &soon) && FAILS(EINVAL, SYS_futex, odd, FUTEX_WAKE_PRIVATE, 1));
    check("FUTEX_WAKE_OP on such a one", FAILS(EINVAL, SYS_futex, word, FUTEX_WAKE_OP_PRIVATE, 1, 1L, odd, FUTEX_OP(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_EQ, 0)));
    check("a futex with a time that is none", FAILS(EINVAL, SYS_futex, word, FUTEX_WAIT_PRIVATE, 0, &bad));
    pthread_t t[3];
    for (int i = 0; i < 3; i++)
        pthread_create(&t[i], NULL, waiter, NULL);
    usleep(200000);
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    CALL(SYS_futex, word, FUTEX_CMP_REQUEUE_PRIVATE, 0, (long) INT_MAX, word, 0);
    clock_gettime(CLOCK_MONOTONIC, &to);
    check("three waiters moved to where they are", r == 3 && to.tv_sec - from.tv_sec < 2);
    word[0] = 1;
    syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX);
    for (int i = 0; i < 3; i++)
        pthread_join(t[i], NULL);
}

static void *ends_at_once(void *arg) { return arg; }
static void tracing(void) {
    // a child that is asked for what is not there goes on as before
    pid_t child = fork();
    if (child == 0) {
        ptrace(PTRACE_TRACEME, 0, 0, 0);
        raise(SIGUSR1);
        _exit(3);
    }
    int st = -1, stopped = waitpid(child, &st, 0) == child && WIFSTOPPED(st);
    long none = 1;
    int bad = 0;
    bad += CALL(SYS_ptrace, PTRACE_PEEKUSER, child, 3, none) != -1;
    bad += CALL(SYS_ptrace, PTRACE_GETSIGINFO, child, 0, none) != -1;
    bad += CALL(SYS_ptrace, 13, child, 0, none) != -1;      // PTRACE_SETREGS where there is one
    bad += CALL(SYS_ptrace, 15, child, 0, none) != -1;      // PTRACE_SETFPREGS
    CALL(SYS_ptrace, PTRACE_CONT, child, 0, 0);
    int ended = r == 0 && waitpid(child, &st, 0) == child && WIFEXITED(st) && WEXITSTATUS(st) == 3;
    check("a traced child after four bad questions", stopped && bad == 0 && ended);
    // threads end while this one looks for a child it does not have
    pthread_attr_t alone;
    pthread_attr_init(&alone);
    pthread_attr_setdetachstate(&alone, PTHREAD_CREATE_DETACHED);
    struct timespec from, now;
    clock_gettime(CLOCK_MONOTONIC, &from);
    do {
        pthread_t t;
        for (int i = 0; i < 4; i++)
            pthread_create(&t, &alone, ends_at_once, NULL);
        for (int i = 0; i < 300; i++)
            bad += !FAILS(ESRCH, SYS_ptrace, PTRACE_CONT, 1 << 20, 0, 0) && errno != EPERM;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - from.tv_sec < 4);
    check("ptrace() of nobody while threads end", bad == 0);
}

int main(void) {
    alarm(60);
    traced_thread();
    futexes();
    tracing();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
