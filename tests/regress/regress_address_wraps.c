// A range that goes past the end of the address space is EFAULT, and nothing of
// it is read or written. The loop over its pages ended before it began, which
// looked like success: uname() said it had filled a buffer it never touched.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, long got) {
    int error = errno;
    if (got == -1 && error == EFAULT) { passed++; return; }
    failed++;
    printf("FAIL: %s: %ld (errno %d), not EFAULT\n", what, got, got == -1 ? error : 0);
}

int main(void) {
    int ends[2];
    char byte[64] = {0};
    pipe2(ends, O_NONBLOCK);
    // 16 bytes below the end, and longer than that; a small length ends before it.
    for (long back = 16; back <= 4096; back *= 16) {
        long at = -back, size = back * 4;
        check("uname()", syscall(SYS_uname, -16l));
        check("write()", syscall(SYS_write, ends[1], at, size));
        check("write(), up to the end", syscall(SYS_write, ends[1], at, 8));
        write(ends[1], byte, sizeof(byte));
        check("read()", syscall(SYS_read, ends[0], at, size));
        while (read(ends[0], byte, sizeof(byte)) > 0);
        check("pipe2()", syscall(SYS_pipe2, -4l, 0));
        check("rt_sigaction()", syscall(SYS_rt_sigaction, 10, -8l, 0, 8));
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
