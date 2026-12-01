// Regression: a process whose last thread to leave is not its leader is
// reported by its pid, as Linux does: SIGCHLD's si_pid is the child's pid.
//
// When a worker thread called exit_group (Dart does when stdin closes), the
// parent's SIGCHLD and the host's exit hook named that thread's tid, so a
// host watching the pid it spawned never saw the process exit.
//
// Usage: regress_exit_by_leader
// Prints "PASS" or "FAIL ...". Exit status 0 on pass.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void *exit_from_worker(void *unused) {
    (void) unused;
    usleep(50 * 1000);
    exit(3);
}

static volatile pid_t reported_pid = -1;

static void on_child(int sig, siginfo_t *info, void *context) {
    (void) sig;
    (void) context;
    reported_pid = info->si_pid;
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on_child, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    sigaction(SIGCHLD, &action, NULL);

    pid_t child = fork();
    if (child == 0) {
        pthread_t worker;
        pthread_create(&worker, NULL, exit_from_worker, NULL);
        for (;;)
            pause();
    }

    int status = 0;
    if (waitpid(child, &status, 0) != child) {
        printf("FAIL waitpid\n");
        return 1;
    }
    for (int i = 0; i < 100 && reported_pid == -1; i++)
        usleep(10 * 1000);
    if (reported_pid != child) {
        printf("FAIL SIGCHLD named %d, not the child %d\n", reported_pid, child);
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 3) {
        printf("FAIL the child's status is %#x, not exit 3\n", status);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
