// Atomics that are not aligned. Within 16 aligned bytes they work (or raise
// SIGBUS, on processors without FEAT_LSE2), across them they raise SIGBUS with
// BUS_ADRALN in the program that did it, and nowhere else: the host's own SIGBUS
// came inside of a helper, and what was done about it broke the emulator's
// memory. Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *where, const char *what, int ok) {
    printf("%-6s %-45s %s\n", where, what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

static sigjmp_buf back;
static volatile int code;
static void *volatile at;
static void on_bus(int sig, siginfo_t *info, void *context) {
    (void) sig, (void) context;
    code = info->si_code, at = info->si_addr;
    siglongjmp(back, 1);
}

#define LSE ".arch armv8.1-a+lse\n"
static uint64_t add(void *p, uint64_t v) {
    uint64_t old;
    asm volatile(LSE "ldaddal %2, %0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory");
    return old;
}
static uint32_t smax(void *p, uint32_t v) {
    uint32_t old;
    asm volatile(LSE "ldsmaxal %w2, %w0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory");
    return old;
}
static uint64_t cas(void *p, uint64_t expected, uint64_t desired) {
    asm volatile(LSE "casal %0, %2, [%1]" : "+r"(expected) : "r"(p), "r"(desired) : "memory");
    return expected;
}
static uint16_t swap(void *p, uint16_t v) {
    uint32_t old;
    asm volatile(LSE "swpalh %w2, %w0, [%1]" : "=r"(old) : "r"(p), "r"(v) : "memory");
    return old;
}
static void exclusive(void *p) {
    uint64_t t;
    uint32_t f;
    asm volatile("1: ldaxr %0, [%2]\n add %0, %0, #1\n stlxr %w1, %0, [%2]\n cbnz %w1, 1b" : "=&r"(t), "=&r"(f) : "r"(p) : "memory");
}
static uint64_t load(const void *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void *adder(void *p) {
    for (int i = 0; i < 20000; i++)
        add(p, 1);
    return NULL;
}

static void in(const char *where, char *m) {
    if (sigsetjmp(back, 1) == 0) {
        memset(m, 0, 64);
        uint64_t v = 41;
        memcpy(m + 3, &v, 8), m[2] = 'x', m[11] = 'y';
        check(where, "add, within 16 bytes", add(m + 3, 1) == 41 && load(m + 3) == 42 && m[2] == 'x' && m[11] == 'y');
        int ok = cas(m + 3, 7, 9) == 42 && load(m + 3) == 42;
        ok &= cas(m + 3, 42, 9) == 42 && load(m + 3) == 9;
        check(where, "compare and swap", ok && m[2] == 'x' && m[11] == 'y');
        int32_t w = -5;
        memcpy(m + 17, &w, 4);
        ok = (int32_t) smax(m + 17, (uint32_t) -9) == -5 && (int32_t) smax(m + 17, 3) == -5;
        memcpy(&w, m + 17, 4);
        check(where, "signed maximum", ok && w == 3);
        m[33] = 1, m[34] = 2;
        check(where, "swap of two bytes", swap(m + 33, 0x0403) == 0x0201 && m[33] == 3 && m[34] == 4 && m[32] == 0 && m[35] == 0);
        memset(m + 48, 0, 16);
        pthread_t threads[4];
        for (int i = 0; i < 4; i++)
            pthread_create(&threads[i], NULL, adder, m + 48 + (i % 2) * 8);
        for (int i = 0; i < 100; i++)
            add(m + 52, 0);
        for (int i = 0; i < 4; i++)
            pthread_join(threads[i], NULL);
        check(where, "next to aligned ones of other threads", load(m + 48) == 40000 && load(m + 56) == 40000);
    } else {
        check(where, "refused within 16 bytes (no FEAT_LSE2)", code == BUS_ADRALN);
    }

    static const struct { const char *what; int offset; } across[] = {
        {"add across 16 bytes: SIGBUS", 12}, {"compare and swap across", 28}, {"exclusive pair, not aligned", 12},
    };
    for (volatile int i = 0; i < 3; i++) {
        char *p = m + across[i].offset;
        code = 0, at = NULL;
        p[1] = 77;
        if (sigsetjmp(back, 1) == 0) {
            if (i == 0)
                add(p, 1);
            else if (i == 1)
                cas(p, 1, 2);
            else
                exclusive(p);
            check(where, across[i].what, 0);
        } else {
            check(where, across[i].what, code == BUS_ADRALN && at == p && p[1] == 77);
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGBUS, SIG_DFL);
        add(m + 12, 1);
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    check(where, "a program without a handler ends", WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on_bus, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &action, NULL);
    in("memory", mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    char name[] = "/tmp/misalignedXXXXXX";
    int fd = mkstemp(name);
    unlink(name);
    if (ftruncate(fd, 65536) != 0)
        return 1;
    in("file", mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
