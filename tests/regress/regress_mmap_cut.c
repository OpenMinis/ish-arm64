// A file that is cut while it is mapped: the pages behind its new end are gone.
// The program that touches one gets SIGBUS, and a system call that is given one
// says EFAULT; it used to end the whole emulator. Passes on Linux; prints
// "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SIZE 131072
#define HALF 65536   // whole pages also where they have 64 KB

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

static sigjmp_buf back;
static volatile int sig, code;
static void *volatile at;
static void on(int s, siginfo_t *info, void *context) {
    (void) context;
    sig = s, code = info->si_code, at = info->si_addr;
    siglongjmp(back, 1);
}
static int read_faults(volatile char *p) {
    sig = 0;
    if (sigsetjmp(back, 1) == 0)
        (void) *p;
    return sig == SIGBUS && code == BUS_ADRERR && at == p;
}
static int write_faults(volatile char *p) {
    sig = 0;
    if (sigsetjmp(back, 1) == 0)
        *p = 1;
    return sig == SIGBUS && code == BUS_ADRERR && at == p;
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGSEGV, &action, NULL);
    char name[] = "/tmp/cutXXXXXX", other[] = "/tmp/otherXXXXXX";
    int fd = mkstemp(name), out = mkstemp(other);
    unlink(name), unlink(other);
    static char bytes[SIZE];
    memset(bytes, 7, SIZE);
    if (fd < 0 || out < 0 || write(fd, bytes, SIZE) != SIZE) {
        perror("a file");
        return 1;
    }
    char *map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check("a mapped file", map != MAP_FAILED && map[SIZE - 1] == 7);

    if (ftruncate(fd, HALF) != 0) {
        printf("skipped: a mapped file cannot be cut here (%s)\n", strerror(errno));   // on a Windows host
        return failed != 0;
    }
    check("cut to its half", 1);
    check("the first half is there", map[0] == 7 && map[HALF - 1] == 7);
    check("write() from there", write(out, map + HALF, 100) == -1 && errno == EFAULT);
    check("read() to there", pread(fd, map + HALF, 100, 0) == -1 && errno == EFAULT);
    struct stat st;
    check("fstat() to there", syscall(SYS_fstat, fd, map + HALF) == -1 && errno == EFAULT);
    check("a path there", stat(map + HALF, &st) == -1 && errno == EFAULT);

    int same = 0;
    while (same < 2000 && write(out, map + HALF + same, 1) == -1 && errno == EFAULT)
        same++;
    check("write() from there 2000 times", same == 2000);
    check("a read behind it", read_faults(map + HALF));
    check("a write behind it", write_faults(map + SIZE - 1));
    same = 0;
    while (same < 200 && read_faults(map + HALF + same))
        same++;
    check("a read behind it 200 times", same == 200);
    check("write() from the first half", write(out, map, HALF) == HALF);

    check("longer again", ftruncate(fd, SIZE) == 0);
    check("zeros there", map[HALF] == 0 && map[SIZE - 1] == 0);
    map[HALF] = 5;
    char byte = 0;
    check("and it is the file", pread(fd, &byte, 1, HALF) == 1 && byte == 5);

    check("cut to 10 bytes", ftruncate(fd, 10) == 0);
    check("the rest of the last page is zeros", map[9] == 7 && map[10] == 0);
    check("a read behind that page", read_faults(map + HALF));
    char *longer = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
    check("mapped longer than it is", longer != MAP_FAILED && longer[0] == 7 && read_faults(longer + HALF));
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
