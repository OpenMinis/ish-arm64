// Host-side checks of platform/: nothing here runs guest code.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "platform/platform.h"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    int sig = platform_interrupt_signal();
    printf("interrupt signal %d (%s)\n", sig, strsignal(sig));
    check(sig > 0 && sig < NSIG, "interrupt signal is a host signal");
#if defined(__APPLE__) || defined(__GLIBC__)
    check(sig == SIGUSR1, "XNU and glibc use SIGUSR1");
#endif

    size_t page = platform_page_size();
    printf("page size %zu\n", page);
    check(page >= 4096 && (page & (page - 1)) == 0, "page size is a power of two, at least 4 KB");
#if defined(__APPLE__) && defined(__aarch64__)
    check(page == 16384, "Apple arm64 pages are 16 KB");
#endif

    char dir[] = "/tmp/ish-platform-test-XXXXXX";
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    check(dirfd >= 0, "open the probe directory");
    bool links = platform_dir_supports_hardlinks(dirfd);
    printf("hard links in %s: %s\n", dir, links ? "yes" : strerror(errno));
    check(links, "a temporary directory holds hard links");
    check(rmdir(dir) == 0, "the probe leaves no files behind");
    close(dirfd);

    void *rw = NULL, *rx = NULL;
    if (platform_jit_alloc(100, &rw, &rx) != 0) {
        printf("jit_alloc: %s\n", strerror(errno));
        check(0, "jit_alloc maps two views");
    } else {
        check(rw != NULL && rx != NULL && rw != rx, "jit_alloc maps two views");
#if defined(__aarch64__)
        static const uint32_t code[] = {
            0x52800540,   // mov w0, #42
            0xd65f03c0,   // ret
        };
        memcpy(rw, code, sizeof(code));
        platform_jit_flush(rx, sizeof(code));
        int (*fn)(void) = (int (*)(void)) rx;
        check(fn() == 42, "code written through rw runs at rx");
#endif
        ((uint32_t *) rw)[0] = 0x52800020;   // mov w0, #1: the views share memory
        check(((volatile uint32_t *) rx)[0] == 0x52800020, "rx sees writes through rw");
    }

    printf("platform: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
