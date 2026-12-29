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

int main(void) {
    alarm(60);
    traced_thread();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
