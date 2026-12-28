// A chroot() holds: neither ".." nor a symbolic link leads out of it, and the
// paths the kernel tells (getcwd, /proc/self/cwd) begin at the new root. It only
// changed where a path with a slash in front began. Has to be root. Passes on
// Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

static void put(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (write(fd, text, strlen(text)) < 0)
        perror(path);
    close(fd);
}
static int says(const char *path, const char *text) {
    char buf[64] = "";
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n >= 0 && strcmp(buf, text) == 0;
}

static void inside(int out_dir, int out_file, int in_file) {
    char buf[4096];
    check("chroot", chroot("jail") == 0);
    check("the folder one was in is still there", says("file", "outside"));
    check("and .. from it goes on", chdir("..") == 0 && access("jail", F_OK) == -1);
    check("chdir to the root", chdir("/") == 0 && says("file", "inside"));
    check(".. at the root", says("../file", "inside") && says("/../../../file", "inside"));
    check(".. more often than there are folders", chdir("/a/b") == 0 && says("../../../../../file", "inside"));
    check("getcwd", getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/a/b") == 0);
    check("a link to an absolute path", says("/a/absolute", "inside"));
    check("a link with too many ..", says("/a/up", "inside"));
    check("a link to a folder, and .. behind it", says("/a/folder/../file", "inside"));
    check("a link to the root", says("/a/top/file", "inside"));
    check("realpath", realpath("/a/absolute", buf) != NULL && strcmp(buf, "/file") == 0);
    check("a new file at an absolute path", (put("/new", "new"), says("../../new", "new")));
    check("a descriptor from outside still leads there", fchdir(out_dir) == 0 && says("file", "outside"));
    chdir("/");
    if (mkdir("/proc", 0755) == 0 && mount("proc", "/proc", "proc", 0, NULL) == 0) {
        char name[64];
        ssize_t n = chdir("/a") == 0 ? readlink("/proc/self/cwd", buf, sizeof(buf) - 1) : -1;
        check("/proc/self/cwd says it from the root", n == 2 && memcmp(buf, "/a", 2) == 0);
        check("and leads there", says("/proc/self/cwd/../file", "inside"));
        n = readlink("/proc/self/root", buf, sizeof(buf) - 1);
        check("/proc/self/root is /", n == 1 && buf[0] == '/' && says("/proc/self/root/file", "inside"));
        snprintf(name, sizeof(name), "/proc/self/fd/%d", in_file);
        check("/proc/self/fd: a file inside", says(name, "inside"));
        snprintf(name, sizeof(name), "/proc/self/fd/%d", out_file);
        check("/proc/self/fd: one from outside", says(name, "outside"));
        chdir("/"), umount("/proc");
    }
    check("another one in it", mkdir("/a/second", 0755) == 0 && (put("/a/second/file", "second"), chroot("/a/second")) == 0 &&
            chdir("/") == 0 && says("../file", "second"));
    // Somebody else, whom the folders on the way to the root do not let pass
    check("who may not go the way to the root", setgid(1000) == 0 && setuid(1000) == 0 && says("/file", "second"));
}

int main(void) {
    char folder[] = "/tmp/chrootXXXXXX", target[128];
    if (mkdtemp(folder) == NULL || chdir(folder) != 0) {
        perror("a folder");
        return 1;
    }
    put("file", "outside");
    mkdir("jail", 0755), mkdir("jail/a", 0755), mkdir("jail/a/b", 0755);
    put("jail/file", "inside");
    snprintf(target, sizeof(target), "/file");
    symlink(target, "jail/a/absolute"), symlink("../../../../file", "jail/a/up");
    symlink("/a/b", "jail/a/folder"), symlink("/", "jail/a/top");
    put("jail/a/file", "inside");
    int out_dir = open(".", O_RDONLY), out_file = open("file", O_RDONLY), in_file = open("jail/file", O_RDONLY);
    pid_t pid = fork();
    if (pid == 0) {
        inside(out_dir, out_file, in_file);
        printf("%d passed, %d failed\n", passed, failed);
        fflush(stdout);
        _exit(failed != 0);
    }
    int status;
    waitpid(pid, &status, 0);
    chdir("/");
    snprintf(target, sizeof(target), "rm -r %s", folder);
    return system(target) != 0 || status != 0;
}
