// Two names that are not what they seem: mkfifo() and mknod() on one that is
// taken fail (they said 0 and made nothing), and "missing/.." is no way back to
// where one was: Linux looks for "missing" first.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed, passed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    ok ? passed++ : failed++;
}

int main(void) {
    struct stat st;
    mkdir("/tmp", 0777);
    unlink("/tmp/regress_names/file");
    unlink("/tmp/regress_names/pipe");
    rmdir("/tmp/regress_names");
    mkdir("/tmp/regress_names", 0700);
    chdir("/tmp/regress_names");
    close(open("file", O_CREAT | O_WRONLY, 0600));
    check("mkfifo() on a file: EEXIST", mkfifo("file", 0600) < 0 && errno == EEXIST);
    check("the file still is one", stat("file", &st) == 0 && S_ISREG(st.st_mode));
    check("mkfifo() of a new name", mkfifo("pipe", 0600) == 0);
    check("and again: EEXIST", mkfifo("pipe", 0600) < 0 && errno == EEXIST);
    check("missing/..: ENOENT", stat("missing/..", &st) < 0 && errno == ENOENT);
    check("missing/../file: ENOENT", open("missing/../file", O_RDONLY) < 0 && errno == ENOENT);
    check("./../regress_names/file", stat("./../regress_names/file", &st) == 0);
    unlink("file");
    unlink("pipe");
    rmdir("/tmp/regress_names");
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
