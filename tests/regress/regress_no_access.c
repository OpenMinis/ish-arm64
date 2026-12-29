// Memory without any permission: touching it raises SIGSEGV with SEGV_ACCERR, a system call given it says EFAULT, also while
// another thread changes the permission all the time. It never ends more than the program that did it.
// Passes on hardware; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }
static __thread sigjmp_buf back; static __thread volatile int code; static __thread void *volatile at;
static void on(int sig, siginfo_t *i, void *c) { (void) sig, (void) c; code = i->si_code; at = i->si_addr; siglongjmp(back, 1); }
static int faults(char *p, int writes) {
    code = 0;
    if (sigsetjmp(back, 1) == 0) { if (writes) *(volatile char *) p = 1; else (void) *(volatile char *) p; return 0; }
    return code == SEGV_ACCERR && at == p;
}
static volatile int stop; static char *shared; static long seen[4], hit[4];
static void *toucher(void *arg) {
    long me = (long) arg;
    while (!stop) { if (sigsetjmp(back, 1) == 0) { for (int i = 0; i < 1000; i++) { shared[me * 8] = 1; (void) *(volatile char *) &shared[64]; } seen[me]++; } else hit[me]++; }
    return NULL;
}
int main(void) {
    struct sigaction a = {.sa_sigaction = on, .sa_flags = SA_SIGINFO}; sigaction(SIGSEGV, &a, NULL);
    char *m = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); memset(m, 7, 3 * 4096);
    char *none = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("read what never had a permission", faults(none + 5, 0));
    check("write it", faults(none + 9, 1));
    mprotect(m + 4096, 4096, PROT_NONE);
    check("read what lost it", faults(m + 4096 + 3, 0));
    check("write what lost it", faults(m + 4096 + 3, 1));
    check("its neighbours stay", m[4095] == 7 && m[8192] == 7);
    int fd = open("/dev/null", O_WRONLY), p[2]; pipe(p); (void) fd;
    errno = 0; check("a system call that reads there: EFAULT", write(p[1], m + 4096, 10) < 0 && errno == EFAULT);
    write(p[1], "0123456789", 10); errno = 0;
    check("one that writes there: EFAULT", read(p[0], m + 4096, 10) < 0 && errno == EFAULT);
    mprotect(m + 4096, 4096, PROT_READ | PROT_WRITE);
    check("back again, with what was in it", m[4096] == 7);
    pid_t pid = fork(); if (pid == 0) { signal(SIGSEGV, SIG_DFL); (void) *(volatile char *) none; _exit(0); }
    int st; waitpid(pid, &st, 0); check("a program without a handler ends", WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t t[4]; for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, toucher, (void *) i);
    struct timespec now, end; clock_gettime(CLOCK_MONOTONIC, &end); end.tv_sec += 2;
    do { for (int i = 0; i < 50; i++) { mprotect(shared, 4096, PROT_NONE); mprotect(shared, 4096, PROT_READ | PROT_WRITE); } clock_gettime(CLOCK_MONOTONIC, &now); } while (now.tv_sec < end.tv_sec || (now.tv_sec == end.tv_sec && now.tv_nsec < end.tv_nsec));
    stop = 1; for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    check("while another thread changes it", seen[0] + seen[1] + seen[2] + seen[3] > 0 && hit[0] + hit[1] + hit[2] + hit[3] > 0);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
