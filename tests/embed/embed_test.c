// kernel/embed.h as a program uses it that links the kernel: programs with the host's
// pipes, places with mounts of their own, containers, control groups.
//   embed_test ROOTFS       (a fakefs root with busybox, as for ish -f; a copy, as it is written to)
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/cgroup.h"
#include "kernel/clone.h"
#include "kernel/embed.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/ns.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "fs/devices.h"
#include "fs/fd.h"
#include "fs/path.h"

// The numbers in embed_program.fds are of the C library that the app is written with.
// On Windows that is not what the kernel's own files, as this one, are compiled for.
#if defined(_WIN32) || defined(PLATFORM_NT)
int _pipe(int *ends, unsigned size, int mode);
int _read(int fd, void *buf, unsigned size);
int _close(int fd);
#define app_pipe(ends) _pipe(ends, 65536, 0x8000 /* _O_BINARY */)
#define app_read _read
#define app_close _close
#else
#define app_pipe pipe
#define app_read read
#define app_close close
#endif

static pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t told = PTHREAD_COND_INITIALIZER;
static struct { dword_t pid; int status; } ended[4096];
static unsigned ends;
static void on_end(void *context, dword_t pid, int status) {
    (void) context;
    pthread_mutex_lock(&lock_);
    ended[ends % 4096].pid = pid, ended[ends++ % 4096].status = status;
    pthread_cond_broadcast(&told);
    pthread_mutex_unlock(&lock_);
}
static int status_of(int pid) {
    pthread_mutex_lock(&lock_);
    for (;;) {
        for (unsigned i = 0; i < ends && i < 4096; i++) {
            if (ended[i].pid == (dword_t) pid) {
                int status = ended[i].status;
                ended[i].pid = 0;
                pthread_mutex_unlock(&lock_);
                return status;
            }
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 20;
        if (pthread_cond_timedwait(&told, &lock_, &until) == ETIMEDOUT) {
            pthread_mutex_unlock(&lock_);
            return -1;
        }
    }
}

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}

// A shell command in it; what it said, and how it ended.
static char said[8192];
static int run(struct embed_program program, const char *command) {
    int out[2];
    app_pipe(out);
    const char *const argv[] = {"sh", "-c", command, NULL}, *const envp[] = {"PATH=/bin:/usr/bin:/sbin:/usr/sbin", "WHO=me", NULL};
    program.file = "/bin/sh", program.argv = argv, program.envp = envp;
    program.fds[0] = -1, program.fds[1] = program.fds[2] = out[1];
    int pid = embed_start(&program);
    app_close(out[1]);
    size_t n = 0;
    for (ssize_t got; n < sizeof(said) - 1 && (got = app_read(out[0], said + n, sizeof(said) - 1 - n)) > 0;)
        n += got;
    said[n] = '\0';
    app_close(out[0]);
    return pid < 0 ? pid : status_of(pid);
}
static int says(struct embed_program program, const char *command, const char *want) {
    int status = run(program, command);
    if (status == 0 && strcmp(said, want) == 0)
        return 1;
    printf("  %s\n  -> %#x: %s", command, status, said);
    return 0;
}

static int own_proc(void *arg) {
    (void) arg;
    embed_umount("/proc");
    return embed_mount(&procfs, "proc", "/proc", "", 0);
}
static int refuses(void *arg) { (void) arg; return _EXDEV; }
static int put_file(void *arg) {
    struct fd *fd = generic_open(arg, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = fd->ops->write(fd, "here", 4);
    fd_close(fd);
    return n == 4 ? 0 : _EIO;
}
static int memory_at_mnt(void *arg) {
    (void) arg;
    int err = embed_mount(&tmpfs, "mine", "/mnt", "", 0);
    return err < 0 ? err : put_file("/mnt/file");
}
// A root of its own: the old one's folders, read-only, in a new one.
static int another_root(void *arg) {
    (void) arg;
    int err = embed_mount(&tmpfs, "root", "/mnt", "mode=755", 0);
    static const char *const folders[] = {"/mnt/bin", "/mnt/lib", "/mnt/proc", "/mnt/tmp", "/mnt/dev"};
    for (int i = 0; i < 5 && err == 0; i++)
        err = generic_mkdirat(AT_PWD, folders[i], 0755);
    if (err == 0)
        err = mount_bind("/bin", "/mnt/bin", false);
    if (err == 0)
        err = mount_bind("/lib", "/mnt/lib", false);
    if (err == 0)
        err = mount_bind("/dev", "/mnt/dev", true);
    if (err == 0)
        err = embed_mount(&procfs, "proc", "/mnt/proc", "", 0);
    return err < 0 ? err : embed_pivot("/mnt");
}
// A file system that says when it is let go.
static struct fs_ops counted;
static atomic_int let_go;
static int counted_umount(struct mount *mount) {
    let_go++;
    return tmpfs.umount(mount);
}
static int own_memory(void *arg) { (void) arg; return embed_mount(&counted, "mine", "/mnt", "", 0); }
static int called;
static void is_called(struct task *leader, void *arg) { (void) leader, (void) arg; called++; }
static void end(struct task *leader, void *arg) { deliver_signal(leader, *(int *) arg, SIGINFO_NIL); }

static void *many(void *arg) {
    long bad = 0;
    for (int i = 0; i < 40; i++) {
        char number[32];
        int out[2], status;
        snprintf(number, sizeof(number), "%d", i);
        app_pipe(out);
        const char *const argv[] = {"echo", number, NULL};
        int pid = embed_start(&(struct embed_program) {.file = "/bin/busybox", .argv = argv, .fds = {-1, out[1], out[1]}, .place = arg,
                .namespaces = i % 2 ? CLONE_NEWPID_ | CLONE_NEWNET_ | CLONE_NEWUTS_ : 0});
        app_close(out[1]);
        char got[32] = "";
        while (app_read(out[0], got + strlen(got), 31 - strlen(got)) > 0);
        app_close(out[0]);
        status = pid < 0 ? pid : status_of(pid);
        strcat(number, "\n");
        bad += status != 0 || strcmp(got, number) != 0;
    }
    return (void *) bad;
}

int main(int argc, char **argv) {
    if (argc != 2)
        return fprintf(stderr, "embed_test ROOTFS\n"), 2;
    char data[4096], source[4200];
    if (realpath(argv[1], data) == NULL)
        return perror(argv[1]), 2;
    snprintf(source, sizeof(source), "%s/data", data);
    const struct embed_program plain = {0};
    check("nothing before embed_boot()", embed_start(&plain) == _ENODEV && embed_do(NULL, own_proc, NULL) == _ENODEV);
    int err = do_mount(&fakefs, source, "", "", 0);
    if (err == 0)
        err = embed_boot(on_end, NULL);
    check("boot", err == 0 && embed_boot(on_end, NULL) == _EBUSY);
    if (err < 0)
        return printf("%d\n", err), 1;
    check("the host mounts", embed_do(NULL, own_proc, NULL) == 0 && embed_do(NULL, own_proc, NULL) == 0);

    struct embed_program program = {0};
    check("a program: its words, its environment, where it is", says(program, "echo $WHO $PWD $(id -u); cat", "me / 0\n"));
    program.workdir = "/bin", program.uid = 1000, program.gid = 100;
    check("somebody else, elsewhere", says(program, "echo $PWD $(id -u) $(id -g); touch /etc/no 2>/dev/null || echo refused", "/bin 1000 100\nrefused\n"));
    check("how it ends", run(plain, "exit 7") == 7 << 8 && run(plain, "kill -9 $$") == 9);
    const char *const words[] = {"x", NULL};
    check("one that is not there", embed_start(&(struct embed_program) {.file = "/bin/none", .argv = words, .fds = {-1, -1, -1}}) == _ENOENT &&
        embed_start(&(struct embed_program) {.file = "/bin/sh", .argv = words, .workdir = "/none", .fds = {-1, -1, -1}}) == _ENOENT &&
        embed_start(&(struct embed_program) {.file = "/bin/sh", .argv = words, .fds = {-1, 9999, -1}}) == _EBADF &&
        embed_start(&(struct embed_program) {.file = "/bin/sh", .argv = words, .fds = {-1, -1, -1}, .prepare = refuses}) == _EXDEV);

    struct embed_place *place = embed_place_new(), *other = embed_place_new();
    check("a place", !IS_ERR(place) && !IS_ERR(other) && embed_do(place, memory_at_mnt, NULL) == 0);
    program = (struct embed_program) {.place = place};
    check("what is mounted there is seen there", says(program, "cat /mnt/file; echo; echo more > /mnt/two; id -u", "here\n0\n"));
    check("and nowhere else", run(plain, "ls /mnt/file") != 0 && run((struct embed_program) {.place = other}, "ls /mnt/file") != 0);
    check("root there is not root of all", says(program, "mount -t real / /mnt 2>/dev/null || echo no; umount /mnt 2>/dev/null || echo no; mount -t tmpfs x /tmp && echo yes", "no\nno\nyes\n"));

    program = (struct embed_program) {.place = other, .namespaces = CLONE_NEWPID_ | CLONE_NEWNET_ | CLONE_NEWUTS_ | CLONE_NEWIPC_ | CLONE_NEWCGROUP_, .hostname = "box"};
    check("a root of its own", embed_do(other, another_root, NULL) == 0);
    check("a container", says(program, "echo $$ $(hostname) $(ls /); cat /proc/self/cgroup", "1 box bin dev lib proc tmp\n0::/\n"));
    program.prepare = own_proc;
    check("with a /proc of its own", says(program, "sleep 5 & ls /proc | grep -c '^[0-9]'; echo $(cat /proc/1/comm)", "4\nsh\n"));

    struct cgroup *group = NULL;
    check("a control group", cgroup_make(&cgroup_root, "embed", &group) == 0);
    program.group = group;
    int out[2];
    app_pipe(out);
    const char *const sleeping[] = {"sh", "-c", "sleep 100 & sleep 100 & echo up; wait", NULL}, *const envp[] = {"PATH=/bin", NULL};
    program.file = "/bin/sh", program.argv = sleeping, program.envp = envp, program.fds[0] = -1, program.fds[1] = out[1], program.fds[2] = -1;
    int pid = embed_start(&program);
    app_close(out[1]);
    char up[4] = "";
    check("who is in it", pid > 0 && app_read(out[0], up, 3) == 3 && embed_each(group, NULL, NULL) == 3 && embed_each(NULL, NULL, NULL) >= 3);
    struct ns *net = embed_namespace(pid, NS_NET), *all = embed_namespace(1, NS_NET);
    check("its namespaces", net != NULL && all != NULL && net != all && embed_namespace(30000, NS_NET) == NULL);
    if (net != NULL) ns_release(net);
    if (all != NULL) ns_release(all);
    int signal = SIGKILL_;
    embed_each(group, end, &signal);
    check("and their end", status_of(pid) == 9 && app_read(out[0], up, 1) == 0 && embed_each(group, NULL, NULL) == 0);
    app_close(out[0]);

    int ok = 1;
    counted = tmpfs;
    counted.umount = counted_umount;
    for (int i = 0; i < 40 && ok; i++) {
        struct embed_place *once = embed_place_new();
        ok = !IS_ERR(once) && embed_do(once, own_memory, NULL) == 0;
        const int status = run((struct embed_program) {.place = once, .group = group, .namespaces = i % 2 ? CLONE_NEWPID_ : 0}, "echo x > /mnt/x & sleep 0.01 & wait");
        embed_place_release(once);
        ok = ok && status == 0 && let_go == i + 1 && embed_each(group, is_called, NULL) == 0;
    }
    check("mounts go with the last program in a place", ok && called == 0);

    pthread_t threads[6];
    long bad = 0;
    for (int i = 0; i < 6; i++)
        pthread_create(&threads[i], NULL, many, i % 2 ? place : NULL);
    for (int i = 0; i < 6; i++) {
        void *result;
        pthread_join(threads[i], &result);
        bad += (long) result;
    }
    check("240 programs by six threads", bad == 0);
    embed_place_release(place);
    embed_place_release(other);
    check("nobody is left", embed_each(NULL, NULL, NULL) == 0);
    printf("%d passed, %d failed\n", passed, failed);
    fflush(stdout);
    _exit(failed != 0);
}
