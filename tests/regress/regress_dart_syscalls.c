// Regression: system calls the official Dart SDK (a glibc program) makes
// while it starts, each of which the engine refused, so the VM aborted.
//
//   mmap      An unaligned address without MAP_FIXED is a hint that Linux
//             rounds up to a page; only MAP_FIXED needs it aligned. The VM
//             passes one for its code pages ("mmap failed: 22").
//   clock     clock_gettime(CLOCK_THREAD_CPUTIME_ID) and clock_getres of both
//             CPU-time clocks. The VM reads the thread clock for its
//             timeline ("os_linux.cc: unreachable code").
//   wait      waitpid(-1) from one thread for a child another thread forked. The
//             VM forks from a launcher thread and waits from its process
//             waiter ("Wait for process exit failed: 10").
//   getppid   A child forked by a thread other than the leader sees the
//             parent process's pid, not that thread's tid. Dart starts
//             processes from a short-lived thread, so a child watching its
//             parent by $PPID saw it gone at once.
//
// Usage: regress_dart_syscalls
// Prints one line per case and "PASS" or "FAIL". Exit status 0 on pass.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void check(const char *name, int ok, const char *detail) {
    printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", name, ok ? "" : ": ", ok ? "" : detail);
    if (!ok)
        failures++;
}

static void check_mmap_hint(void) {
    long page = sysconf(_SC_PAGESIZE);
    char *aligned = mmap(NULL, page * 4, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (aligned == MAP_FAILED) {
        check("mmap: an unaligned hint is rounded up", 0, "no address to hint at");
        return;
    }
    munmap(aligned, page * 4);

    char *hint = aligned + page + 123;
    char *mapped = mmap(hint, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int hinted = mapped != MAP_FAILED && ((uintptr_t) mapped % page) == 0;
    check("mmap: an unaligned hint is rounded up", hinted, "mmap refused it");
    if (mapped != MAP_FAILED) {
        mapped[0] = 1;
        munmap(mapped, page);
    }

    errno = 0;
    char *fixed = mmap(hint, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check("mmap: an unaligned MAP_FIXED address is EINVAL", fixed == MAP_FAILED && errno == EINVAL,
          "MAP_FIXED took an unaligned address");
}

static void check_thread_clock(void) {
    struct timespec now;
    check("clock_gettime(CLOCK_THREAD_CPUTIME_ID)", clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) == 0,
          "refused");
    struct timespec res;
    check("clock_getres(CLOCK_THREAD_CPUTIME_ID)", clock_getres(CLOCK_THREAD_CPUTIME_ID, &res) == 0,
          "refused");
    check("clock_getres(CLOCK_PROCESS_CPUTIME_ID)", clock_getres(CLOCK_PROCESS_CPUTIME_ID, &res) == 0,
          "refused");
}

static pid_t parent_pid;
static pid_t forked_child;
static int child_saw_parent = -1;

static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wait_changed = PTHREAD_COND_INITIALIZER;
static int forked;
static int waited;

// Forks, then stays alive until the main thread has waited: a thread that
// ended would hand its children to the main thread.
static void *fork_from_thread(void *unused) {
    (void) unused;
    pid_t child = fork();
    if (child == 0)
        _exit(getppid() == parent_pid ? 0 : 1);

    pthread_mutex_lock(&wait_lock);
    forked_child = child;
    forked = 1;
    pthread_cond_broadcast(&wait_changed);
    while (!waited)
        pthread_cond_wait(&wait_changed, &wait_lock);
    pthread_mutex_unlock(&wait_lock);
    return NULL;
}

static void check_thread_fork(void) {
    parent_pid = getpid();
    pthread_t thread;
    if (pthread_create(&thread, NULL, fork_from_thread, NULL) != 0) {
        check("wait: a child another thread forked", 0, "pthread_create");
        return;
    }
    pthread_mutex_lock(&wait_lock);
    while (!forked)
        pthread_cond_wait(&wait_changed, &wait_lock);
    pthread_mutex_unlock(&wait_lock);

    int status = 0;
    pid_t reaped = forked_child < 0 ? -1 : waitpid(-1, &status, 0);

    pthread_mutex_lock(&wait_lock);
    waited = 1;
    pthread_cond_broadcast(&wait_changed);
    pthread_mutex_unlock(&wait_lock);
    pthread_join(thread, NULL);

    if (forked_child < 0) {
        check("wait: a child another thread forked", 0, "fork");
        return;
    }
    check("wait: a child another thread forked", reaped == forked_child, "ECHILD");
    if (reaped == forked_child && WIFEXITED(status))
        child_saw_parent = WEXITSTATUS(status) == 0;
    check("getppid: the parent process, not the forking thread", child_saw_parent == 1,
          "the child saw another pid");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    check_mmap_hint();
    check_thread_clock();
    check_thread_fork();
    printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
