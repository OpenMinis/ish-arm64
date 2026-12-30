// A symbolic link and what follows it in a path are joined into one path, which
// can be too long although neither is: ENAMETOOLONG. It ran over a buffer on the
// host's stack and ended the whole emulator. (Linux walks the two one after the
// other and finds the file; that is right here, too.) Prints "N passed, M failed".
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

// "./././..." behind what is in path, up to this length
static void lengthen(char *path, size_t length) {
    size_t at = strlen(path);
    while (at + 2 <= length)
        memcpy(path + at, "./", 3), at += 2;
}

int main(void) {
    char folder[] = "/tmp/linkXXXXXX", target[1024], path[PATH_MAX];
    struct stat st;
    if (mkdtemp(folder) == NULL || chdir(folder) != 0) {
        perror("a folder");
        return 1;
    }
    close(open("file", O_CREAT | O_WRONLY, 0644));
    snprintf(target, sizeof(target), "%s/", folder);
    lengthen(target, 1000);
    check("a long link from the root", symlink(target, "root") == 0);
    strcpy(target, "./");
    lengthen(target, 1000);
    check("a long link from here", symlink(target, "here") == 0);

    static const char *const links[] = {"root/", "here/"};
    for (int i = 0; i < 2; i++) {
        char what[80];
        strcpy(path, links[i]);
        lengthen(path, 2000);
        strcat(path, "file");
        snprintf(what, sizeof(what), "%s and a path that both fit", links[i]);
        check(what, stat(path, &st) == 0 && S_ISREG(st.st_mode));
        strcpy(path, links[i]);
        lengthen(path, PATH_MAX - 10);
        strcat(path, "file");
        int same = 1;
        for (int k = 0; k < 20; k++) {
            int found = stat(path, &st);
            same &= found == 0 || errno == ENAMETOOLONG;
        }
        snprintf(what, sizeof(what), "%s and a path that is too long with it", links[i]);
        check(what, same);
        strcpy(path, links[i]);
        lengthen(path, PATH_MAX - 10);
        strcat(path, "new");
        int fd = open(path, O_CREAT | O_WRONLY, 0644);
        snprintf(what, sizeof(what), "%s the same with open()", links[i]);
        check(what, fd >= 0 || errno == ENAMETOOLONG);
        close(fd);
    }
    unlink("root"), unlink("here"), unlink("file"), unlink("new");
    chdir("/"), rmdir(folder);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
