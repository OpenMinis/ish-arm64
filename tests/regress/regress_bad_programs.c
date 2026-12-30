// Programs that are broken: headers that lead out of the file or out of the
// address space, words that are no instructions. The emulator is the app's own
// process: such a program may end, and nothing else.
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

// a program whose interpreter's name has no end
static void program(void) {
#if defined(__aarch64__)
    struct { Elf64_Ehdr e; Elf64_Phdr p[2]; char name[64]; } elf = {
        .e = {.e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT}, .e_type = ET_EXEC, .e_machine = EM_AARCH64, .e_version = 1,
              .e_entry = 0x400000, .e_phoff = sizeof(Elf64_Ehdr), .e_ehsize = sizeof(Elf64_Ehdr), .e_phentsize = sizeof(Elf64_Phdr), .e_phnum = 2},
        .p = {{.p_type = PT_INTERP, .p_flags = PF_R, .p_offset = sizeof(Elf64_Ehdr) + 2 * sizeof(Elf64_Phdr), .p_align = 1},
              {.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_vaddr = 0x400000, .p_filesz = sizeof(elf), .p_memsz = sizeof(elf), .p_align = 4096}},
    };
    memset(elf.name, 'x', sizeof(elf.name));
    uint64_t lengths[] = {sizeof(elf.name), 1, 0, 1ull << 40, -1ull};
    int bad = 0;
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        elf.p[0].p_filesz = elf.p[0].p_memsz = lengths[i];
        int f = open("/tmp/bad-programs-elf", O_WRONLY | O_CREAT | O_TRUNC, 0755);
        write(f, &elf, sizeof(elf));
        close(f);
        bad += execl("/tmp/bad-programs-elf", "x", NULL) != -1 || errno != ENOEXEC;
    }
    unlink("/tmp/bad-programs-elf");
    check("an interpreter's name without an end", bad == 0);

    // and one that has a part with nothing in the file, which is all right
    uint32_t code[] = {0xd2a00a01, 0xb9400020, 0x11002400, 0xd2800ba8, 0xd4000001};    // exit(*(int *) 0x500000 + 9)
    memcpy(elf.name, code, sizeof(code));
    elf.e.e_entry = 0x400000 + offsetof(typeof(elf), name);
    elf.p[0] = (Elf64_Phdr) {.p_type = PT_LOAD, .p_flags = PF_R | PF_W, .p_vaddr = 0x500000, .p_memsz = 0x2000, .p_align = 4096};
    int f = open("/tmp/bad-programs-elf", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    write(f, &elf, sizeof(elf));
    close(f);
    pid_t child = fork();
    if (child == 0) {
        execl("/tmp/bad-programs-elf", "x", NULL);
        _exit(1);
    }
    int st = -1;
    waitpid(child, &st, 0);
    check("a part of a program that is only zeroes", WIFEXITED(st) && WEXITSTATUS(st) == 9);

    // One that begins between two instructions. More than once: the second
    // time its translation may be there already.
    elf.e.e_entry += 2;
    f = open("/tmp/bad-programs-elf", O_WRONLY | O_TRUNC);
    write(f, &elf, sizeof(elf));
    close(f);
    bad = 0;
    for (int i = 0; i < 4; i++) {
        child = fork();
        if (child == 0) {
            execl("/tmp/bad-programs-elf", "x", NULL);
            _exit(1);
        }
        waitpid(child, &st, 0);
        bad += !WIFSIGNALED(st) || WTERMSIG(st) != SIGBUS;
    }
    check("a program that begins between two instructions", bad == 0);
    unlink("/tmp/bad-programs-elf");
#endif
}

#if defined(__aarch64__)
static void say_which(int sig) { _exit(100 + sig); }
// one instruction in a process of its own, with x0 and x1 at `at`: its signal
static int ends(uint32_t word, void *at) {
    static uint32_t *m;
    if (m == NULL)
        m = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    m[0] = word, m[1] = 0xd65f03c0;
    __builtin___clear_cache((char *) m, (char *) (m + 2));
    pid_t child = fork();
    if (child == 0) {
        signal(SIGILL, say_which), signal(SIGBUS, say_which), signal(SIGSEGV, say_which);
        register void *x0 asm("x0") = at;
        register void *x1 asm("x1") = at;
        asm volatile("blr %2" : "+r"(x0), "+r"(x1) : "r"(m) : "memory", "x2", "x3", "x4", "x5", "x30", "v0", "v1", "v2");
        _exit(0);
    }
    int st = 0;
    waitpid(child, &st, 0);
    return !WIFEXITED(st) ? -1 : WEXITSTATUS(st) > 100 ? WEXITSTATUS(st) - 100 : WEXITSTATUS(st);
}
#endif
static void instructions(void) {
#if defined(__aarch64__)
    char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint32_t none[] = {
        0x0a028020, 0x0b028020, 0x0bc20020, 0x0b221420, 0x12400000, 0x9240fc00, 0x32800000, 0x52c00000, 0x13208000, 0x93000000, 0x13828020,   // logic, sums, shifts
        0x1a020420, 0x1a420000, 0x1a820820, 0x1ac20020, 0x5ac00c20, 0x1b220020, 0x5b020020,                                                     // with carry, choices, products
        0x0e080420, 0x0e003c20, 0x0e205820 | 1 << 22, 0x0ee28420, 0x0e020820, 0x0f404420 | 1 << 22, 0x2e024020, 0x2e424020, 0x0e420020, 0x1e224020, // vectors
        0x08217c02, 0x08207c21,                                                                                                                // casp from an odd register
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof(none) / sizeof(none[0]); i++)
        if (ends(none[i], m) != SIGILL)
            printf("%08x: %d\n", none[i], ends(none[i], m)), bad++;
    check("words that are no instructions", bad == 0);
    bad = 0;
    for (int i = 0; i < 4; i++)     // casp w2, w3, w4, w5, [x1]
        bad += ends(0x08227c24, m + 13) != SIGBUS || ends(0x08227c24, m + 4096 - 4) != SIGBUS || ends(0x08227c24, NULL) != SIGSEGV || ends(0x08227c24, m) != 0;
    check("casp of words: not aligned, nowhere, and right", bad == 0);
#endif
}

int main(void) {
    alarm(60);
    program();
    instructions();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
