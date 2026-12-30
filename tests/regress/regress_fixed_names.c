// Where no names can be made or taken away (/proc, /sys, /dev/pts), what the calls
// answer: what is there already is EEXIST for who makes it. "mkdir -p /proc", as
// the scripts of containers and chroots have it, failed on EPERM.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int passed, failed;
#define IS(want, call) do { \
    errno = 0; \
    int r_ = (call), e_ = errno; \
    int ok_ = r_ == -1 && e_ == (want); \
    if (!ok_) printf("  %s: %d, %s (not %s)\n", #call, r_, strerror(e_), #want); \
    if (ok_) passed++; else failed++; \
} while (0)

int main(void) {
    static const char *const there[] = {"/proc", "/proc/self", "/sys", "/sys/", "/sys/kernel", "/dev/pts"};
    for (unsigned i = 0; i < sizeof(there) / sizeof(*there); i++) {
        printf("%s\n", there[i]);
        IS(EEXIST, mkdir(there[i], 0755));
        if (there[i][strlen(there[i]) - 1] == '/')
            continue;
        IS(EEXIST, symlink("a", there[i]));
        IS(EEXIST, mknod(there[i], S_IFREG | 0644, 0));
    }
    puts("new ones");
    IS(ENOENT, mkdir("/proc/x", 0755));
    IS(ENOENT, symlink("a", "/proc/x"));
    IS(ENOENT, mknod("/proc/x", S_IFREG | 0644, 0));
    IS(ENOENT, open("/proc/x", O_CREAT | O_WRONLY, 0644));
    IS(EPERM, mkdir("/sys/x", 0755));
    IS(EPERM, symlink("a", "/sys/x"));
    IS(EACCES, mknod("/sys/x", S_IFREG | 0644, 0));
    IS(EACCES, open("/sys/x", O_CREAT | O_WRONLY, 0644));
    IS(ENOENT, open("/sys/x", O_WRONLY));
    IS(EPERM, mkdir("/dev/pts/x", 0755));
    IS(EACCES, open("/dev/pts/x", O_CREAT | O_WRONLY, 0644));
    puts("away with them");
    IS(ENOENT, unlink("/proc/x"));
    IS(EPERM, unlink("/proc/version"));
    IS(EPERM, unlink("/proc/self"));
    IS(ENOTDIR, rmdir("/proc/version"));
    IS(ENOENT, rmdir("/proc/x"));
    IS(ENOENT, rename("/proc/version", "/proc/x"));
    IS(ENOENT, unlink("/sys/x"));
    IS(EISDIR, unlink("/sys/kernel"));
    IS(EPERM, rmdir("/sys/kernel"));
    IS(ENOENT, rmdir("/sys/x"));
    IS(ENOENT, rename("/sys/x", "/sys/y"));
    IS(EPERM, rename("/sys/kernel", "/sys/y"));
    IS(ENOENT, unlink("/dev/pts/x"));
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
