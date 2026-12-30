// close_range() and descriptor tables shared by CLONE_FILES.
//
// A spawner (Rex's, Go's or a C library's) starts its child with
// clone(CLONE_VM|CLONE_FILES|CLONE_VFORK) and has the child call
// close_range(3, ~0U, CLOSE_RANGE_UNSHARE) before it moves the terminal to
// 0, 1 and 2 and execs. ish ignored the flag, and read last = ~0U as -1, so
// nothing was closed or unshared and the call still returned 0: the child's
// dup3() replaced the parent's 0, 1 and 2, and its exec closed the parent's
// close-on-exec descriptors (a Go server lost its epoll fd and exited).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define UNSHARE 2u
#define CLOEXEC 4u

static int failures;
#define CHECK(cond, what) do { \
    int ok_ = (cond); \
    printf("%s: %s\n", ok_ ? "ok" : "FAIL", what); \
    failures += !ok_; \
} while (0)

static char stack[65536] __attribute__((aligned(16)));
static volatile int ret, still_open, first_new;
static int plain, cloexec;

static long close_range_(unsigned first, unsigned last, unsigned flags) {
    return syscall(436, first, last, flags);
}
static int is_open(int fd) { return fcntl(fd, F_GETFD) >= 0; }
static int is_childs(int fd) {
    struct stat a, b;
    return fstat(fd, &a) == 0 && stat("/etc/group", &b) == 0 && a.st_ino == b.st_ino;
}

static int child(void *unshare) {
    if (unshare) {
        ret = close_range_(3, ~0u, UNSHARE);
        still_open = is_open(plain) || is_open(cloexec);
        first_new = open("/etc/group", O_RDONLY);
        dup3(first_new, 0, 0);
    }
    char *argv[] = {"/bin/true", NULL};
    execve(argv[0], argv, NULL);
    _exit(127);
}

static void spawn(int flags, int unshare) {
    plain = open("/etc/passwd", O_RDONLY);
    cloexec = open("/etc/passwd", O_RDONLY | O_CLOEXEC);
    CHECK(plain > 2 && cloexec > 2, "the test opens its files");
    int status = -1;
    int pid = clone(child, stack + sizeof(stack), flags | SIGCHLD, unshare ? &failures : NULL);
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child execs");
    CHECK(is_open(plain), "the parent's descriptor stays open");
    CHECK(is_open(cloexec), "the parent's close-on-exec descriptor stays open");
    CHECK(!is_childs(0), "the parent's stdin is not replaced");
    close(plain);
    close(cloexec);
}

int main(void) {
    int in = open("/etc/passwd", O_RDONLY);
    dup2(in, 0);
    close(in);

    puts("- shared table, close_range(3, ~0, UNSHARE), dup3, exec");
    spawn(CLONE_VM | CLONE_FILES | CLONE_VFORK, 1);
    CHECK(ret == 0, "close_range returns 0");
    CHECK(!still_open, "the child's descriptors are closed");
    CHECK(first_new == 3, "the child's next descriptor is 3");

    puts("- shared table, exec alone");
    spawn(CLONE_VM | CLONE_FILES | CLONE_VFORK, 0);

    puts("- one process");
    int a = open("/etc/passwd", O_RDONLY), b = open("/etc/passwd", O_RDONLY), c = open("/etc/passwd", O_RDONLY);
    CHECK(close_range_(b, b, 0) == 0 && is_open(a) && !is_open(b) && is_open(c), "a bounded range closes only itself");
    CHECK(close_range_(a, ~0u, CLOEXEC) == 0 && fcntl(a, F_GETFD) == FD_CLOEXEC && fcntl(c, F_GETFD) == FD_CLOEXEC,
            "CLOEXEC marks and closes nothing");
    CHECK(close_range_(a, ~0u, 0) == 0 && !is_open(a) && !is_open(c), "last = ~0 closes to the end");
    CHECK(close_range_(1000000, ~0u, 0) == 0, "a range above the table is fine");
    CHECK(close_range_(5, 4, 0) == -1 && errno == EINVAL, "first > last is EINVAL");
    CHECK(close_range_(3, 4, 0x80) == -1 && errno == EINVAL, "an unknown flag is EINVAL");
    CHECK(is_open(1) && is_open(2), "stdout and stderr are untouched");

    puts(failures ? "FAIL" : "PASS");
    return failures != 0;
}
