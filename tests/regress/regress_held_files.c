// A folder or a file that one thread uses while another one closes it, or goes
// elsewhere: the working directory was used without being held, and so were the
// descriptors of the ...at() calls, fstat() and others. What was read then had
// been given back. Whether it shows depends on the timing: the emulator ends, or
// it does not. And a call lets go of what it held.
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
    if (ok) passed++; else failed++;
}

static atomic_int stop, folder = -1, bad, looked;
static const char *const folders[] = {"/tmp/held-files/a", "/tmp/held-files/b/with/a/longer/name"};

static void *goes(void *arg) {
    (void) arg;
    for (unsigned i = 0; !stop; i++)
        if (chdir(folders[i % 2]) != 0)
            bad++;
    return NULL;
}
static void *opens(void *arg) {
    (void) arg;
    for (unsigned i = 0; !stop; i++) {
        int f = open(folders[i % 2], O_RDONLY | O_DIRECTORY);
        folder = f;
        sched_yield();
        close(f);
    }
    return NULL;
}
static void *looks(void *arg) {
    (void) arg;
    struct stat st;
    char buf[4096];
    while (!stop) {
        if (stat("file", &st) != 0 || access("file", F_OK) != 0 || getcwd(buf, sizeof(buf)) == NULL)
            bad++;
        // the number may belong to nothing, or to something else by now
        int f = folder;
        fstatat(f, "file", &st, 0);
        fstat(f, &st);
        faccessat(f, "file", F_OK, 0);
        readlinkat(f, "file", buf, sizeof(buf));
        looked++;
    }
    return NULL;
}

static ssize_t send_file(int s, int f) {
    char byte = 'x';
    struct iovec iov = {&byte, 1};
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &f, sizeof(int));
    return sendmsg(s, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void run(void *(*const what[])(void *), int count, int ms, void *arg) {
    pthread_t threads[8];
    stop = 0;
    for (int i = 0; i < count; i++)
        pthread_create(&threads[i], NULL, what[i], arg);
    usleep(ms * 1000);
    stop = 1;
    for (int i = 0; i < count; i++)
        pthread_join(threads[i], NULL);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (system("rm -rf /tmp/held-files; mkdir -p /tmp/held-files/a /tmp/held-files/b/with/a/longer/name; "
               "for d in a b/with/a/longer/name; do echo x > /tmp/held-files/$d/file; done") != 0)
        return 1;
    chdir(folders[0]);

    run((void *(*const[])(void *)) {goes, opens, looks, looks, looks, looks}, 6, 2500, NULL);
    check("paths from the working directory while it changes", bad == 0 && looked > 0);

    // and let go: once the only writer is closed, the reader sees the end
    static const char *const what[] = {"fstat()", "fstatat()", "statx()", "fstatfs()", "faccessat()", "readlinkat()", "utimensat()", "fchmod()",
        "fchown()", "the xattr calls", "sendfile()", "splice()", "copy_file_range()", "execveat()", "signalfd4()", "sendmsg()", "dup()", "fchdir()", "flock()"};
    int kept = 0;
    for (unsigned i = 0; i < sizeof(what) / sizeof(*what); i++) {
        unlink("/tmp/held-files/fifo");
        mkfifo("/tmp/held-files/fifo", 0600);
        int r = open("/tmp/held-files/fifo", O_RDONLY | O_NONBLOCK), w = open("/tmp/held-files/fifo", O_WRONLY), d = open("/tmp/held-files/a", O_RDONLY);
        int file = open("/tmp/held-files/a/file", O_RDONLY), two[2];
        char buf[256];
        struct stat st;
        long set = 0;
        switch (i) {
            case 0: fstat(w, &st); break;
            case 1: fstatat(w, "", &st, AT_EMPTY_PATH); fstatat(w, "x", &st, 0); break;
            case 2: syscall(SYS_statx, w, "", AT_EMPTY_PATH, 0xfff, buf); syscall(SYS_statx, w, "x", 0, 0xfff, buf); break;
            case 3: syscall(SYS_fstatfs, w, buf); break;
            case 4: faccessat(w, "x", F_OK, 0); break;
            case 5: readlinkat(w, "x", buf, sizeof(buf)); readlinkat(w, "", buf, sizeof(buf)); break;
            case 6: utimensat(w, "x", NULL, 0); syscall(SYS_utimensat, w, NULL, NULL, 0); break;
            case 7: fchmod(w, 0600); fchmodat(w, "x", 0600, 0); break;
            case 8: fchown(w, 0, 0); fchownat(w, "x", 0, 0, 0); break;
            case 9: syscall(SYS_fsetxattr, w, "trusted.x", "y", 1, 0); syscall(SYS_fgetxattr, w, "trusted.x", buf, 9);
                    syscall(SYS_flistxattr, w, buf, 9); syscall(SYS_fremovexattr, w, "trusted.x"); break;
            case 10: syscall(SYS_sendfile, w, file, NULL, 0); syscall(SYS_sendfile, d, w, NULL, 1); break;
            case 11: syscall(SYS_splice, file, NULL, w, NULL, 0, 0); syscall(SYS_splice, w, NULL, file, NULL, 1, 0); break;
            case 12: syscall(SYS_copy_file_range, file, NULL, w, NULL, 1, 0); syscall(SYS_copy_file_range, w, NULL, file, NULL, 1, 0); break;
            case 13: syscall(SYS_execveat, w, "x", NULL, NULL, 0); break;
            case 14: syscall(SYS_signalfd4, w, &set, 8, 0); break;
            case 15: socketpair(AF_UNIX, SOCK_DGRAM, 0, two); send_file(two[0], w); close(two[0]); close(two[1]); break;
            case 16: close(dup(w)); syscall(SYS_dup3, w, w, 0); break;
            case 17: fchdir(w); break;
            case 18: flock(w, LOCK_SH | LOCK_NB); flock(w, 0); break;
        }
        close(w);
        errno = 0;
        ssize_t n = read(r, buf, sizeof(buf));
        for (int wait = 0; n != 0 && wait < 50; wait++) {
            usleep(10000);
            n = read(r, buf, sizeof(buf));
        }
        if (n != 0) {
            printf("  kept by %s (%zd, errno %d)\n", what[i], n, errno);
            kept++;
        }
        close(r);
        close(d);
        close(file);
    }
    check("no call keeps a file that it has used", kept == 0);

    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
