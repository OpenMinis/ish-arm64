// File systems that are on no device each have a number of their own: two files with one (st_dev, st_ino) are the same file to
// diff, cmp, cp and tar, which then do not read them. However many were mounted before, no other one that is there has it.
// Has to be root. Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }

#define STAY 4
#define TIMES 400
static const char *const stay[STAY] = {"one", "two", "terminals", "layers"};

int main(void) {
    char at[] = "/tmp/devsXXXXXX", options[128];
    if (mkdtemp(at) == NULL || chdir(at) != 0 || mkdir("over", 0755) != 0) {
        printf("cannot begin: %s\n", strerror(errno));
        return 1;
    }
    struct stat there[STAY], st;
    int ready = 1, alike = 0;
    for (int i = 0; i < STAY; i++) {
        ready &= mkdir(stay[i], 0755) == 0 && mount("none", stay[i], i == 2 ? "devpts" : "tmpfs", 0, i == 2 ? "newinstance" : NULL) == 0;
        ready &= stat(stay[i], &there[i]) == 0;
        for (int k = 0; k < i; k++)
            alike += there[i].st_dev == there[k].st_dev;
    }
    check("three tmpfs and a devpts", ready);
    check("each is on a device of its own", ready && alike == 0);
    ready = mkdir("layers/low", 0755) == 0 && mkdir("layers/up", 0755) == 0 && mkdir("layers/work", 0755) == 0;
    snprintf(options, sizeof(options), "lowerdir=%s/layers/low,upperdir=%s/layers/up,workdir=%s/layers/work", at, at, at);

    int times = 0;
    alike = 0;
    while (ready && times < TIMES && mount("none", "over", "overlay", 0, options) == 0) {
        if (stat("over", &st) == 0)
            for (int i = 0; i < STAY; i++)
                if (st.st_dev == there[i].st_dev && alike++ == 0)
                    printf("  mount %d and %s are both on %u:%u\n", times, stay[i], major(st.st_dev), minor(st.st_dev));
        if (umount("over") != 0)
            break;
        times++;
    }
    check("an overlay, 400 times", times == TIMES);
    check("never on the device of another", times > 0 && alike == 0);

    for (int i = STAY; i-- > 0;)
        umount(stay[i]), rmdir(stay[i]);
    rmdir("over");
    if (chdir("/") == 0)
        rmdir(at);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
