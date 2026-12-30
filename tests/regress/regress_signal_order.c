// Several signals at once: a fault's own signal goes first, and what a handler
// blocks is blocked for the next one already.
//
// A thread faults over and over while another sends it SIGURG, as Go does to
// take a goroutine off its thread. With both pending the kernel must build the
// fault's frame first: it has to say where the program faulted. When SIGURG's
// frame came first, the fault seemed to be at the start of SIGURG's handler, on
// the signal stack, and Go's runtime ended with "split stack overflow".
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__aarch64__)
#define PC(m) ((m)->pc)
#define SP(m) ((m)->sp)
#else
#define PC(m) (*(uintptr_t *) &(m)->gregs[REG_RIP])
#define SP(m) (*(uintptr_t *) &(m)->gregs[REG_RSP])
#endif

static int passed, failed;
static void check(const char *what, long got, long want) {
    if (got == want) { passed++; return; }
    failed++;
    printf("FAIL: %s: %ld, not %ld\n", what, got, want);
}

static char altstack[65536] __attribute__((aligned(16)));
static int on_altstack(uintptr_t sp) { return sp >= (uintptr_t) altstack && sp < (uintptr_t) altstack + sizeof(altstack); }

static void handle(int sig, void (*handler)(int, siginfo_t *, void *), int flags, int all) {
    struct sigaction act = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | flags};
    if (all) sigfillset(&act.sa_mask);
    sigaction(sig, &act, NULL);
}

// Which handlers ran: a digit as one starts, a minus as it ends.
static volatile char order[32];
static volatile int at, usr2_blocked;
static void note(int sig, siginfo_t *info, void *context) {
    sigset_t now;
    sigprocmask(SIG_BLOCK, NULL, &now);
    if (sig == SIGUSR1) usr2_blocked = sigismember(&now, SIGUSR2);
    order[at++] = sig == SIGUSR1 ? '1' : '2';
    order[at++] = '-';
}
static void ran(const char *what, const char *want) {
    order[at] = 0;
    if (!strcmp((char *) order, want)) passed++;
    else { failed++; printf("FAIL: %s: %s, not %s\n", what, order, want); }
    at = 0;
}
static volatile uintptr_t interrupted[2];
static void where(int sig, siginfo_t *info, void *context) {
    interrupted[sig == SIGUSR2] = PC(&((ucontext_t *) context)->uc_mcontext);
    note(sig, info, context);
}

extern char fault_here[], fault_after[];
static volatile long faults, wrong_place, wrong_stack, urgent, nested, wrong_code, in_fault;
static void faulted(int sig, siginfo_t *info, void *context) {
    mcontext_t *m = &((ucontext_t *) context)->uc_mcontext;
    in_fault = 1;
    faults++;
    if (PC(m) != (uintptr_t) fault_here) wrong_place++;
    if (on_altstack(SP(m))) wrong_stack++;
    if (info->si_code <= 0 || (uintptr_t) info->si_addr != 8) wrong_code++;
    for (volatile int i = 0; i < 50; i++);
    in_fault = 0;
    if (PC(m) == (uintptr_t) fault_here) PC(m) = (uintptr_t) fault_after;
}
static void urged(int sig, siginfo_t *info, void *context) {
    urgent++;
    if (in_fault) nested++;
}
__attribute__((noinline)) static void fault(void) {
#if defined(__aarch64__)
    register uintptr_t x9 __asm__("x9") = 8;
    __asm__ volatile(".globl fault_here\nfault_here: ldr x10, [%0]\n.globl fault_after\nfault_after:" :: "r"(x9) : "x10", "memory");
#else
    __asm__ volatile(".globl fault_here\nfault_here: mov (%0), %%rax\n.globl fault_after\nfault_after:" :: "r"(8l) : "rax", "memory");
#endif
}

static volatile int done;
static int target;
static void *urge(void *unused) {
    while (!done) {
        syscall(SYS_tgkill, getpid(), target, SIGURG);
        for (volatile int i = 0; i < 200; i++);
    }
    return NULL;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int ends_with(void (*what)(void)) {
    pid_t child = fork();
    if (child == 0) { alarm(5); what(); _exit(0); }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFSIGNALED(status) ? WTERMSIG(status) : -WEXITSTATUS(status);
}
static void fault_blocked(void) {
    sigset_t set;
    sigemptyset(&set); sigaddset(&set, SIGSEGV);
    sigprocmask(SIG_BLOCK, &set, NULL);
    fault();
}
// The stack is gone. SIGSEGV's handler has one of its own, and sees the program where it was.
static void no_stack(int sig, siginfo_t *info, void *context) { _exit(SP(&((ucontext_t *) context)->uc_mcontext) == 4096 ? 3 : 4); }
static void without_stack(void) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = SYS_kill, x0 __asm__("x0") = getpid(), x1 __asm__("x1") = SIGUSR1;
    __asm__ volatile("mov sp, %0\nsvc #0" :: "r"(4096l), "r"(x8), "r"(x0), "r"(x1) : "memory");
#else
    __asm__ volatile("mov %0, %%rsp\nsyscall" :: "r"(4096l), "a"(SYS_kill), "D"((long) getpid()), "S"((long) SIGUSR1) : "rcx", "r11", "memory");
#endif
    __builtin_unreachable();
}
static void only_segv_has_a_stack(void) {
    stack_t stack = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    sigaltstack(&stack, NULL);
    handle(SIGUSR1, note, 0, 0); handle(SIGSEGV, no_stack, SA_ONSTACK, 0);
    without_stack();
}
static void no_handler_has_a_stack(void) { handle(SIGUSR1, note, 0, 0); handle(SIGSEGV, no_stack, 0, 0); without_stack(); }
static void fault_ignored(void) { signal(SIGSEGV, SIG_IGN); fault(); }

int main(int argc, char **argv) {
    double seconds = argc > 1 ? atof(argv[1]) : 2;
    sigset_t both, none, old;
    sigemptyset(&both); sigaddset(&both, SIGUSR1); sigaddset(&both, SIGUSR2);
    sigemptyset(&none);

    // Two wait. What the first handler blocks waits for its end.
    sigprocmask(SIG_BLOCK, &both, &old);
    handle(SIGUSR1, where, 0, 1); handle(SIGUSR2, where, 0, 1);
    raise(SIGUSR1); raise(SIGUSR2);
    sigprocmask(SIG_SETMASK, &old, NULL);
    ran("two that block each other", "1-2-");
    check("the second is not taken inside the first", interrupted[1] == (uintptr_t) where, 0);

    // Nothing is blocked: the second is taken as the first one's handler starts.
    sigprocmask(SIG_BLOCK, &both, NULL);
    handle(SIGUSR1, where, 0, 0); handle(SIGUSR2, where, 0, 0);
    raise(SIGUSR1); raise(SIGUSR2);
    sigprocmask(SIG_SETMASK, &old, NULL);
    ran("two that do not", "2-1-");
    check("the second is taken inside the first", interrupted[1] == (uintptr_t) where, 1);

    // sigsuspend() returns after one handler, and the other one waits again.
    sigprocmask(SIG_BLOCK, &both, NULL);
    handle(SIGUSR1, note, 0, 1); handle(SIGUSR2, note, 0, 1);
    raise(SIGUSR1); raise(SIGUSR2);
    check("sigsuspend", sigsuspend(&none) == -1 && errno == EINTR, 1);
    ran("sigsuspend with two that block each other", "1-");
    sigprocmask(SIG_SETMASK, &old, NULL);
    ran("the other one afterwards", "2-");
    // A handler in sigsuspend() runs with the call's mask, not with the one before.
    sigprocmask(SIG_BLOCK, &both, NULL);
    handle(SIGUSR1, note, 0, 0);
    raise(SIGUSR1);
    sigsuspend(&none);
    ran("sigsuspend with one", "1-");
    check("the call's mask in the handler", usr2_blocked, 0);
    sigprocmask(SIG_BLOCK, NULL, &old);
    check("the mask before, after it", sigismember(&old, SIGUSR2), 1);
    sigprocmask(SIG_SETMASK, &none, NULL);

    check("a fault with its signal blocked", ends_with(fault_blocked), SIGSEGV);
    check("a fault with its signal ignored", ends_with(fault_ignored), SIGSEGV);

    check("a handler without a stack", ends_with(only_segv_has_a_stack), -3);
    check("SIGSEGV's handler without one, too", ends_with(no_handler_has_a_stack), SIGSEGV);

    // One that was waited for is pending no more, and the next one counts.
    struct timespec soon = {.tv_nsec = 100000000};
    sigprocmask(SIG_BLOCK, &both, NULL);
    for (int i = 0; i < 3; i++) {
        raise(SIGUSR1);
        check("sigtimedwait", sigtimedwait(&both, NULL, &soon), SIGUSR1);
    }
    sigpending(&old);
    check("pending after sigtimedwait", sigismember(&old, SIGUSR1), 0);
    check("sigtimedwait with none", sigtimedwait(&both, NULL, &soon) == -1 && errno == EAGAIN, 1);
    // Of a real-time signal there can be several.
    sigset_t real;
    sigemptyset(&real); sigaddset(&real, SIGRTMIN + 3);
    sigprocmask(SIG_BLOCK, &real, NULL);
    handle(SIGRTMIN + 3, note, 0, 1);
    for (int i = 0; i < 3; i++) raise(SIGRTMIN + 3);
    check("sigtimedwait, one of three", sigtimedwait(&real, NULL, &soon), SIGRTMIN + 3);
    sigpending(&old);
    check("two more are pending", sigismember(&old, SIGRTMIN + 3), 1);
    sigprocmask(SIG_SETMASK, &none, NULL);
    ran("both come, one after the other", "2-2-");

    stack_t stack = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    sigaltstack(&stack, NULL);
    handle(SIGSEGV, faulted, SA_ONSTACK, 1);
    handle(SIGURG, urged, SA_ONSTACK | SA_RESTART, 1);
    target = syscall(SYS_gettid);
    pthread_t thread;
    pthread_create(&thread, NULL, urge, NULL);
    double end = now() + seconds;
    long tried = 0;
    while (now() < end) for (int i = 0; i < 100; i++, tried++) fault();
    done = 1;
    pthread_join(thread, NULL);
    check("faults", faults, tried);
    check("faults that say another place", wrong_place, 0);
    check("faults that say the signal stack", wrong_stack, 0);
    check("faults with another cause", wrong_code, 0);
    check("SIGURG inside the fault's handler", nested, 0);
    check("SIGURG came", urgent > 0, 1);
    printf("%d passed, %d failed (%ld faults, %ld SIGURG)\n", passed, failed, faults, urgent);
    return failed != 0;
}
