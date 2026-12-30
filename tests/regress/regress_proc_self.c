// What a path means for one process is not what it means for another, or a moment later: /proc/self and its links, and
// folders that not everybody may pass. (Resolved paths are kept, for all processes together: fs/path.c. For a while the
// answer for /proc/self was, too, and a process read another one's files there; ttyname() failed with two terminals open.)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-58s %s\n", what, ok ? "ok" : "FAIL");
    ok ? passed++ : failed++;
}

static int pid_in(const char *path) {
    int pid = -1;
    FILE *f = fopen(path, "r");
    if (f != NULL) {
        if (fscanf(f, "%d", &pid) != 1)
            pid = -2;
        fclose(f);
    }
    return pid;
}

static int others(void) {
    for (int i = 0; i < 6; i++) {
        if (fork() == 0) {
            int wrong = 0;
            for (int k = 0; k < 1500; k++) {
                wrong += pid_in("/proc/self/stat") != getpid();
                char link[16] = "";
                wrong += readlink("/proc/self", link, sizeof(link) - 1) < 0 || atoi(link) != getpid();
            }
            _exit(wrong != 0);
        }
    }
    int st, bad = 0;
    while (wait(&st) > 0)
        bad += st != 0;
    return bad;
}

// Whether /proc/self/fd/9/in opens as what is there now.
static int behind(const char *folder) {
    int fd = open(folder, O_RDONLY | O_DIRECTORY);
    dup2(fd, 9);
    close(fd);
    char text[16] = "";
    int in = open("/proc/self/fd/9/in", O_RDONLY);
    ssize_t n = read(in, text, sizeof(text) - 1);
    close(in);
    return n > 0 && strcmp(text, folder + strlen(folder) - 1) == 0;
}

int main(void) {
    char base[64], a[80], b[80], path[96];
    snprintf(base, sizeof(base), "/tmp/proc_self_%d", getpid());
    snprintf(a, sizeof(a), "%s/a", base);
    snprintf(b, sizeof(b), "%s/b", base);
    mkdir(base, 0755), mkdir(a, 0755), mkdir(b, 0755);
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/in", i ? b : a);
        int fd = open(path, O_WRONLY | O_CREAT, 0644);
        write(fd, i ? "b" : "a", 1);
        close(fd);
    }

    check("/proc/self is the one that asks", others() == 0);
    check("a descriptor that is another folder now", behind(a) && behind(b) && behind(a));
    char text[4] = "";
    int ok = 1;
    for (int i = 0; i < 4; i++) {
        chdir(i & 1 ? b : a);
        int in = open("/proc/self/cwd/in", O_RDONLY);
        ok &= read(in, text, 1) == 1 && text[0] == (i & 1 ? 'b' : 'a');
        close(in);
    }
    check("/proc/self/cwd after chdir", ok);
    chdir("/");

    if (geteuid() == 0) {
        snprintf(path, sizeof(path), "%s/in", a);
        chmod(a, 0700);
        check("root passes a folder of its own", access(path, F_OK) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            setgid(1000), setuid(1000);
            struct stat st;
            _exit(!(stat(path, &st) < 0 && errno == EACCES));
        }
        int st;
        waitpid(pid, &st, 0);
        check("another user does not, right after", st == 0);
        chmod(a, 0755);
        int go[2], done[2];
        pipe(go), pipe(done);
        if ((pid = fork()) == 0) {
            setgid(1000), setuid(1000);
            char c;
            int first = stat(path, &(struct stat) {0});
            write(done[1], "x", 1), read(go[0], &c, 1);
            int second = stat(path, &(struct stat) {0});
            _exit(!(first == 0 && second < 0 && errno == EACCES));
        }
        char c;
        read(done[0], &c, 1);
        chmod(a, 0700);
        write(go[1], "x", 1);
        waitpid(pid, &st, 0);
        check("nor once it was closed to them", st == 0);
        chmod(a, 0755);
    }
    snprintf(path, sizeof(path), "rm -r %s", base);
    system(path);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
