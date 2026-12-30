// lseek() to one of the last 4095 bytes below 4 GB: the position looks like a
// negative errno of 32 bits, and came back as -1. Passes on Linux; prints
// "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GB4 (1ll << 32)

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

int main(void) {
    char name[] = "/tmp/seekXXXXXX", buf[16] = "";
    int fd = mkstemp(name);
    unlink(name);
    int same = 0;
    for (long long at = GB4 - 4200; at < GB4 + 10; at++)
        same += lseek(fd, at, SEEK_SET) == at;
    check("every byte around 4 GB", same == 4210);
    check("from where it is", lseek(fd, GB4 - 100, SEEK_SET) == GB4 - 100 && lseek(fd, 50, SEEK_CUR) == GB4 - 50);
    errno = 0;
    check("a real error is one", lseek(fd, -1, SEEK_SET) == -1 && errno == EINVAL);
    check("and so is a bad descriptor", lseek(-1, 0, SEEK_CUR) == -1 && errno == EBADF);
    // The file is mostly a hole. Not every file system can have one.
    if (lseek(fd, GB4 - 4, SEEK_SET) == GB4 - 4 && write(fd, "12345678", 8) == 8) {
        check("the position after a write across 4 GB", lseek(fd, 0, SEEK_CUR) == GB4 + 4);
        check("the end", lseek(fd, 0, SEEK_END) == GB4 + 4 && lseek(fd, -8, SEEK_END) == GB4 - 4);
        check("what is there", read(fd, buf, 8) == 8 && memcmp(buf, "12345678", 8) == 0);
        check("an end just below 4 GB", ftruncate(fd, GB4 - 2) == 0 && lseek(fd, 0, SEEK_END) == GB4 - 2);
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
