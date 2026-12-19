// Regression test: eventfd (OpenMinis/OpenMinis#637 asked whether read()
// writes the counter; it does, and the cases below keep it so). What was
// wrong: eventfd2 refused EFD_SEMAPHORE with EINVAL, and pread/pwrite on an
// eventfd (or any fd without lseek) called a NULL lseek and crashed the
// whole emulator instead of failing with ESPIPE. Each case is native Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <unistd.h>

static int failed;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); failed = 1; } } while (0)

int main(void) {
    uint64_t v, got;
    ssize_t n;

    int e = eventfd(3, 0);
    got = 0xdead;
    n = read(e, &got, sizeof got);
    CHECK(n == 8 && got == 3, "initial value: read %zd value %llu", n, (unsigned long long) got);
    v = 5;
    write(e, &v, 8);
    v = 2;
    write(e, &v, 8);
    got = 0xdead;
    n = read(e, &got, sizeof got);
    CHECK(n == 8 && got == 7, "read %zd value %llu, want 7", n, (unsigned long long) got);
    v = 9;
    write(e, &v, 8);
    got = 0xdead;
    struct iovec iov = { &got, sizeof got };
    n = readv(e, &iov, 1);
    CHECK(n == 8 && got == 9, "readv %zd value %llu", n, (unsigned long long) got);
    uint32_t small;
    errno = 0;
    CHECK(read(e, &small, sizeof small) == -1 && errno == EINVAL, "4-byte read: errno %d", errno);
    close(e);

    e = eventfd(0, EFD_NONBLOCK);
    errno = 0;
    CHECK(read(e, &got, 8) == -1 && errno == EAGAIN, "empty nonblocking read: errno %d", errno);
    errno = 0;
    CHECK(pread(e, &got, 8, 0) == -1 && errno == ESPIPE, "pread: errno %d, want ESPIPE", errno);
    v = 1;
    errno = 0;
    CHECK(pwrite(e, &v, 8, 0) == -1 && errno == ESPIPE, "pwrite: errno %d, want ESPIPE", errno);
    close(e);

    e = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    CHECK(e >= 0, "EFD_SEMAPHORE: errno %d", errno);
    if (e >= 0) {
        struct pollfd p = { e, POLLIN, 0 };
        for (int i = 0; i < 2; i++) {
            got = 0xdead;
            n = read(e, &got, 8);
            CHECK(n == 8 && got == 1, "semaphore read %d: %zd value %llu, want 1", i, n, (unsigned long long) got);
        }
        errno = 0;
        CHECK(read(e, &got, 8) == -1 && errno == EAGAIN, "semaphore at 0: errno %d", errno);
        CHECK(poll(&p, 1, 0) == 0, "semaphore at 0 polls readable");
        v = 1;
        write(e, &v, 8);
        CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN), "semaphore at 1 does not poll readable");
        close(e);
    }

    puts(failed ? "FAIL" : "PASS");
    return failed;
}
