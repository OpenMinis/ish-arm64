// Mounts as programs find them on Linux.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed, passed;
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    ok ? passed++ : failed++;
}

#define DIR "/tmp/regress_mounts"
int main(void) {
    mkdir("/tmp", 0777), mkdir(DIR, 0700);
    chdir(DIR);
    mkdir("m", 0700);
    check("mount with relatime and noatime", mount("none", "m", "tmpfs", MS_RELATIME, NULL) == 0);
    check("one over the other", mount("none", "m", "tmpfs", MS_NOATIME | MS_NODIRATIME, NULL) == 0);
    rmdir("m"), chdir("/"), rmdir(DIR);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
