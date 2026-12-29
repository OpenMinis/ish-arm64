// What a program sees of itself when an access faults: every register, the flags, the
// stack pointer and the address of the instruction, as they were just before it. The
// instructions in front of it are done, once, and nothing of it is.
//
// For each kind of access, on a page that is not there (SIGSEGV) and on one of a file
// that was cut (SIGBUS), in a block of its own and behind a loop that is hot by then.
// Prints "N passed, M failed". Passes on Linux.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -march=armv8.1-a
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

__asm__(".arch armv8.1-a\n");    // the atomics
static ucontext_t seen;
static siginfo_t how;
static volatile int count;
static volatile uint64_t go_on;
static void on(int sig, siginfo_t *info, void *context) {
    (void) sig;
    ucontext_t *uc = context;
    memcpy(&seen, uc, sizeof(seen));
    how = *info;
    count++;
    uc->uc_mcontext.pc = go_on;
}

// x0: the address the access is at; x1..x28 and x30 are filled with numbers, and what
// comes before the access changes some of them, so that it shows if that is done twice.
#define TEST(name, access) \
    void t_##name(uint64_t at, uint64_t rounds, uint64_t good, uint64_t *where); \
    __asm__(".text\n .balign 16\n .global t_" #name "\n .type t_" #name ", %function\n t_" #name ":\n" \
            "stp x29, x30, [sp, #-112]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n" \
            "mov x29, sp\n adr x9, 7f\n str x9, [x3, #0]\n adr x9, 8f\n str x9, [x3, #8]\n str x29, [x3, #16]\n" \
            "mov x20, x0\n mov x21, x1\n mov x22, x2\n" \
            "mov x2, #0x202\n mov x3, #0x303\n mov x4, #0x404\n mov x5, #0x505\n mov x6, #0x606\n mov x7, #0x707\n mov x8, #0x808\n mov x9, #0x909\n" \
            "mov x10, #0x1010\n mov x11, #0x1111\n mov x12, #0x1212\n mov x13, #0x1313\n mov x14, #0x1414\n mov x15, #0x1515\n mov x16, #0x1616\n mov x17, #0x1717\n" \
            "mov x19, #0x1919\n mov x23, #0x2323\n mov x24, #0x2424\n mov x25, #0x2525\n mov x26, #0x2626\n mov x27, #0x2727\n mov x28, #0x2828\n mov x30, #0x3030\n" \
            "movi v0.16b, #1\n movi v1.16b, #2\n movi v2.16b, #3\n movi v3.16b, #4\n" \
            /* the last round has the bad address */ \
            "1: subs x21, x21, #1\n csel x0, x22, x20, ne\n sub sp, sp, #32\n mov x1, #3\n str x1, [sp, #8]!\n add x19, x19, #1\n add x30, x30, #7\n mul x23, x23, x1\n eor x24, x24, x23\n adds x25, x25, x25\n" \
            "7: " access "\n" \
            "add sp, sp, #24\n cbnz x21, 1b\n" \
            "8: mov sp, x29\n ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp x29, x30, [sp], #112\n ret\n");
TEST(ldr, "ldr x2, [x0]") TEST(ldr_post, "ldr x2, [x0], #16") TEST(ldr_pre, "ldr x2, [x0, #16]!") TEST(ldrb, "ldrb w2, [x0, #5]") TEST(ldrsw, "ldrsw x2, [x0, #4]") TEST(ldr_x, "ldr x2, [x0, x1, lsl #3]")
TEST(ldp, "ldp x2, x3, [x0], #16") TEST(ldp_base, "ldp x0, x2, [x0]") TEST(ldr_q, "ldr q0, [x0], #32") TEST(ldp_q, "ldp q0, q1, [x0]") TEST(ldar, "ldar x2, [x0]")
TEST(str, "str x2, [x0]") TEST(str_pre, "str x2, [x0, #16]!") TEST(stp, "stp x2, x3, [x0], #16") TEST(str_q, "str q0, [x0], #32") TEST(stlr, "stlr x2, [x0]") TEST(strh, "strh w2, [x0, #2]")
TEST(ldxr, "ldxr x2, [x0]") TEST(ldaxp, "ldaxp x2, x3, [x0]")
TEST(ldadd, "ldadd x2, x3, [x0]") TEST(swp, "swpal w2, w3, [x0]") TEST(cas, "casal x2, x3, [x0]") TEST(casp, "casp x2, x3, x4, x5, [x0]")
TEST(ld1, "ld1 {v0.16b, v1.16b}, [x0], #32") TEST(ld2, "ld2 {v0.4s, v1.4s}, [x0]") TEST(ld3, "ld3 {v0.8h, v1.8h, v2.8h}, [x0], #48") TEST(ld4, "ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0]") TEST(ld1r, "ld1r {v0.2d}, [x0]") TEST(ld1_lane, "ld1 {v0.s}[2], [x0], #4")
TEST(st1, "st1 {v0.16b, v1.16b}, [x0], #32") TEST(st2, "st2 {v0.4s, v1.4s}, [x0]") TEST(st4, "st4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0], #64") TEST(st1_lane, "st1 {v0.d}[1], [x0]") TEST(zva, "dc zva, x0")
#define ALL(X) X(ldr) X(ldr_post) X(ldr_pre) X(ldrb) X(ldrsw) X(ldr_x) X(ldp) X(ldp_base) X(ldr_q) X(ldp_q) X(ldar) X(str) X(str_pre) X(stp) X(str_q) X(stlr) X(strh) \
    X(ldxr) X(ldaxp) X(ldadd) X(swp) X(cas) X(casp) X(ld1) X(ld2) X(ld3) X(ld4) X(ld1r) X(ld1_lane) X(st1) X(st2) X(st4) X(st1_lane) X(zva)
static const struct { const char *name; void (*run)(uint64_t, uint64_t, uint64_t, uint64_t *); } tests[] = {
#define ONE(name) {#name, t_##name},
    ALL(ONE)
};

static int try(int test, uint64_t bad, uint64_t good, uint64_t rounds, int sig, int loud) {
    uint64_t where[3], want[31];
    extern char **environ; (void) environ;
    count = 0;
    // (the label to go on at is known only inside: a first round without a fault says it)
    tests[test].run(good, 1, good, where);
    if (count != 0)
        return loud ? printf("  a fault on a good page: %#lx\n", (long) how.si_addr) : 0, 0;
    go_on = where[1];
    memset(&seen, 0, sizeof(seen));
    tests[test].run(bad, rounds, good, where);
    uint64_t x23 = 0x2323, x24 = 0x2424, x25 = 0x2525, carry = 0;
    for (uint64_t i = 0; i < rounds; i++)
        x23 *= 3, x24 ^= x23, carry = x25 >> 63, x25 += x25;
    for (int i = 0; i < 31; i++)
        want[i] = seen.uc_mcontext.regs[i];      // those that nobody looks at
    want[0] = bad; want[1] = 3; want[19] = 0x1919 + rounds; want[21] = 0; want[23] = x23; want[24] = x24; want[25] = x25; want[29] = where[2]; want[30] = 0x3030 + 7 * rounds;
    static const int plain[] = {6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 26, 27, 28};
    for (unsigned i = 0; i < sizeof(plain) / sizeof(*plain); i++) {
        int r = plain[i];
        want[r] = (uint64_t) (r / 10) * 0x1000 + (uint64_t) (r % 10) * 0x100 + (uint64_t) (r / 10) * 0x10 + (uint64_t) (r % 10);
    }
    int fine = 1;
#define SAY(...) (fine = 0, loud ? printf("  " __VA_ARGS__) : 0)
    if (count != 1) SAY("%d signals\n", count);
    if (how.si_signo != sig) SAY("signal %d\n", how.si_signo);
    if (seen.uc_mcontext.pc != where[0]) SAY("pc %+ld\n", (long) (seen.uc_mcontext.pc - where[0]));
    if (seen.uc_mcontext.sp != where[2] - 24) SAY("sp %+ld\n", (long) (seen.uc_mcontext.sp - (where[2] - 24)));
    for (int i = 0; i < 31; i++)
        if (seen.uc_mcontext.regs[i] != want[i]) SAY("x%d %#lx, not %#lx\n", i, (long) seen.uc_mcontext.regs[i], (long) want[i]);
    uint64_t nzcv = (x25 >> 63) << 31 | (uint64_t) (x25 == 0) << 30 | carry << 29;
    if ((seen.uc_mcontext.pstate & 0xe0000000) != nzcv) SAY("flags %#lx, not %#lx\n", (long) (seen.uc_mcontext.pstate & 0xe0000000), (long) nzcv);
    uint64_t address = (uint64_t) how.si_addr;
    if (address < bad || address >= bad + 64) SAY("address %+ld\n", (long) (address - bad));
    return fine;
}

// The instruction itself is on such a page.
static int jump(int fd) {
    static const uint32_t code[] = {0xd2800540, 0xd65f03c0};    // mov x0, #42; ret
    ftruncate(fd, 1 << 18);
    pwrite(fd, code, sizeof(code), 1 << 17), pwrite(fd, code, sizeof(code), (1 << 17) + 65536);
    char *file = mmap(NULL, 1 << 18, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    long (*there)(void) = (long (*)(void)) (file + (1 << 17)), (*used)(void) = (long (*)(void)) (file + (1 << 17) + 65536);
    if (file == MAP_FAILED)
        return 1;       // may not be here
    if (used() != 42)
        return 0;
    ftruncate(fd, 4096);
    count = 0;
    __asm__ volatile("adr x9, 1f\n str x9, [%0]\n blr %1\n 1:\n" :: "r"(&go_on), "r"(there) : "x0", "x9", "x30", "memory", "cc", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
    return count == 1 && how.si_signo == SIGBUS && how.si_addr == (void *) there && seen.uc_mcontext.pc == (uint64_t) there;
}
// The kernel reads and writes it.
static int words(int fd) {
    ftruncate(fd, 1 << 18);
    uint32_t *file = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), *word = file + (1 << 15), here = 0;
    *word = 0;
    ftruncate(fd, 4096);
    struct timespec soon = {0, 1000000};
    int ok = 1;
#define FAULTS(...) (errno = 0, syscall(SYS_futex, __VA_ARGS__) == -1 && errno == EFAULT ? 1 : (printf("  futex, line %d: %s\n", __LINE__, strerror(errno)), 0))
    ok &= FAULTS(word, FUTEX_WAIT, 0, &soon, NULL, 0);
    for (int op = 0; op < 5; op++)
        ok &= FAULTS(&here, FUTEX_WAKE_OP, 1, 1, word, FUTEX_OP(op, 1, FUTEX_OP_CMP_EQ, 0));
    ok &= FAULTS(word, FUTEX_LOCK_PI, 0, &soon, NULL, 0) && FAULTS(word, FUTEX_UNLOCK_PI, 0, NULL, NULL, 0) && FAULTS(word, FUTEX_TRYLOCK_PI, 0, NULL, NULL, 0);
    return ok && count == 0;
}
// Cut and made longer again and again, with an access of each kind in between.
static int again(int fd, char *good) {
    ftruncate(fd, 1 << 18);
    char *file = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint64_t where[3];
    for (unsigned t = 0; t < 1000; t++) {
        const int test = t % (sizeof(tests) / sizeof(*tests));
        const uint64_t at = (uint64_t) file + (1 << 17) + (t % 50) * 64;
        ftruncate(fd, 1 << 18);
        count = 0;
        tests[test].run(at, 1, (uint64_t) good, where);
        if (count != 0)
            return 0;
        go_on = where[1];
        ftruncate(fd, 4096);
        tests[test].run(at, 1 + t % 20, (uint64_t) good, where);
        if (count != 1)
            return 0;
    }
    return 1;
}
// The same all at once: only if asked for ("storm"), and never on a Mac. Processes
// that write to a mapped file while it is cut can hang in Darwin's kernel, and then
// nothing ends them but a restart.
static int storm(int fd, char *good) {
    ftruncate(fd, 1 << 18);
    char *file = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    pid_t pids[4];
    for (int i = 0; i < 4; i++) {
        if ((pids[i] = fork()) != 0)
            continue;
        uint64_t where[3], n = 0;
        time_t end = time(NULL) + 3;
        for (unsigned t = i * 7; time(NULL) < end; t++, n++) {
            const int test = t % (sizeof(tests) / sizeof(*tests));
            go_on = 0;
            tests[test].run((uint64_t) good, 1, (uint64_t) good, where);
            go_on = where[1];
            tests[test].run((uint64_t) file + (1 << 17) + (t % 50) * 64, 1 + t % 20, (uint64_t) file + 65536, where);
            write(-1, file + (1 << 17), 100);
            syscall(SYS_futex, file + (1 << 17), FUTEX_WAIT, 1, NULL, NULL, 0);
        }
        _exit(n > 100 ? 0 : 1);
    }
    int ok = 1, st;
    for (int left = 4; left > 0;) {
        for (int i = 0; i < 200; i++)
            ftruncate(fd, 4096), ftruncate(fd, 1 << 18);
        while (left > 0 && waitpid(-1, &st, WNOHANG) > 0)
            left--, ok &= st == 0;
    }
    return ok;
}

int main(int argc, char **argv) {
    static char stack[65536];
    sigaltstack(&(stack_t) {.ss_sp = stack, .ss_size = sizeof(stack)}, NULL);
    struct sigaction action = {.sa_sigaction = on, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigaction(SIGSEGV, &action, NULL), sigaction(SIGBUS, &action, NULL);
    char name[] = "/tmp/faultXXXXXX";
    int fd = mkstemp(name), passed = 0, failed = 0;
    unlink(name);
    ftruncate(fd, 1 << 18);
    void *used = mmap(NULL, 1 << 18, PROT_READ, MAP_SHARED, fd, 0);
    const int cuts = ftruncate(fd, 4096) == 0;
    munmap(used, 1 << 18);
    ftruncate(fd, 1 << 18);
    if (!cuts)
        printf("(a file that is mapped cannot be cut on this host: only without access)\n");
    char *good = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(good, 0, 1 << 16);
    char *none = mmap(NULL, 1 << 16, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (unsigned t = 0; t < sizeof(tests) / sizeof(*tests); t++) {
        if (argc > 1 && strcmp(argv[1], tests[t].name) != 0)
            continue;
        for (int kind = 0; kind < (cuts ? 3 : 1); kind++) {
            static const char *const kinds[] = {"a page without access", "a file that was cut", "cut after it was used"};
            fflush(stdout);
            pid_t child = fork();
            if (child == 0) {
                alarm(20);
                char *file = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                ftruncate(fd, 1 << 18);
                if (kind == 2)
                    file[1 << 17] = 0;
                uint64_t where[3];
                if (kind == 2)
                    tests[t].run((uint64_t) file + (1 << 17), 3, (uint64_t) good, where);
                if (kind > 0)
                    ftruncate(fd, 4096);
                uint64_t bad = kind == 0 ? (uint64_t) none : (uint64_t) file + (1 << 17);
                int ok = 1;
                static const int rounds[] = {1, 3, 5000};
                for (int i = 0; i < 3; i++) {
                    int one = try(t, bad, (uint64_t) good, rounds[i], kind == 0 ? SIGSEGV : SIGBUS, argc > 1);
                    if (argc > 1 && !one) printf("  (%d rounds)\n", rounds[i]);
                    ok &= one;
                }
                fflush(stdout);
                _exit(ok ? 0 : 1);
            }
            int st = 0;
            waitpid(child, &st, 0);
            st == 0 ? passed++ : failed++;
            if (st != 0 || argc > 1)
                printf("%-10s on %-24s %s (%x)\n", tests[t].name, kinds[kind], st == 0 ? "ok" : "FAIL", st);
        }
    }
    const int is_storm = argc > 1 && strcmp(argv[1], "storm") == 0;
    for (int i = is_storm ? 3 : 0; i < (is_storm ? 4 : 3) && cuts && (argc == 1 || is_storm); i++) {
        static const char *const names[] = {"jumped to", "used by futex()", "cut again and again", "cut all the time"};
        fflush(stdout);
        pid_t child = fork();
        if (child == 0) {
            alarm(25);
            int ok = i == 0 ? jump(fd) : i == 1 ? words(fd) : i == 2 ? again(fd, good) : storm(fd, good);
            fflush(stdout);
            _exit(ok ? 0 : 1);
        }
        int st = 0;
        waitpid(child, &st, 0);
        st == 0 ? passed++ : failed++;
        if (st != 0)
            printf("%-35s FAIL (%x)\n", names[i], st);
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
