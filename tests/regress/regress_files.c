// Files, each as Linux has them, also for arguments that no program should give
// but any can: numbers below zero, lengths past everything, a descriptor of the
// wrong kind. The emulator is the app's own process, so what a real kernel
// answers with an error must not end it, nor hand out or write its memory.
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
#include <sys/sysmacros.h>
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

static void names(void) {
    struct stat st;
    unlink("/tmp/files-link"), unlink("/tmp/files-target");
    symlink("/tmp/files-target", "/tmp/files-link");
    check("O_CREAT | O_EXCL on a link that leads nowhere: EEXIST", FAILS(EEXIST, SYS_openat, AT_FDCWD, "/tmp/files-link", O_CREAT | O_EXCL | O_WRONLY, 0600));
    check("and nothing was made where it leads", lstat("/tmp/files-target", &st) < 0);
    unlink("/tmp/files-link");
}

static void pipes(void) {
    struct stat a, b;
    int ends[2];
    pipe(ends);
    check("the two ends of a pipe are one inode", fstat(ends[0], &a) == 0 && fstat(ends[1], &b) == 0 && a.st_ino == b.st_ino);
    close(ends[0]), close(ends[1]);
}

static void devices(void) {
    unlink("/tmp/files-device");
    mknod("/tmp/files-device", S_IFCHR | 0600, makedev(1, 200));
    check("a memory device that is not there: ENXIO", FAILS(ENXIO, SYS_openat, AT_FDCWD, "/tmp/files-device", O_RDONLY));
    unlink("/tmp/files-device");
}

static void descriptors(void) {
    int f = open("/dev/null", O_RDONLY);
    check("fcntl(F_DUPFD) from below zero", FAILS(EINVAL, SYS_fcntl, f, F_DUPFD, -1));
    check("fcntl(F_DUPFD_CLOEXEC) past the limit", FAILS(EINVAL, SYS_fcntl, f, F_DUPFD_CLOEXEC, 1 << 30));
    check("dup3 to below zero", FAILS(EBADF, SYS_dup3, f, -1, 0) && FAILS(EBADF, SYS_dup3, f, INT_MIN, 0));
    check("dup3 past the limit", FAILS(EBADF, SYS_dup3, f, 1 << 30, 0));
    check("close_range behind the table", CALL(SYS_close_range, 1u << 31, ~0u, 0) == 0 && CALL(SYS_close_range, 1u << 31, ~0u, 4) == 0);
    check("the file is still open", fcntl(f, F_GETFD) == 0);
    check("fchdir() to a file", FAILS(ENOTDIR, SYS_fchdir, f));
    int l = open("/tmp/files-lock", O_RDWR | O_CREAT, 0600);
    check("flock() without a lock, and with two", FAILS(EINVAL, SYS_flock, l, 0) && FAILS(EINVAL, SYS_flock, l, 4) && FAILS(EINVAL, SYS_flock, l, 3));
    close(l);
    unlink("/tmp/files-lock");
    int e = eventfd(0, 0);
    struct stat st;
    check("a path from an eventfd", FAILS(ENOTDIR, SYS_openat, e, "x", O_RDONLY) && fstatat(e, "x", &st, 0) == -1 && errno == ENOTDIR);
    struct statx sx;
    check("statx of no path in the folder one is in", CALL(SYS_statx, AT_FDCWD, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx) == 0 && S_ISDIR(sx.stx_mode));
    close(e);
    close(f);
}

static char big[1 << 20];
static int untouched(size_t from, size_t to) {
    for (size_t i = from; i < to; i++)
        if (big[i] != 0x55)
            return 0;
    return 1;
}

static void sizes(void) {
    char name[] = "/tmp/files-XXXXXX";
    int f = mkstemp(name);
    check("a file of three bytes", write(f, "abc", 3) == 3);
    memset(big, 0x55, sizeof(big));
    struct iovec v[2] = {{big, 1}, {big + 100, sizeof(big) - 100}};
    lseek(f, 0, SEEK_SET);
    check("readv fills what was read", readv(f, v, 2) == 3 && big[0] == 'a' && big[100] == 'b' && big[101] == 'c');
    check("and nothing behind it", untouched(1, 100) && untouched(102, sizeof(big)));
    check("readv of too many pieces", FAILS(EINVAL, SYS_readv, f, v, 1 << 30) && FAILS(EINVAL, SYS_writev, f, v, 1025));
    memset(big, 0x55, sizeof(big));
    CALL(SYS_pread64, f, big, 0xffffffffu, 0);
    check("pread of 4 GB less one", r == 3 && untouched(3, sizeof(big)));
    CALL(SYS_pwrite64, f, big + sizeof(big) - 8, 0xffffffffu, 0);
    check("pwrite of as much, from too little", r == -1 ? errno == EFAULT : r < (long) sizeof(big));
    // 20 MB of which 17 are there: as many are written, and a read takes what comes
    char *part = mmap(NULL, 20 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(part + (17 << 20), 3 << 20);
    ftruncate(f, 0);
    check("write of 20 MB of which 17 are there", pwrite(f, part, 20 << 20, 0) == 17 << 20);
    struct iovec parts[2] = {{part, 20 << 20}, {part, 3}};
    lseek(f, 0, SEEK_SET);
    check("the same in pieces: none after the hole", writev(f, parts, 2) == 17 << 20);
    ftruncate(f, 5);
    check("read of five bytes into it", pread(f, part, 20 << 20, 0) == 5);
    munmap(part, 17 << 20);
    symlink(name, "/tmp/files-link");
    check("readlink into less than nothing", FAILS(EINVAL, SYS_readlinkat, AT_FDCWD, "/tmp/files-link", big, -1) &&
            FAILS(EINVAL, SYS_readlinkat, AT_FDCWD, "/tmp/files-link", big, 0));
    check("readlink into a lot", CALL(SYS_readlinkat, AT_FDCWD, "/tmp/files-link", big, INT_MAX) == (long) strlen(name));
    unlink("/tmp/files-link");
    unlink(name);
    close(f);
}

int main(void) {
    alarm(60);
    names();
    pipes();
    devices();
    descriptors();
    sizes();
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
