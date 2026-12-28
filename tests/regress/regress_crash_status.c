// A process that crashes after V8's fatal banner has crashed (#37).
//
// ish used to drop what a process wrote to stderr from the first line that
// looked like V8's fatal message on, and to turn the SIGTRAP, SIGABRT or
// SIGSEGV that followed into exit status 0: node out of memory looked like
// success. Each case writes the banner and a second line to a pipe on fd 2
// and dies; the parent must see both lines and the signal. The lines go out
// with writev(), as from stdio in node: a small write() took a shortcut past
// the filter.
// Prints "PASS" or "FAIL: <why>" as its last line.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static void say(const char *line) {
    struct iovec v = {.iov_base = (void *) line, .iov_len = strlen(line)};
    writev(2, &v, 1);
}

static void die(int sig) {
    if (sig == SIGTRAP)
#if defined(__aarch64__)
        __asm__ volatile("brk #0");
#else
        raise(SIGTRAP);
#endif
    if (sig == SIGSEGV)
        *(volatile int *) 8 = 1;
    abort();
}

int main(void) {
    static const char *const banners[] = {
        "FATAL ERROR: Reached heap limit Allocation failed - JavaScript heap out of memory\n",
        "\n<--- Last few GCs --->\n",
        "#\n# Fatal error in , line 0\n# Check failed: x.\n",
        "----- Native stack trace -----\n",
    };
    static const int sigs[] = {SIGABRT, SIGTRAP, SIGSEGV};
    static const char last[] = "the line after\n";
    int failed = 0;
    for (unsigned b = 0; b < sizeof(banners) / sizeof(banners[0]); b++) {
        for (unsigned s = 0; s < sizeof(sigs) / sizeof(sigs[0]); s++) {
            int p[2];
            if (pipe(p) < 0)
                return 2;
            pid_t pid = fork();
            if (pid == 0) {
                dup2(p[1], 2);
                close(p[0]);
                close(p[1]);
                say(banners[b]);
                say(last);
                die(sigs[s]);
            }
            close(p[1]);
            char got[512] = {0}, want[512];
            size_t n = 0;
            ssize_t r;
            while (n < sizeof(got) - 1 && (r = read(p[0], got + n, sizeof(got) - 1 - n)) > 0)
                n += r;
            close(p[0]);
            int status = 0;
            waitpid(pid, &status, 0);
            snprintf(want, sizeof(want), "%s%s", banners[b], last);
            if (strcmp(got, want) != 0) {
                printf("banner %u, signal %d: stderr lost (%zu of %zu bytes)\n", b, sigs[s], n, strlen(want));
                failed++;
            }
            if (!WIFSIGNALED(status) || WTERMSIG(status) != sigs[s]) {
                printf("banner %u, signal %d: wait status 0x%x\n", b, sigs[s], status);
                failed++;
            }
        }
    }
    if (failed)
        printf("FAIL: %d checks\n", failed);
    else
        printf("PASS\n");
    return failed != 0;
}
