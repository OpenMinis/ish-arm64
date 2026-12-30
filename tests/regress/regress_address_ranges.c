// munmap(), mprotect() and madvise() of ranges that go past the end of the address space,
// and of many gigabytes. munmap(p, 1ul << 63) went page by page through all of it: no
// signal ended that process any more. madvise() looked at the lower half of the length.
// Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}
#define FAILS(e, ...) (errno = 0, syscall(__VA_ARGS__) == -1 && errno == (e))
#define GB (1ul << 30)

static int too_long(void) {
    alarm(10);
    unsigned long at = 0x10000000;
    return FAILS(EINVAL, SYS_munmap, at, 1ul << 63) && FAILS(EINVAL, SYS_munmap, at, -1ul) && FAILS(EINVAL, SYS_munmap, 1ul << 47, 1ul << 59) &&
        FAILS(EINVAL, SYS_munmap, 1ul << 48, 4096ul) && FAILS(EINVAL, SYS_munmap, -4096ul, 4096ul) && FAILS(EINVAL, SYS_munmap, at, 0ul) &&
        FAILS(ENOMEM, SYS_mprotect, at, 1ul << 63, PROT_READ) && FAILS(EINVAL, SYS_madvise, at, 1ul << 63, MADV_DONTNEED) &&
        syscall(SYS_munmap, (1ul << 48) - 8192, 4096ul) == 0 && syscall(SYS_mprotect, at, 0ul, PROT_READ) == 0;
}

int main(void) {
    pid_t child = fork();
    if (child == 0)
        _exit(too_long() ? 0 : 1);
    int status = -1;
    for (int i = 0; i < 150 && waitpid(child, &status, WNOHANG) != child; i++)
        usleep(100000);
    check("more than there is", status == 0);
    if (status == -1) {     // it stands still, and the end of this one would wait for it
        printf("%d passed, %d failed\n", passed, failed);
        fflush(stdout);
        _exit(1);
    }

    char *big = mmap(NULL, 32 * GB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    check("32 GB without access", big != MAP_FAILED);
    char *near = big + 4096, *far = big + 17 * GB;
    mprotect(near, 4096, PROT_READ | PROT_WRITE), mprotect(far, 8192, PROT_READ | PROT_WRITE);
    near[5] = far[5] = far[4100] = 7;
    check("madvise(MADV_DONTNEED) of 16 GB", madvise(big, 16 * GB, MADV_DONTNEED) == 0 && near[5] == 0 && far[5] == 7);
    near[5] = 7;
    check("of 17 GB and a page", madvise(big, 17 * GB + 4096, MADV_DONTNEED) == 0 && near[5] == 0 && far[5] == 0 && far[4100] == 7);
    check("of all", madvise(big, 32 * GB, MADV_DONTNEED) == 0 && far[4100] == 0);
    munmap(big + 20 * GB, 4096);
    check("with a hole in it", FAILS(ENOMEM, SYS_madvise, big + 18 * GB, 4 * GB, MADV_DONTNEED));
    check("munmap() of all", munmap(big, 32 * GB) == 0 && FAILS(ENOMEM, SYS_madvise, far, 4096ul, MADV_DONTNEED));
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
