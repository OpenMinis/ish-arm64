// A folder that only root may search stays closed to others, also right after
// root went through it. Where a path leads was remembered for 100 ms, for every
// process alike, and with it that the folders on the way may be searched. Has to
// be root. Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

// How often of 20 times this user reads the file, each right after root did.
static int reads(const char *path, int uid, int gid) {
    int count = 0;
    for (int i = 0; i < 20; i++) {
        struct stat st;
        if (stat(path, &st) != 0)
            return -1;
        pid_t pid = fork();
        if (pid == 0) {
            if (setgroups(0, NULL) != 0 || setgid(gid) != 0 || setuid(uid) != 0)
                _exit(2);
            int fd = open(path, O_RDONLY);
            _exit(fd >= 0 ? 0 : errno == EACCES ? 1 : 2);
        }
        int status;
        waitpid(pid, &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) == 2)
            return -1;
        count += WEXITSTATUS(status) == 0;
    }
    return count;
}

int main(void) {
    char folder[] = "/tmp/searchXXXXXX", in[64], path[80];
    if (mkdtemp(folder) == NULL || chmod(folder, 0755) != 0) {
        perror("a folder");
        return 1;
    }
    snprintf(in, sizeof(in), "%s/in", folder), snprintf(path, sizeof(path), "%s/file", in);
    mkdir(in, 0700);
    struct stat st;
    stat(in, &st);
    int uid = st.st_uid + 1000, gid = st.st_gid, other = gid + 1000;
    close(open(path, O_CREAT | O_WRONLY, 0644));
    chmod(path, 0644);
    check("0700: another user", reads(path, uid, other) == 0);
    chmod(in, 0710);
    check("0710: another group", reads(path, uid, other) == 0);
    check("0710: the folder's group", reads(path, uid, gid) == 20);
    chmod(in, 0701);
    check("0701: another user", reads(path, uid, other) == 20);
    check("0701: the folder's group", reads(path, uid, gid) == 0);
    chmod(in, 0755);
    check("0755: another user", reads(path, uid, other) == 20);
    unlink(path), rmdir(in), rmdir(folder);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
