// A process group has all processes that joined it, also those that did not
// begin it: ^C in a pipeline reached the first program only.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}
static pid_t waits(pid_t group) {      // it has joined when this returns
    int ready[2];
    char byte;
    if (pipe(ready) != 0)
        return -1;
    pid_t child = fork();
    if (child == 0) {
        setpgid(0, group);
        close(ready[0]), close(ready[1]);
        for (;;)
            pause();
    }
    close(ready[1]);
    if (read(ready[0], &byte, 1) != 0)
        return -1;
    close(ready[0]);
    return child;
}
static int ended(pid_t child, int sig) {    // within a second
    int st;
    for (int i = 0; i < 100; i++) {
        if (waitpid(child, &st, WNOHANG) == child)
            return WIFSIGNALED(st) && WTERMSIG(st) == sig;
        usleep(10000);
    }
    return 0;
}

int main(void) {
    alarm(30);
    pid_t one = waits(0), two = waits(one), three = waits(one);
    check("they are in one group", getpgid(two) == one && getpgid(three) == one);
    check("a signal for the group reaches all", kill(-one, SIGINT) == 0 && ended(one, SIGINT) && ended(two, SIGINT) && ended(three, SIGINT));

    // it goes on without the one that began it
    one = waits(0), two = waits(one);
    kill(one, SIGKILL);
    waitpid(one, NULL, 0);
    three = waits(one);
    check("a group whose first process is gone can be joined", getpgid(three) == one);
    check("and gets signals", kill(-one, 0) == 0 && kill(-one, SIGTERM) == 0 && ended(two, SIGTERM) && ended(three, SIGTERM));
    errno = 0;
    check("then there is none", kill(-one, 0) == -1 && errno == ESRCH);

    // and to another one
    one = waits(0), two = waits(0);
    check("from one to the other", setpgid(two, one) == 0 && kill(-two, 0) == -1 && kill(-one, SIGTERM) == 0 && ended(one, SIGTERM) && ended(two, SIGTERM));
    int st;
    one = waits(0), two = waits(one);
    kill(-one, SIGKILL);
    int n = 0;
    while (waitpid(-one, &st, 0) > 0)
        n++;
    check("waitpid() for the group", n == 2);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
