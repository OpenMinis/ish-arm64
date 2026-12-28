// A tmpfs is mounted, filled and taken away again: umount says EBUSY while somebody is in it, and then all of it goes, as deep as it
// is. Has to be root. Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }

int main(void) {
    char at[] = "/tmp/tmpfsXXXXXX", path[128], want[128], here[4096];
    if (mkdtemp(at) == NULL || mount("none", at, "tmpfs", 0, NULL) != 0) {
        printf("cannot mount: %s\n", strerror(errno));
        return 1;
    }
    snprintf(path, sizeof(path), "%s/file", at);
    int f = open(path, O_CREAT | O_RDWR, 0644);
    check("a file", f >= 0 && write(f, "text", 4) == 4);
    check("umount: a file is open", umount(at) == -1 && errno == EBUSY);
    close(f);
    snprintf(path, sizeof(path), "%s/one", at), snprintf(want, sizeof(want), "%s/one/two", at);
    check("folders", mkdir(path, 0755) == 0 && mkdir(want, 0755) == 0 && chdir(want) == 0);
    check("getcwd in one of them", getcwd(here, sizeof(here)) != NULL && strcmp(here, want) == 0);
    check("umount: somebody is in it", umount(at) == -1 && errno == EBUSY);
    int deep = 0;
    while (deep < 300 && mkdir("d", 0755) == 0 && chdir("d") == 0) deep++;
    check("300 folders in each other", deep == 300);
    check("back out", chdir("/") == 0);
    check("umount", umount(at) == 0);
    snprintf(path, sizeof(path), "%s/file", at);
    check("nothing is left", access(path, F_OK) == -1 && errno == ENOENT);
    int again = 0;
    while (again < 50 && mount("none", at, "tmpfs", 0, NULL) == 0 && mkdir(path, 0755) == 0 && umount(at) == 0) again++;
    check("50 times more", again == 50);
    rmdir(at);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
