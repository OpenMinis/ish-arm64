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

    unlink("/tmp/bad-programs-elf");
#endif
}

int main(void) {
    alarm(60);
    program();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
