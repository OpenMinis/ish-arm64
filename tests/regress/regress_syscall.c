// Regression tests for the fs/wait syscall fixes landed on fix/ish-issue-batch.
//
// Each block below pins the observable behaviour of one bug so a future change
// that reintroduces it fails here instead of in a user's shell. The comment on
// each block records what the bug actually looked like before the fix.
//
// Build for the guest (static, so no rootfs libc is required):
//   aarch64-linux-musl-gcc -static -O0 -o regress_syscall regress_syscall.c
// Run inside iSH:
//   ish -r <rootfs> /tmp/regress_syscall
//
// Exit status is 0 when every case passes, 1 otherwise. See tests/regress/run.sh.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <poll.h>
#include <sys/auxv.h>
#include <setjmp.h>
#include <stdbool.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int pass, fail;

static void check(int ok, const char *what) {
    if (ok) {
        pass++;
        printf("  PASS  %s\n", what);
    } else {
        fail++;
        printf("  FAIL  %s   (errno=%d %s)\n", what, errno, strerror(errno));
    }
}

static void section(const char *title) {
    printf("\n=== %s ===\n", title);
}

static double now_sec(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(double seconds) {
    struct timespec t = {(time_t)seconds, (long)((seconds - (int)seconds) * 1e9)};
    nanosleep(&t, NULL);
}

// Burn CPU rather than sleeping, so the child is genuinely running (this is
// what cc1 does, and it is the shape that triggered the waitpid bug).
static void burn(double seconds) {
    double t0 = now_sec();
    volatile unsigned x = 0;
    while (now_sec() - t0 < seconds)
        for (int i = 0; i < 200000; i++)
            x += i;
}

// ---------------------------------------------------------------------------
// #30 — O_DIRECTORY carried the x86 value (1<<16) instead of aarch64's 0x4000,
// so the ENOTDIR check in generic_openat() never fired for any guest, and
// 1<<16 (arm64's O_DIRECT) was misread as O_DIRECTORY. GNU cp probes its
// destination with open(dst, O_PATH|O_DIRECTORY); the bogus success made it
// treat an existing regular file as a directory and fail with
// "cannot create regular file '<dst>/<src>': Not a directory".
// ---------------------------------------------------------------------------
static void test_o_directory(const char *file, const char *dir) {
    section("#30 O_DIRECTORY flag value");

    errno = 0;
    int fd = open(file, O_RDONLY | O_DIRECTORY);
    check(fd < 0 && errno == ENOTDIR, "open(regular file, O_DIRECTORY) -> ENOTDIR");
    if (fd >= 0)
        close(fd);

    errno = 0;
    fd = open(file, O_PATH | O_DIRECTORY);
    check(fd < 0 && errno == ENOTDIR, "open(regular file, O_PATH|O_DIRECTORY) -> ENOTDIR");
    if (fd >= 0)
        close(fd);

    // Guard the other direction: the fix must not break real directories.
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    check(fd >= 0, "open(directory, O_DIRECTORY) still succeeds");
    if (fd >= 0)
        close(fd);

    DIR *dp = opendir(dir);
    check(dp != NULL, "opendir(directory) still succeeds");
    if (dp != NULL) {
        int entries = 0;
        while (readdir(dp) != NULL)
            entries++;
        check(entries > 0, "readdir() returns entries");
        closedir(dp);
    }

    errno = 0;
    fd = open(dir, O_WRONLY);
    check(fd < 0 && errno == EISDIR, "open(directory, O_WRONLY) -> EISDIR");
    if (fd >= 0)
        close(fd);

    // 1<<16 is O_DIRECT on aarch64. It must not be mistaken for O_DIRECTORY.
    errno = 0;
    fd = open(file, O_RDONLY | O_DIRECT);
    check(fd >= 0, "open(regular file, O_DIRECT) succeeds (not read as O_DIRECTORY)");
    if (fd >= 0)
        close(fd);

    check(O_DIRECTORY == 0x4000, "guest O_DIRECTORY == 0x4000 (aarch64 ABI)");
    check((O_DIRECTORY & O_DIRECT) == 0, "O_DIRECTORY does not overlap O_DIRECT");
    check((O_DIRECTORY & O_NOFOLLOW) == 0, "O_DIRECTORY does not overlap O_NOFOLLOW");
    check((O_DIRECTORY & O_PATH) == 0, "O_DIRECTORY does not overlap O_PATH");
}

// ---------------------------------------------------------------------------
// Opening with O_NONBLOCK cleared O_APPEND, so appends overwrote the start of
// the file; and root was told it may execute a file nobody may.
static void test_append_nonblock(void) {
    section("O_APPEND with O_NONBLOCK; access(X_OK) as root");
    const char *path = "/tmp/regress_append";
    unlink(path);
    for (int i = 0; i < 2; i++) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK, 0600);
        check(fcntl(fd, F_GETFL) & O_APPEND, "F_GETFL shows O_APPEND");
        write(fd, "line\n", 5);
        close(fd);
    }
    struct stat st;
    check(stat(path, &st) == 0 && st.st_size == 10, "the second append follows the first");
    check(access(path, X_OK) == -1 && errno == EACCES, "access(X_OK) of a 0600 file");
    check(access(path, R_OK | W_OK) == 0, "access(R_OK | W_OK)");
    chmod(path, 0700);
    check(access(path, X_OK) == 0, "access(X_OK) of a 0700 file");
    unlink(path);

    // fchmodat2: without it GNU tar failed on archives with symlinks
    const char *link = "/tmp/regress_append_link";
    unlink(link);
    symlink("nowhere", link);
    long rc = syscall(452, AT_FDCWD, link, 0777, AT_SYMLINK_NOFOLLOW);
    check(rc == -1 && errno == EOPNOTSUPP, "fchmodat2(symlink, NOFOLLOW) is EOPNOTSUPP");
    unlink(link);
}

// pihole-FTL grows its shared memory with mremap, and looks at its capabilities
static void test_mremap_shared_file(void) {
    const char *path = "/tmp/regress_mremap";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ftruncate(fd, 4096);
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    strcpy(p, "first");
    ftruncate(fd, 40960);
    p = mremap(p, 4096, 20000, MREMAP_MAYMOVE);
    check(p != MAP_FAILED && strcmp(p, "first") == 0, "mremap grows a shared file mapping");
    if (p != MAP_FAILED) {
        strcpy(p + 16384, "fifth");
        // in the way, so that it has to move
        mmap(p + 20480, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        char *q = mremap(p, 20000, 40960, MREMAP_MAYMOVE);
        check(q != MAP_FAILED && strcmp(q, "first") == 0 && strcmp(q + 16384, "fifth") == 0,
              "mremap moves a shared file mapping");
        if (q != MAP_FAILED)
            strcpy(q + 36864, "tenth");
        char buf[6] = "";
        pread(fd, buf, 6, 36864);
        check(strcmp(buf, "tenth") == 0, "the moved mapping writes to the file");
    }
    close(fd);
    unlink(path);

    unsigned header[2] = {0x20080522, 0}, caps[6];
    memset(caps, 0xaa, sizeof(caps));
    long rc = syscall(SYS_capget, header, caps);
    check(rc == 0 && caps[3] != 0xaaaaaaaa && (geteuid() != 0 || (caps[0] & 1)), "capget fills in the capabilities");
}

// psutil, ps and top read these
static int proc_has(const char *path, const char *text) {
    char buf[8192];
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    return n > 0 && memmem(buf, n, text, strlen(text)) != NULL;
}
static void test_proc_pid_files(void) {
    char line[64];
    snprintf(line, sizeof(line), "\nPid:\t%d\n", getpid());
    check(proc_has("/proc/self/status", line), "/proc/self/status has the pid");
    snprintf(line, sizeof(line), "\nUid:\t%d\t%d\t", getuid(), geteuid());
    check(proc_has("/proc/self/status", line), "/proc/self/status has the user");
    check(proc_has("/proc/self/comm", "\n"), "/proc/self/comm");
    check(proc_has("/proc/self/limits", "Max open files"), "/proc/self/limits");
    extern char **environ;
    check(environ[0] == NULL || proc_has("/proc/self/environ", environ[0]), "/proc/self/environ has the environment");
    check(proc_has("/proc/loadavg", "."), "/proc/loadavg");
}

// #30 follow-up — O_NOFOLLOW was translated to the host open(), but
// generic_openat() resolves the final path component itself before the
// filesystem's open() runs, so the host flag was a no-op and
// open(symlink, O_NOFOLLOW) wrongly returned an fd to the link target.
// ---------------------------------------------------------------------------
static void test_o_nofollow(const char *file, const char *link) {
    section("#30 O_NOFOLLOW honored during path resolution");

    unlink(link);
    if (symlink(file, link) != 0) {
        printf("  SKIP  cannot create symlink %s: %s\n", link, strerror(errno));
        return;
    }

    errno = 0;
    int fd = open(link, O_RDONLY | O_NOFOLLOW);
    check(fd < 0 && errno == ELOOP, "open(symlink, O_NOFOLLOW) -> ELOOP");
    if (fd >= 0)
        close(fd);

    fd = open(file, O_RDONLY | O_NOFOLLOW);
    check(fd >= 0, "open(regular file, O_NOFOLLOW) still succeeds");
    if (fd >= 0)
        close(fd);

    // Without O_NOFOLLOW the symlink must still resolve.
    fd = open(link, O_RDONLY);
    check(fd >= 0, "open(symlink) without O_NOFOLLOW still follows");
    if (fd >= 0)
        close(fd);

    unlink(link);
}

// ---------------------------------------------------------------------------
// #31 — fakefs_stat()'s hook-routed branch memset the statbuf and then filled
// fields by hand, but never set dev (nor nlink/blksize). fstat() went through
// realfs/copy_stat and did set it, so stat() and fstat() on one file reported
// the same inode with different st_dev. GNU coreutils' psame_inode() reads
// that as "the file was replaced while being copied" and cp refuses to copy.
//
// Runs against whatever path it is given, so it is meaningful on a plain
// rootfs and on a fakefs mount point alike.
// ---------------------------------------------------------------------------
static void test_stat_fstat_agreement(const char *path) {
    section("#31 stat/fstat agreement (psame_inode)");
    printf("  path: %s\n", path);

    struct stat s, f;
    if (stat(path, &s) != 0) {
        printf("  SKIP  stat(%s): %s\n", path, strerror(errno));
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("  SKIP  open(%s): %s\n", path, strerror(errno));
        return;
    }
    if (fstat(fd, &f) != 0) {
        printf("  SKIP  fstat(%s): %s\n", path, strerror(errno));
        close(fd);
        return;
    }

    check(s.st_dev == f.st_dev, "stat.st_dev == fstat.st_dev");
    check(s.st_ino == f.st_ino, "stat.st_ino == fstat.st_ino");
    check(s.st_dev != 0, "stat.st_dev != 0");
    check(s.st_nlink > 0, "stat.st_nlink > 0 (0 reads as an unlinked file)");
    check(s.st_blksize > 0, "stat.st_blksize > 0 (0 breaks cp's buffer sizing)");
    // Fields that were already correct before the fix must stay correct.
    check(s.st_size == f.st_size, "stat.st_size == fstat.st_size");
    check(s.st_mode == f.st_mode, "stat.st_mode == fstat.st_mode");
    check(s.st_mtime == f.st_mtime, "stat.st_mtime == fstat.st_mtime");
    close(fd);
}

// ---------------------------------------------------------------------------
// #29 — do_wait() waits with a 1-second bounded timeout (a workaround for
// macOS condvars). It tested `if (wait_for(...))`, which is true for both
// _EINTR and _ETIMEDOUT, so every expiry of that internal timeout was
// reported to the guest as a signal and waitpid returned EINTR. Any child
// running longer than a second broke its parent; gcc died with
// "failed to get exit status: Interrupted system call" at ~1.01s.
// ---------------------------------------------------------------------------
static void test_waitpid_across_timeout(void) {
    section("#29 waitpid across the 1s internal timeout");

    // Straddle the boundary: the bug appears the moment a child outlives it.
    static const double points[] = {0.2, 0.9, 1.0, 1.1, 1.5, 2.0};
    int bad = 0;
    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        pid_t p = fork();
        if (p == 0) {
            // Alternate sleeping and burning so both blocked and runnable
            // children are covered.
            if (i % 2)
                burn(points[i]);
            else
                nap(points[i]);
            _exit(40 + i);
        }
        int st = 0;
        errno = 0;
        pid_t r = waitpid(p, &st, 0);
        int ok = (r == p && WIFEXITED(st) && WEXITSTATUS(st) == (int)(40 + i));
        if (!ok) {
            bad++;
            printf("  child %.1fs -> waitpid=%d errno=%d(%s) exited=%d code=%d\n",
                   points[i], (int)r, errno, r < 0 ? strerror(errno) : "-",
                   WIFEXITED(st), WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
    }
    check(bad == 0, "children at 0.2/0.9/1.0/1.1/1.5/2.0s all reaped, no EINTR");

    // The zombie must actually be gone once waitpid returns.
    pid_t p = fork();
    if (p == 0) {
        nap(1.2);
        _exit(44);
    }
    int st = 0;
    check(waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 44, "slow child reaped");
    errno = 0;
    check(waitpid(p, &st, WNOHANG) < 0 && errno == ECHILD,
          "no leftover zombie (second wait -> ECHILD)");

    // Several concurrent slow children, reaped through wait().
    pid_t kids[3];
    for (int i = 0; i < 3; i++) {
        kids[i] = fork();
        if (kids[i] == 0) {
            burn(1.1 + 0.2 * i);
            _exit(50 + i);
        }
    }
    int reaped = 0;
    for (int i = 0; i < 3; i++) {
        int s2;
        pid_t r = wait(&s2);
        if (r > 0 && WIFEXITED(s2) && WEXITSTATUS(s2) >= 50 && WEXITSTATUS(s2) <= 52)
            reaped++;
    }
    check(reaped == 3, "3 concurrent slow children all reaped via wait()");
    errno = 0;
    check(wait(&st) < 0 && errno == ECHILD, "wait() -> ECHILD when no children remain");
}

// ---------------------------------------------------------------------------
// A real signal must still interrupt waitpid. The #29 fix narrows got_signal
// to _EINTR only, so this guards against over-correcting it away.
// ---------------------------------------------------------------------------
static volatile sig_atomic_t handler_ran;
static void on_usr1(int sig) { (void)sig; handler_ran = 1; }

static void test_signal_still_interrupts(void) {
    section("#29 real signals still interrupt waitpid");

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    handler_ran = 0;

    pid_t child = fork();
    if (child == 0) {
        nap(4);
        _exit(7);
    }
    pid_t killer = fork();
    if (killer == 0) {
        nap(0.3);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }

    double t0 = now_sec();
    int st = 0;
    errno = 0;
    pid_t r = waitpid(child, &st, 0);
    double elapsed = now_sec() - t0;

    check(r < 0 && errno == EINTR, "SIGUSR1 during waitpid -> EINTR");
    check(handler_ran == 1, "signal handler ran");
    // If this fires at ~1s it means the internal timeout was misreported again.
    check(elapsed < 1.0, "interrupted at the signal, not at the 1s timeout");
    check(waitpid(child, &st, 0) == child && WEXITSTATUS(st) == 7,
          "child still reapable after EINTR");
    waitpid(killer, NULL, 0);
}

// ---------------------------------------------------------------------------
// waitid siginfo — do_wait() produces the raw wait(2) status word, which is
// what wait4 wants. sys_waitid handed that straight to userspace instead of
// decoding it, so si_status was 7936 for exit(31) (31<<8) and si_code was
// always 0, leaving a killed child indistinguishable from an exited one.
// si_uid was never assigned at all on the wait path.
// ---------------------------------------------------------------------------
static void test_waitid_siginfo(void) {
    section("waitid si_status / si_code / si_uid");

    uid_t me = getuid();

    // exit(N) -> CLD_EXITED / N, including both ends of the byte.
    static const int codes[] = {0, 31, 255};
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        pid_t p = fork();
        if (p == 0)
            _exit(codes[i]);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        char msg[96];
        snprintf(msg, sizeof msg, "exit(%d) -> CLD_EXITED, si_status=%d", codes[i], codes[i]);
        check(r == 0 && si.si_code == CLD_EXITED && si.si_status == codes[i], msg);
        if (i == 1) {
            check(si.si_signo == SIGCHLD, "si_signo == SIGCHLD");
            check(si.si_pid == p, "si_pid == child pid");
            check(si.si_uid == me, "si_uid == child uid");
        }
    }

    // Killed by a signal -> CLD_KILLED / signal number.
    static const int sigs[] = {SIGKILL, SIGTERM};
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        pid_t p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, sigs[i]);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        char msg[96];
        snprintf(msg, sizeof msg, "killed by %d -> CLD_KILLED, si_status=%d", sigs[i], sigs[i]);
        check(r == 0 && si.si_code == CLD_KILLED && si.si_status == sigs[i], msg);
        if (i == 0)
            check(si.si_uid == me, "si_uid set on CLD_KILLED too");
    }

    // Stopped -> CLD_STOPPED / stopping signal.
    {
        pid_t p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, SIGSTOP);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WSTOPPED);
        check(r == 0 && si.si_code == CLD_STOPPED && si.si_status == SIGSTOP,
              "SIGSTOP -> CLD_STOPPED, si_status=SIGSTOP");
        kill(p, SIGCONT);
        kill(p, SIGKILL);
        siginfo_t reap;
        waitid(P_PID, p, &reap, WEXITED);
    }

    // A child that drops privileges must report its own uid, not the parent's.
    // This is the only case that can distinguish the si_uid bug, since
    // everything else here runs as a single uid.
    {
        pid_t p = fork();
        if (p == 0) {
            if (setuid(1000) != 0)
                _exit(99);
            _exit(12);
        }
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED);
        if (r == 0 && si.si_status == 99) {
            printf("  SKIP  setuid(1000) not permitted here; cannot test uid change\n");
        } else {
            check(r == 0 && si.si_status == 12, "child reached exit(12) after setuid(1000)");
            check(si.si_uid == 1000, "si_uid == 1000 (child's uid, not the parent's)");
        }
    }

    // WNOHANG with nothing ready must not report a scanned candidate's uid.
    {
        pid_t p = fork();
        if (p == 0) {
            nap(1.0);
            _exit(13);
        }
        nap(0.2);
        siginfo_t si;
        memset(&si, 0, sizeof si);
        int r = waitid(P_PID, p, &si, WEXITED | WNOHANG);
        check(r == 0 && si.si_pid == 0, "WNOHANG reports si_pid=0 while the child runs");
        check(si.si_uid == 0, "WNOHANG leaves si_uid=0 (no stale uid)");
        siginfo_t reap;
        waitid(P_PID, p, &reap, WEXITED);
    }

    // wait4/waitpid must keep seeing the *raw* encoding — only waitid decodes.
    {
        pid_t p = fork();
        if (p == 0)
            _exit(31);
        int st = 0;
        pid_t r = waitpid(p, &st, 0);
        check(r == p && WIFEXITED(st) && WEXITSTATUS(st) == 31,
              "waitpid still sees raw status (WIFEXITED/WEXITSTATUS)");

        p = fork();
        if (p == 0) {
            nap(10);
            _exit(0);
        }
        nap(0.3);
        kill(p, SIGKILL);
        st = 0;
        r = waitpid(p, &st, 0);
        check(r == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
              "waitpid still sees raw status (WIFSIGNALED/WTERMSIG)");
    }
}

// POSIX timer, SIGEV_SIGNAL. sys_timer_create's SIGEV_SIGNAL branch left
// timer->thread_pid at 0, and posix_timer_callback resolves its target with
// pid_get_task(thread_pid) -- pid 0 is never a live task, so the lookup
// returned NULL and the callback dropped the signal. Both syscalls reported
// success and the clock expired on time; nothing was ever delivered.
//
// The user-visible symptom was that GNU coreutils `timeout` never fired:
// `timeout 3 sleep 300` ran the full 300s and exited 0, which reads from the
// outside as "processes cannot be killed". busybox's timeout was unaffected
// because it polls with kill(pid, 0) instead of arming a timer.
static volatile sig_atomic_t timer_fired;
static void timer_sigalrm(int sig) { (void) sig; timer_fired = 1; }

static void test_posix_timer_sigev_signal(void) {
    section("posix timer SIGEV_SIGNAL delivery");

    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = timer_sigalrm;
    sigaction(SIGALRM, &sa, &old);

    // The NULL-sigevent form, which is what coreutils `timeout` ends up using.
    timer_fired = 0;
    timer_t tid;
    if (timer_create(CLOCK_REALTIME, NULL, &tid) != 0) {
        check(0, "timer_create(CLOCK_REALTIME, NULL)");
    } else {
        check(1, "timer_create(CLOCK_REALTIME, NULL)");
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = 1;
        check(timer_settime(tid, 0, &its, NULL) == 0, "timer_settime(1s)");
        // Sleep well past the deadline. Before the fix this waited the full
        // duration with timer_fired still 0.
        for (int i = 0; i < 40 && !timer_fired; i++)
            usleep(100 * 1000);
        check(timer_fired == 1, "SIGEV_SIGNAL timer actually fires");
        timer_delete(tid);
    }

    // The explicit SIGEV_SIGNAL form must behave the same way.
    timer_fired = 0;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGALRM;
    if (timer_create(CLOCK_REALTIME, &sev, &tid) != 0) {
        check(0, "timer_create(explicit SIGEV_SIGNAL)");
    } else {
        check(1, "timer_create(explicit SIGEV_SIGNAL)");
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = 1;
        timer_settime(tid, 0, &its, NULL);
        for (int i = 0; i < 40 && !timer_fired; i++)
            usleep(100 * 1000);
        check(timer_fired == 1, "explicit SIGEV_SIGNAL timer fires");
        timer_delete(tid);
    }

    sigaction(SIGALRM, &old, NULL);
}

// unlink() on a directory: Linux says EISDIR (the macOS host says EPERM).
// musl's remove() falls back to rmdir() only on EISDIR, so this is what
// decides whether remove() - and Java's File.delete() - can delete a directory.
static void test_unlink_directory(void) {
    const char *d = "/tmp/regress_unlink_dir";
    rmdir(d);
    if (mkdir(d, 0755) != 0) {
        check(0, "setup: mkdir for the unlink test");
        return;
    }
    errno = 0;
    int r = unlink(d);
    check(r < 0 && errno == EISDIR, "unlink(directory) -> EISDIR");
    check(remove(d) == 0, "remove(empty directory) succeeds");
    struct stat st;
    check(stat(d, &st) < 0 && errno == ENOENT, "the directory is gone after remove()");
    rmdir(d);
}

// TCP options BIND sets on every TCP query socket. iSH answered
// ENOPROTOOPT for both, and dig +tcp / nslookup -vc aborted with
// "netmgr/tcpdns.c:315: RUNTIME_CHECK(result == ISC_R_SUCCESS) failed".
static void test_tcp_query_socket_options(void) {
    section("TCP_USER_TIMEOUT / TCP_MAXSEG (dig +tcp)");
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        check(0, "setup: socket(AF_INET, SOCK_STREAM)");
        return;
    }
    unsigned ms = 2500;
    check(setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof(ms)) == 0,
          "setsockopt(TCP_USER_TIMEOUT, 2500 ms)");
    unsigned got = 0;
    socklen_t len = sizeof(got);
    // Darwin keeps whole seconds; Linux reads back 2500 exactly.
    check(getsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &got, &len) == 0 && got >= 2500 && got <= 3000,
          "getsockopt(TCP_USER_TIMEOUT) reads back 2500..3000 ms");
    ms = 0;
    check(setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof(ms)) == 0,
          "setsockopt(TCP_USER_TIMEOUT, 0) restores the default");
    int mss = 1200;
    check(setsockopt(s, IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof(mss)) == 0, "setsockopt(TCP_MAXSEG, 1200)");
    close(s);
}

// codex's sandbox helper opens its state folder, reads /proc/self/fdinfo/<fd>
// for the mount ID and looks that ID up in /proc/self/mountinfo; then bwrap
// sets PR_SET_NO_NEW_PRIVS and reads /proc/sys/kernel/overflowuid. iSH had
// none of the four, so `codex sandbox` stopped at "error building bubblewrap
// command: No such file or directory" instead of reaching the namespace check.
static int read_small(const char *path, char *buf, size_t size) {
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0)
        return -1;
    ssize_t n = read(f, buf, size - 1);
    close(f);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return 0;
}

static void test_fdinfo_mountinfo(const char *file) {
    section("/proc/self/fdinfo, /proc/self/mountinfo (codex sandbox)");
    int f = open(file, O_RDONLY | O_CLOEXEC);
    if (f < 0) {
        check(0, "setup: open the file");
        return;
    }
    lseek(f, 5, SEEK_SET);
    char path[64], info[512];
    snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", f);
    check(read_small(path, info, sizeof(info)) == 0, "/proc/self/fdinfo/<fd> opens");
    long long pos = -1;
    unsigned flags = 0;
    int mnt_id = -1;
    unsigned long long ino = 0;
    char *p;
    if ((p = strstr(info, "pos:")) != NULL) sscanf(p, "pos: %lld", &pos);
    if ((p = strstr(info, "flags:")) != NULL) sscanf(p, "flags: %o", &flags);
    if ((p = strstr(info, "mnt_id:")) != NULL) sscanf(p, "mnt_id: %d", &mnt_id);
    if ((p = strstr(info, "ino:")) != NULL) sscanf(p, "ino: %llu", &ino);
    struct stat st;
    fstat(f, &st);
    check(pos == 5, "fdinfo pos is the offset lseek set");
    check((flags & O_CLOEXEC) && (flags & O_ACCMODE) == O_RDONLY, "fdinfo flags: O_RDONLY with O_CLOEXEC");
    check(ino == (unsigned long long) st.st_ino, "fdinfo ino matches fstat");

    DIR *d = opendir("/proc/self/fdinfo");
    int listed = 0;
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (atoi(e->d_name) == f && e->d_name[0] != '.')
                listed = 1;
        closedir(d);
    }
    check(listed, "/proc/self/fdinfo lists the fd");
    close(f);

    static char mounts[65536];
    check(read_small("/proc/self/mountinfo", mounts, sizeof(mounts)) == 0, "/proc/self/mountinfo opens");
    int found = 0, dev_ok = 0;
    for (char *line = strtok(mounts, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        int id, parent;
        unsigned maj, min;
        if (sscanf(line, "%d %d %u:%u", &id, &parent, &maj, &min) != 4 || id != mnt_id)
            continue;
        found = 1;
        dev_ok = makedev(maj, min) == st.st_dev && strstr(line, " - ") != NULL;
    }
    check(found, "the fdinfo mnt_id is a mountinfo line");
    check(dev_ok, "that line's major:minor is the file's st_dev");

    char buf[32] = "";
    check(read_small("/proc/sys/kernel/overflowuid", buf, sizeof(buf)) == 0 && atoi(buf) == 65534,
          "/proc/sys/kernel/overflowuid reads 65534");

    // In a child: no_new_privs cannot be cleared, and it would stay on for
    // the rest of the test run.
    pid_t pid = fork();
    if (pid == 0) {
        int ok = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0
              && prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0) < 0 && errno == EINVAL
              && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0
              && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1;
        pid_t grandchild = fork();
        if (grandchild == 0)
            _exit(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1 ? 0 : 1);
        int gst = 1;
        waitpid(grandchild, &gst, 0);
        _exit(ok ? (WIFEXITED(gst) && WEXITSTATUS(gst) == 0 ? 0 : 2) : 1);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) != 1, "PR_SET/GET_NO_NEW_PRIVS (1 only, then reads 1)");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "no_new_privs is inherited by fork");
}

// Bun (claude) writes stdout with pwritev2(fd, iov, n, -1, RWF_NOWAIT):
// offset -1 means "at the current position" and works on a pipe. On a 64-bit
// guest iSH took the offset register as 32 bits, saw 0xffffffff, and
// answered ESPIPE: `claude -p ... | cat` printed nothing. The same cut made
// preadv/pwritev past 4 GiB land at the wrong place.
// Raw calls the way Bun makes them: on a 64-bit kernel the offset is one
// register and the "high" one is ignored (pass 0). musl's wrappers split the
// offset into two halves, which happened to add up again under the bug.
static long raw_pwritev2(int fd, const struct iovec *v, int n, long off, int flags) {
    return syscall(SYS_pwritev2, fd, v, n, off, 0L, flags);
}
static long raw_preadv2(int fd, const struct iovec *v, int n, long off, int flags) {
    return syscall(SYS_preadv2, fd, v, n, off, 0L, flags);
}

static void test_rw_v2_offsets(void) {
    section("preadv2/pwritev2 at offset -1, preadv/pwritev past 4 GiB");
    int p[2];
    if (pipe(p) < 0) {
        check(0, "setup: pipe");
        return;
    }
    char out[] = "pong\n";
    struct iovec wv = {out, 5};
    check(raw_pwritev2(p[1], &wv, 1, -1, 0) == 5, "pwritev2(pipe, offset -1) writes");
    check(raw_pwritev2(p[1], &wv, 1, -1, RWF_NOWAIT) == 5, "pwritev2(pipe, offset -1, RWF_NOWAIT) writes");
    char in[16] = "";
    struct iovec rv = {in, 10};
    check(raw_preadv2(p[0], &rv, 1, -1, 0) == 10 && memcmp(in, "pong\npong\n", 10) == 0,
          "preadv2(pipe, offset -1) reads both");
    errno = 0;
    check(syscall(SYS_pwritev, p[1], &wv, 1, 0L, 0L) < 0 && errno == ESPIPE,
          "pwritev(pipe, offset 0) is still ESPIPE");
    close(p[0]);
    close(p[1]);

    const char *f = "/tmp/regress_bigoff";
    int fd = open(f, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        check(0, "setup: create the sparse file");
        return;
    }
    long big = 5L << 30; // 5 GiB: above what 32 bits hold
    struct iovec bw = {"far", 3};
    check(syscall(SYS_pwritev, fd, &bw, 1, big, 0L) == 3, "pwritev at 5 GiB");
    struct stat st;
    fstat(fd, &st);
    check(st.st_size == big + 3, "the file ends right after 5 GiB + 3");
    char got[4] = "";
    struct iovec br = {got, 3};
    check(syscall(SYS_preadv, fd, &br, 1, big, 0L) == 3 && memcmp(got, "far", 3) == 0,
          "preadv at 5 GiB reads it back");
    close(fd);
    unlink(f);
}

// codex runs each command through a child that sets PR_SET_PDEATHSIG
// (SIGTERM) first; iSH answered EINVAL and codex gave up on every command
// ("Failed to create unified exec process: Invalid argument").
static int pdeath_pipe = -1;
static void on_pdeath(int sig) { (void) sig; write(pdeath_pipe, "d", 1); }

static void test_pdeathsig(void) {
    section("PR_SET_PDEATHSIG (codex's command runner)");
    int p[2];
    if (pipe(p) < 0) {
        check(0, "setup: pipe");
        return;
    }
    pid_t middle = fork();
    if (middle == 0) {
        close(p[0]);
        pid_t worker = fork();
        if (worker == 0) {
            pdeath_pipe = p[1];
            signal(SIGUSR1, on_pdeath);
            int got = -1;
            if (prctl(PR_SET_PDEATHSIG, SIGUSR1) != 0 ||
                    prctl(PR_GET_PDEATHSIG, &got) != 0 || got != SIGUSR1)
                write(p[1], "E", 1);
            pid_t grandchild = fork();
            if (grandchild == 0) {
                int inherited = -1;
                prctl(PR_GET_PDEATHSIG, &inherited);
                _exit(inherited == 0 ? 0 : 1);
            }
            int gst = -1;
            waitpid(grandchild, &gst, 0);
            write(p[1], WIFEXITED(gst) && WEXITSTATUS(gst) == 0 ? "c" : "C", 1);
            // wait for the parent to die; the signal handler writes "d"
            for (int i = 0; i < 300; i++)
                usleep(10000);
            _exit(0);
        }
        usleep(200000); // let the worker set it up
        _exit(0);       // this is the parent dying
    }
    close(p[1]);
    waitpid(middle, NULL, 0);
    char buf[8] = "";
    int n = 0;
    for (int i = 0; i < 300 && n < 2; i++) {
        struct timeval tv = {0, 10000};
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(p[0], &rf);
        if (select(p[0] + 1, &rf, NULL, NULL, &tv) > 0) {
            ssize_t r = read(p[0], buf + n, sizeof(buf) - 1 - n);
            if (r <= 0)
                break;
            n += r;
        }
    }
    close(p[0]);
    check(strchr(buf, 'E') == NULL && n > 0, "PR_SET_PDEATHSIG then PR_GET_PDEATHSIG reads it back");
    check(strchr(buf, 'c') != NULL, "a child of it does not inherit the setting");
    check(strchr(buf, 'd') != NULL, "the signal arrives when the parent exits");
}

// SQLite (WAL) locks the bytes 120..127 of its -shm file one by one with
// F_SETLK. A 64-bit guest's struct flock was read with 32-bit offsets, so a
// lock of byte N covered bytes 0..N-1 and they all overlapped: codex's
// databases failed with "locking protocol" / "database is locked".
static void test_flock_layout(void) {
    section("fcntl F_SETLK/F_GETLK struct flock layout (SQLite WAL)");
    char path[] = "/tmp/regress_flock_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        check(0, "setup: mkstemp");
        return;
    }
    ftruncate(fd, 4096);
    struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 120, .l_len = 1};
    check(fcntl(fd, F_SETLK, &fl) == 0, "lock byte 120");
    int p[2], q[2];
    pipe(p);
    pipe(q);
    pid_t c = fork();
    if (c == 0) {
        int f = open(path, O_RDWR);
        char res[5] = "....";
        struct flock a = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 121, .l_len = 1};
        res[0] = fcntl(f, F_SETLK, &a) == 0 ? 'y' : 'n';
        struct flock b = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 120, .l_len = 1};
        res[1] = fcntl(f, F_SETLK, &b) == -1 && (errno == EAGAIN || errno == EACCES) ? 'y' : 'n';
        struct flock g = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 100, .l_len = 50};
        fcntl(f, F_GETLK, &g);
        res[2] = g.l_type == F_WRLCK && g.l_start == 120 && g.l_len == 1 && g.l_pid == getppid() ? 'y' : 'n';
        write(q[1], "r", 1); // parent unlocks after this
        struct flock w = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 120, .l_len = 1};
        res[3] = fcntl(f, F_SETLKW, &w) == 0 ? 'y' : 'n';
        write(p[1], res, 4);
        _exit(0);
    }
    char r;
    read(q[0], &r, 1);
    usleep(100000);
    struct flock un = {.l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 120, .l_len = 1};
    fcntl(fd, F_SETLK, &un);
    char res[5] = "";
    read(p[0], res, 4);
    waitpid(c, NULL, 0);
    check(res[0] == 'y', "another process locks byte 121 beside it");
    check(res[1] == 'y', "another process cannot lock byte 120");
    check(res[2] == 'y', "F_GETLK reports start 120, len 1 and the owner's pid");
    check(res[3] == 'y', "F_SETLKW waits for the unlock, then gets it");
    close(fd);
    unlink(path);
}

// kill(-pgid) for a process group that is gone: iSH released pids_lock twice
// on the way out. Linux and macOS got away with it; on Windows the lock was
// left held by nobody and the next fork, exit or kill hung the whole guest
// (codex kills its finished code-mode host's group).
static void test_kill_gone_group(void) {
    section("kill() of a process group that is gone");
    pid_t c = fork();
    if (c == 0) {
        setpgid(0, 0);
        _exit(0);
    }
    waitpid(c, NULL, 0);
    int all_esrch = 1;
    for (int i = 0; i < 3; i++) {
        errno = 0;
        if (kill(-c, SIGTERM) != -1 || errno != ESRCH)
            all_esrch = 0;
    }
    check(all_esrch, "kill(-pgid) of a group that exited fails with ESRCH");
    pid_t d = fork();
    if (d == 0)
        _exit(7);
    int st = -1;
    check(d > 0 && waitpid(d, &st, 0) == d && WIFEXITED(st) && WEXITSTATUS(st) == 7,
          "fork and wait still work after it");
}

// glibc's ld.so stats every library it opens with fstatat(fd, "", buf,
// AT_EMPTY_PATH); ish said ENOENT, so no glibc program could start.
static void test_fstatat_empty_path(const char *file) {
    section("fstatat(fd, \"\", AT_EMPTY_PATH)");
#ifdef SYS_newfstatat
    long nr = SYS_newfstatat;
#else
    long nr = SYS_fstatat64;
#endif
    int fd = open(file, O_RDONLY);
    struct stat by_fd;
    unsigned char raw[256];
    memset(raw, 0, sizeof(raw));
    long r = syscall(nr, fd, "", raw, AT_EMPTY_PATH);
    check(fd >= 0 && r == 0, "a raw fstatat of an open file with an empty path succeeds");
#if defined(__aarch64__) || defined(__x86_64__)
    // There the kernel's struct stat is libc's.
    struct stat st;
    memcpy(&st, raw, sizeof(st));
    check(fstat(fd, &by_fd) == 0 && st.st_ino == by_fd.st_ino && st.st_size == by_fd.st_size,
          "and it describes the same file as fstat");
#endif
    errno = 0;
    r = syscall(nr, fd, "", raw, 0);
    check(r == -1 && errno == ENOENT, "without AT_EMPTY_PATH an empty path is still ENOENT");
    close(fd);
}

// Linux keeps f_bsize == f_frsize and programs size a disk as f_blocks *
// f_bsize; macOS' 1 MiB f_bsize made a 465 GB disk read as 128 TB.
static void test_statfs_block_size(const char *file) {
    section("statfs block size");
    struct statfs s;
    check(statfs(file, &s) == 0 && s.f_bsize == s.f_frsize && s.f_bsize > 0 && s.f_bsize <= 65536,
          "f_bsize is the same as f_frsize, so f_blocks * f_bsize is the size");
}

// MADV_DONTNEED of private anonymous memory: the range reads as zero, the
// rest keeps its bytes, a forked child's DONTNEED leaves the parent's copy
// alone. ish now gives the host pages back instead of a memset, which works
// on whole host pages (16KB on macOS) and memsets the ends.
// [T-ish-maps-holes] A gap in a mapping ends its line in /proc/self/maps:
// the line used to run on across unmapped pages to the next mapping.
static void test_maps_hole(void) {
    long pg = sysconf(_SC_PAGESIZE);
    // two mappings with a whole page table block (512 pages) never used
    // between them: that is what the walk used to skip over
    char *m = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(m != MAP_FAILED, "mmap a page for the maps test");
    if (m == MAP_FAILED)
        return;
    unsigned long block = 512 * (unsigned long) pg;
    // below it (mmap hands out addresses top down, so what is above may be
    // taken), on the last page of a block: the walk went on into the next
    // block, and past it when there was none
    char *want = (char *) (((unsigned long) m & ~(block - 1)) - block - pg);
    char *n = mmap(want, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    check(n == want, "mmap a page a block below it");
    if (n != want) {
        munmap(m, pg);
        return;
    }
    // read with no allocation: a stdio buffer could be mapped into the hole
    static char buf[1 << 16];
    int fd = open("/proc/self/maps", O_RDONLY);
    check(fd >= 0, "/proc/self/maps opens");
    if (fd >= 0) {
        size_t len = 0;
        ssize_t got;
        while (len < sizeof(buf) - 1 && (got = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
            len += (size_t) got;
        close(fd);
        buf[len] = '\0';
        int covers_hole = 0, first_ends = 0;
        unsigned long hole = (unsigned long) want + pg, low_end = (unsigned long) want + pg;
        for (char *line = buf; line != NULL && *line != '\0';) {
            unsigned long a, b;
            if (sscanf(line, "%lx-%lx", &a, &b) == 2) {
                if (a <= hole && hole < b)
                    covers_hole = 1;
                if (a == (unsigned long) want && b == low_end)
                    first_ends = 1;
            }
            line = strchr(line, '\n');
            if (line != NULL)
                line++;
        }
        check(!covers_hole, "no maps line covers the unmapped gap");
        check(first_ends, "the lower mapping's line ends after its page");
    }
    munmap(m, pg);
    munmap(n, pg);
}

static void test_madvise_dontneed(void) {
    section("madvise(MADV_DONTNEED) of private anonymous memory");
    size_t pg = 4096, n = 64 * pg;
    unsigned char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        check(0, "mmap");
        return;
    }
    for (size_t i = 0; i < n; i++)
        m[i] = (unsigned char) (i * 7 + 1) | 1;
    // 1 page in, 21 pages long: partial host pages at both ends on 16KB hosts
    size_t a = 1 * pg, b = 22 * pg;
    check(madvise(m + a, b - a, MADV_DONTNEED) == 0, "madvise succeeds");
    int zero = 1, kept = 1;
    for (size_t i = 0; i < n; i++) {
        if (i >= a && i < b) {
            if (m[i] != 0) zero = 0;
        } else if (m[i] != ((unsigned char) (i * 7 + 1) | 1)) {
            kept = 0;
        }
    }
    check(zero, "the range reads as zero");
    check(kept, "the pages around it keep their bytes");
    m[a] = 5;
    m[b - 1] = 6;
    check(m[a] == 5 && m[b - 1] == 6, "and can be written again");

    // a forked child's DONTNEED must not reach the parent's pages
    for (size_t i = 0; i < n; i++)
        m[i] = 0x5a;
    pid_t c = fork();
    if (c == 0) {
        madvise(m, n, MADV_DONTNEED);
        _exit(m[0] == 0 && m[n - 1] == 0 ? 0 : 1);
    }
    int st = -1;
    waitpid(c, &st, 0);
    int intact = 1;
    for (size_t i = 0; i < n; i++)
        if (m[i] != 0x5a) intact = 0;
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a forked child sees its own range zeroed");
    check(intact, "while the parent's copy is untouched");

    // read-only pages are zeroed too
    for (size_t i = 0; i < n; i++)
        m[i] = 0x33;
    mprotect(m, n, PROT_READ);
    madvise(m, n, MADV_DONTNEED);
    int ro_zero = 1;
    for (size_t i = 0; i < n; i++)
        if (m[i] != 0) ro_zero = 0;
    check(ro_zero, "read-only pages read as zero after it");
    munmap(m, n);
}

// T3 Code's server reads /proc/sys/kernel/random/boot_id at startup.
static void test_proc_random_uuid(void) {
    section("/proc/sys/kernel/random/{boot_id,uuid}");
    char a[64] = "", b[64] = "", c[64] = "", d[64] = "";
    FILE *f;
    if ((f = fopen("/proc/sys/kernel/random/boot_id", "r"))) { fgets(a, sizeof(a), f); fclose(f); }
    if ((f = fopen("/proc/sys/kernel/random/boot_id", "r"))) { fgets(b, sizeof(b), f); fclose(f); }
    if ((f = fopen("/proc/sys/kernel/random/uuid", "r"))) { fgets(c, sizeof(c), f); fclose(f); }
    if ((f = fopen("/proc/sys/kernel/random/uuid", "r"))) { fgets(d, sizeof(d), f); fclose(f); }
    check(strlen(a) == 37 && a[8] == '-' && a[14] == '4' && a[36] == '\n', "boot_id is a v4 UUID line");
    check(strcmp(a, b) == 0, "boot_id stays the same");
    check(strlen(c) == 37 && strcmp(c, d) != 0, "uuid is new on every read");
}

// A nonblocking AF_UNIX connect: done when it returns, and every byte the
// client sends reaches the server. Windows' said EINPROGRESS and then the
// server's accept() ate the first 8 bytes; and accept() waited for the
// client's pairing token holding the lock the client needs to send it.
static void test_unix_nonblock_connect(void) {
    section("nonblocking AF_UNIX connect and accept");
    const char *path = "/tmp/regress_unix.sock";
    unlink(path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, path);
    check(s >= 0 && bind(s, (void *) &a, sizeof(a)) == 0 && listen(s, 8) == 0, "bind and listen");
    char msg[148];
    for (unsigned i = 0; i < sizeof(msg); i++)
        msg[i] = (char) ('A' + i % 26);
    int all_ok = 1, connected = 1, inherited = 0;
    // On macOS about 1 in 200 got the pairing token ahead of the data.
    for (int round = 0; round < 400; round++) {
        pid_t c = fork();
        if (c == 0) {
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
            if (connect(fd, (void *) &a, sizeof(a)) != 0)
                _exit(2);
            fd_set w;
            FD_ZERO(&w);
            FD_SET(fd, &w);
            select(fd + 1, NULL, &w, NULL, NULL);
            _exit(send(fd, msg, sizeof(msg), MSG_NOSIGNAL) == (ssize_t) sizeof(msg) ? 0 : 3);
        }
        fd_set r;
        FD_ZERO(&r);
        FD_SET(s, &r);
        struct timeval tv = {5, 0};
        select(s + 1, &r, NULL, NULL, &tv);
        int fd = round % 2 ? accept(s, NULL, NULL) : accept4(s, NULL, NULL, SOCK_NONBLOCK);
        if (round % 2 && fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK))
            inherited = 1;
        char buf[512];
        size_t got = 0;
        for (int k = 0; fd >= 0 && k < 50 && got < sizeof(msg); k++) {
            FD_ZERO(&r);
            FD_SET(fd, &r);
            struct timeval t2 = {0, 100000};
            select(fd + 1, &r, NULL, NULL, &t2);
            ssize_t n = recv(fd, buf + got, sizeof(buf) - got, 0);
            if (n > 0)
                got += (size_t) n;
            else if (n == 0)
                break;
        }
        int st = -1;
        waitpid(c, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) == 2)
            connected = 0;
        if (got != sizeof(msg) || memcmp(buf, msg, sizeof(msg)) != 0)
            all_ok = 0;
        if (fd >= 0)
            close(fd);
    }
    check(connected, "connect() on a nonblocking unix socket succeeds at once");
    check(all_ok, "the server gets every byte and nothing else, 400 rounds");
    check(!inherited, "accept() does not hand on the listener's O_NONBLOCK");
    close(s);
    unlink(path);
}

// select() as glibc 2.36 calls it: the sixth pselect6 argument is NULL, not a
// pointer to a struct holding a NULL mask. ish read it and failed with EFAULT
// (apt: "Method ... did not start correctly").
static void test_pselect_null_sigmask(void) {
    printf("\n=== pselect6: NULL sigmask argument, whole-long fd sets ===\n");
    int p[2];
    if (pipe(p) != 0) { check(0, "pipe"); return; }
    write(p[1], "x", 1);
    unsigned long set[2] = {1UL << p[0], ~0UL};
    struct timespec ts = {1, 0};
    long n = syscall(SYS_pselect6, p[0] + 1, set, NULL, NULL, &ts, NULL);
    check(n == 1 && (set[0] & (1UL << p[0])), "a NULL sixth argument waits as if there were no mask");
    // bits above nfds in the last long come back clear; the next long is not touched
    set[0] = (1UL << p[0]) | (1UL << 60);
    n = syscall(SYS_pselect6, p[0] + 1, set, NULL, NULL, &ts, NULL);
    check(n == 1 && set[0] == (1UL << p[0]) && set[1] == ~0UL, "the set is written back in whole longs");
    errno = 0;
    n = syscall(SYS_pselect6, -1, NULL, NULL, NULL, &ts, NULL);
    check(n == -1 && errno == EINVAL, "a negative nfds is EINVAL");
    close(p[0]); close(p[1]);
}

// mremap of private anonymous memory with something mapped right behind it:
// it has to move. ish returned ENOMEM (apt: "Dynamic MMap ran out of room").
static void test_mremap_move_anon(void) {
    printf("\n=== mremap: anonymous mappings move ===\n");
    size_t pg = 4096, n = 64;
    char *a = mmap(NULL, 4 * n * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(a != MAP_FAILED, "mmap");
    if (a == MAP_FAILED) return;
    for (size_t i = 0; i < n; i += 2) memset(a + i * pg, (int) (i + 1), pg);
    // a child shares the pages copy-on-write while they move
    int p[2]; pipe(p);
    pid_t pid = fork();
    if (pid == 0) {
        char c; close(p[1]); read(p[0], &c, 1);
        _exit(a[2 * pg] == 3 && a[pg] == 0 ? 0 : 1);
    }
    check(mremap(a, n * pg, 2 * n * pg, 0) == MAP_FAILED && errno == ENOMEM, "without MAYMOVE there is no room");
    char *b = mremap(a, n * pg, 2 * n * pg, MREMAP_MAYMOVE);
    check(b != MAP_FAILED && b != a, "with MAYMOVE it moves");
    if (b != MAP_FAILED) {
        int ok = 1;
        for (size_t i = 0; i < 2 * n; i++) {
            char want = i < n && i % 2 == 0 ? (char) (i + 1) : 0;
            if (b[i * pg] != want || b[i * pg + pg - 1] != want) ok = 0;
        }
        check(ok, "the contents came along, the rest is zero");
        b[2 * pg] = 99; b[2 * n * pg - 1] = 7;
        unsigned char v;
        check(mincore(a, pg, &v) == -1 && errno == ENOMEM, "the old place is unmapped");
        // read-only stays read-only: a write() into it fails, a read is fine
        mprotect(b, 2 * n * pg, PROT_READ);
        char *f = a + n * pg;   // still mapped by the first mmap: FIXED replaces it
        char *c = mremap(b, 2 * n * pg, n * pg, MREMAP_MAYMOVE | MREMAP_FIXED, f);
        check(c == f && c[2 * pg] == 99 && c[4 * pg] == 5, "MREMAP_FIXED puts it where asked");
        int z = open("/proc/version", O_RDONLY);   // (a realfs root has no /dev/zero)
        check(c == f && read(z, c, 1) == -1 && errno == EFAULT, "a read-only mapping is still read-only");
        close(z);
        check(mremap(f, n * pg, n * pg, MREMAP_MAYMOVE | MREMAP_FIXED, f + pg) == MAP_FAILED && errno == EINVAL,
              "overlapping places are EINVAL");
        munmap(f, 3 * n * pg);
    }
    int st = -1;
    close(p[0]); write(p[1], "x", 1); close(p[1]); waitpid(pid, &st, 0);
    check(st == 0, "a forked child keeps its own view");
}

// AT_EMPTY_PATH: the call is about the fd itself. fchownat() did not know it
// (systemd-sysusers: "Failed to copy permissions"), and statx() on AT_FDCWD
// took down the whole emulator.
static void test_empty_path(const char *file) {
    printf("\n=== AT_EMPTY_PATH ===\n");
    int fd = open(file, O_RDONLY);
    struct stat st, st2;
    check(fd >= 0 && fchownat(fd, "", 0, 42, AT_EMPTY_PATH) == 0, "fchownat on the fd");
    // on a realfs root owners are the host's and changing them does nothing
    if (chown(file, 0, 41) == 0 && stat(file, &st) == 0 && st.st_gid == 41) {
        fchownat(fd, "", 0, 42, AT_EMPTY_PATH);
        check(fstat(fd, &st) == 0 && st.st_gid == 42, "... changes its group");
        fchownat(fd, "", 0, 0, AT_EMPTY_PATH);
        errno = 0;
        check(fchownat(fd, "", 0, 0, 0) == -1 && errno == ENOENT, "an empty path without the flag is ENOENT");
    }
    struct timespec ts[2] = {{1000, 0}, {2000, 0}};
    check(syscall(SYS_utimensat, fd, "", ts, AT_EMPTY_PATH) == 0 && fstat(fd, &st) == 0 && st.st_mtime == 2000,
          "utimensat on the fd");
    check(syscall(439, fd, "", R_OK, AT_EMPTY_PATH) == 0, "faccessat2 on the fd");
    char stx[256];
    check(syscall(SYS_statx, AT_FDCWD, "", AT_EMPTY_PATH, 0x7ff, stx) == 0, "statx on the current directory");
    check(syscall(SYS_newfstatat, AT_FDCWD, "", &st, AT_EMPTY_PATH) == 0 && S_ISDIR(st.st_mode),
          "newfstatat on the current directory");
    close(fd);
    // a link to where a symlink points, or to the symlink itself
    unlink("/tmp/regress_sl"); unlink("/tmp/regress_l1"); unlink("/tmp/regress_l2");
    symlink(file, "/tmp/regress_sl");
    check(linkat(AT_FDCWD, "/tmp/regress_sl", AT_FDCWD, "/tmp/regress_l1", AT_SYMLINK_FOLLOW) == 0 &&
          lstat("/tmp/regress_l1", &st) == 0 && stat(file, &st2) == 0 && st.st_ino == st2.st_ino,
          "linkat with AT_SYMLINK_FOLLOW links the target");
    check(linkat(AT_FDCWD, "/tmp/regress_sl", AT_FDCWD, "/tmp/regress_l2", 0) == 0 &&
          lstat("/tmp/regress_l2", &st) == 0 && S_ISLNK(st.st_mode), "without it, the symlink");
    // O_PATH | O_NOFOLLOW opens the symlink itself (systemd, bubblewrap)
    fd = open("/tmp/regress_sl", O_PATH | O_NOFOLLOW);
    check(fd >= 0 && fstat(fd, &st) == 0 && S_ISLNK(st.st_mode), "O_PATH | O_NOFOLLOW opens a symlink");
    char target[128] = "";
    check(fd >= 0 && readlinkat(fd, "", target, sizeof(target)) == (ssize_t) strlen(file) && strcmp(target, file) == 0,
          "readlinkat on it gives its target");
    close(fd);
    check(open("/tmp/regress_sl", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP, "without O_PATH it is ELOOP");
    unlink("/tmp/regress_sl"); unlink("/tmp/regress_l1"); unlink("/tmp/regress_l2");
    mkfifo("/tmp/regress_ff", 0600);
    fd = open("/tmp/regress_ff", O_PATH);
    check(fd >= 0 && fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode), "O_PATH on a fifo does not wait");
    close(fd);
    unlink("/tmp/regress_ff");
}

// smaps: psutil and smem read it, and redis-server does not start without:
// What programs read of /proc about limits: container detection, daemons that
// protect themselves, watchers, databases.
static int proc_line(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    buf[n < 0 ? 0 : n] = '\0';
    return n < 0 ? -1 : 0;
}
static void test_opendir_fifo(void) {
    printf("\n=== O_DIRECTORY on a fifo ===\n");
    const char *fifo = "/tmp/regress_fifo";
    unlink(fifo);
    int status = -1;
    if (mkfifo(fifo, 0600) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            alarm(5);   // it waited for a writer
            _exit(open(fifo, O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR ? 0 : 1);
        }
        waitpid(pid, &status, 0);
    }
    check(status == 0, "is ENOTDIR at once");
    unlink(fifo);
}

static void test_listen_again(void) {
    printf("\n=== listen() on a listening socket ===\n");
    int ok = 1;
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    // A socket listened on twice stayed in a list of ish's after its close.
    // What then had its memory, another socket, was written to by the next
    // listen(), and its close crashed all of ish.
    for (int round = 0; round < 50; round++) {
        int a = socket(AF_INET, SOCK_STREAM, 0);
        ok &= bind(a, (struct sockaddr *) &any, sizeof(any)) == 0 && listen(a, 5) == 0 && listen(a, 10) == 0;
        close(a);
        int idle[8];
        for (int i = 0; i < 8; i++)
            idle[i] = socket(AF_INET, SOCK_STREAM, 0);
        int b = socket(AF_INET, SOCK_STREAM, 0);
        ok &= bind(b, (struct sockaddr *) &any, sizeof(any)) == 0 && listen(b, 5) == 0;
        for (int i = 0; i < 8; i++)
            close(idle[i]);
        close(b);
    }
    check(ok, "is allowed, and the sockets close");
}

static void test_drop_root(void) {
    printf("\n=== giving up root ===\n");
    check(prctl(PR_CAPBSET_READ, 7, 0, 0, 0) == 1, "root has CAP_SETUID in its bounding set");
    errno = 0;
    check(prctl(PR_CAPBSET_READ, 63, 0, 0, 0) == -1 && errno == EINVAL, "there is no capability 63");
    errno = 0;
    check(socket(16 /* AF_NETLINK */, SOCK_RAW, 9 /* NETLINK_AUDIT */) == -1 && errno == EPROTONOSUPPORT,
          "no auditing, as PAM understands it");
    int status = -1;
    pid_t pid = fork();
    if (pid == 0) {
        // as setpriv and su do: the user first, then the group
        if (prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0 || setresuid(65534, 65534, 65534) != 0)
            _exit(1);
        if (setresgid(65534, 65534, 65534) != 0)
            _exit(2);
        struct { unsigned version; int pid; } hdr = {0x20080522, 0};
        unsigned none[6] = {0};
        if (syscall(SYS_capset, &hdr, none) != 0)
            _exit(3);
        _exit(setresuid(0, 0, 0) == -1 && errno == EPERM ? 0 : 4);
    }
    waitpid(pid, &status, 0);
    check(status == 0, "PR_SET_KEEPCAPS lets the group follow the user, until capset");
    pid = fork();
    if (pid == 0)
        _exit(setresuid(65534, 65534, 65534) == 0 && setresgid(65534, 65534, 65534) == -1 && errno == EPERM ? 0 : 1);
    waitpid(pid, &status, 0);
    check(status == 0, "without it the group cannot be changed any more");
}

static void test_sys_cpu(void) {
    printf("\n=== /sys/devices/system/cpu ===\n");
    int first = -1, last = -1;
    FILE *f = fopen("/sys/devices/system/cpu/possible", "r");
    check(f && fscanf(f, "%d-%d", &first, &last) >= 1 && first == 0, "possible starts at 0");
    if (f)
        fclose(f);
    if (last < 0)
        last = first;
    check(last + 1 == sysconf(_SC_NPROCESSORS_ONLN), "... and has as many CPUs as sysconf");
    char path[100];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_id", last);
    int id = -1;
    f = fopen(path, "r");
    check(f && fscanf(f, "%d", &id) == 1 && id == last, "the last CPU's core_id");
    if (f)
        fclose(f);
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", last + 1);
    check(access(path, F_OK) == -1 && errno == ENOENT, "none after it");
    int dirs = 0;
    struct dirent *e;
    DIR *d = opendir("/sys/devices/system/cpu");
    while (d && (e = readdir(d)) != NULL)
        dirs += strncmp(e->d_name, "cpu", 3) == 0 && e->d_name[3] >= '0' && e->d_name[3] <= '9';
    if (d)
        closedir(d);
    check(dirs == last + 1, "one directory for each");
    char cwd[200] = "";
    check(chdir("/sys/devices/system/cpu/cpu0/topology") == 0 && getcwd(cwd, sizeof(cwd)) &&
          strcmp(cwd, "/sys/devices/system/cpu/cpu0/topology") == 0, "getcwd in there");
    chdir("/");
}

static void test_poll_proc(void) {
    printf("\n=== poll on a /proc file ===\n");
    // busybox's read builtin polls first, without a timeout: read x </proc/version hung
    struct pollfd p = {.fd = open("/proc/version", O_RDONLY), .events = POLLIN};
    check(poll(&p, 1, 2000) == 1 && p.revents == POLLIN, "is readable at once");
    fd_set r;
    FD_ZERO(&r);
    FD_SET(p.fd, &r);
    struct timeval tv = {2, 0};
    check(select(p.fd + 1, &r, NULL, NULL, &tv) == 1 && FD_ISSET(p.fd, &r), "for select too");
    close(p.fd);
}

static void test_utimens(void) {
    printf("\n=== utimensat: now, omit, by descriptor ===\n");
    const char *a = "/tmp/regress_utime_a", *b = "/tmp/regress_utime_b";
    struct stat st;
    int fd = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct timespec set[2] = {{1000, 0}, {2000, 0}};
    check(futimens(fd, set) == 0 && fstat(fd, &st) == 0 && st.st_atime == 1000 && st.st_mtime == 2000, "futimens");
    struct timespec omit[2] = {{0, UTIME_OMIT}, {3000, 0}};
    check(futimens(fd, omit) == 0 && fstat(fd, &st) == 0 && st.st_atime == 1000 && st.st_mtime == 3000,
          "UTIME_OMIT leaves the access time");
    struct timespec now[2] = {{0, UTIME_NOW}, {0, UTIME_OMIT}};
    check(utimensat(AT_FDCWD, a, now, 0) == 0 && fstat(fd, &st) == 0 && labs(time(NULL) - st.st_atime) < 60 && st.st_mtime == 3000,
          "UTIME_NOW sets the present time");
    struct timespec bad[2] = {{0, 1000000000}, {0, 0}};
    errno = 0;
    check(utimensat(AT_FDCWD, a, bad, 0) == -1 && errno == EINVAL, "a second of nanoseconds is EINVAL");

    // the descriptor's file, not what has its name by now
    rename(a, b);
    int other = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
    futimens(other, set);
    struct timespec later[2] = {{5000, 0}, {6000, 0}};
    check(futimens(fd, later) == 0 && fstat(fd, &st) == 0 && st.st_mtime == 6000, "futimens on a renamed file");
    check(fstat(other, &st) == 0 && st.st_mtime == 2000, "... leaves the file with its old name");
    unlink(a);
    check(futimens(other, later) == 0 && fstat(other, &st) == 0 && st.st_mtime == 6000, "futimens on a removed file");
    unlink(b);
    close(fd);
    close(other);
}

static void test_proc_limits(void) {
    printf("\n== /proc limits and settings ==\n");
    static const char *numbers[] = {
        "vm/max_map_count", "vm/overcommit_memory", "fs/file-max", "fs/nr_open", "fs/pipe-max-size",
        "fs/inotify/max_user_watches", "fs/inotify/max_user_instances", "fs/inotify/max_queued_events",
        "net/core/somaxconn", "net/ipv4/ip_local_port_range", "kernel/pid_max", "kernel/cap_last_cap",
    };
    char path[128], buf[4096], *end;
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
        snprintf(path, sizeof(path), "/proc/sys/%s", numbers[i]);
        check(proc_line(path, buf, sizeof(buf)) == 0 && (strtoll(buf, &end, 10), end != buf), path);
    }
    struct utsname u;
    uname(&u);
    check(proc_line("/proc/sys/kernel/osrelease", buf, sizeof(buf)) == 0 &&
          strncmp(buf, u.release, strlen(u.release)) == 0 && buf[strlen(u.release)] == '\n', "osrelease is uname's");
    check(proc_line("/proc/filesystems", buf, sizeof(buf)) == 0 && strstr(buf, "nodev\tproc\n"), "/proc/filesystems");
    check(proc_line("/proc/self/cgroup", buf, sizeof(buf)) == 0 && strchr(buf, ':'), "/proc/self/cgroup");
    check(proc_line("/proc/self/mounts", buf, sizeof(buf)) == 0 && strstr(buf, " / "), "/proc/self/mounts");
    check(readlink("/proc/self/root", buf, sizeof(buf)) == 1 && buf[0] == '/', "/proc/self/root");
    // (d_ino 0 is no name for glibc: ls saw half of /proc/self)
    DIR *d = opendir("/proc/self");
    int names = 0, same = 0;
    for (struct dirent *e; d != NULL && (e = readdir(d)) != NULL; ) {
        struct stat st;
        snprintf(path, sizeof(path), "/proc/self/%s", e->d_name);
        if (e->d_name[0] == '.' || lstat(path, &st) < 0)
            continue;
        names++;
        same += e->d_ino != 0 && st.st_ino == e->d_ino;
    }
    closedir(d);
    check(names > 10 && same == names, "names in /proc have their inode number");
    int fd = open("/proc/self/oom_score_adj", O_RDWR);
    check(fd >= 0 && write(fd, "300\n", 4) == 4, "oom_score_adj can be raised");
    close(fd);
    pid_t pid = fork();
    if (pid == 0)
        _exit(proc_line("/proc/self/oom_score_adj", buf, sizeof(buf)) < 0 || strcmp(buf, "300\n") != 0);
    int status;
    waitpid(pid, &status, 0);
    check(status == 0, "a child inherits oom_score_adj");
    fd = open("/proc/self/oom_score_adj", O_WRONLY);
    check(write(fd, "2000", 4) == -1 && errno == EINVAL, "oom_score_adj out of range");
    close(fd);
}

// its forked child wants a dirty page it wrote to show as Shared_Dirty.
static long smaps_field(const char *path, unsigned long addr, const char *field) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;
    char line[512];
    long val = -1;
    bool in = addr == 0;
    while (val < 0 && fgets(line, sizeof(line), f) != NULL) {
        unsigned long from, to;
        if (addr != 0 && sscanf(line, "%lx-%lx", &from, &to) == 2)
            in = from <= addr && addr < to;
        else if (in && strncmp(line, field, strlen(field)) == 0)
            sscanf(line + strlen(field), "%ld", &val);
    }
    fclose(f);
    return val;
}

static void test_smaps(void) {
    printf("\n== /proc/self/smaps ==\n");
    char *p = mmap(NULL, 3 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *q = p + 4096;
    mprotect(q, 4096, PROT_READ | PROT_WRITE);
    *(volatile char *) q = 1;
    check(smaps_field("/proc/self/smaps", (unsigned long) q, "Private_Dirty:") == 4, "a written page is private and dirty");
    check(smaps_field("/proc/self/smaps_rollup", 0, "Rss:") > 0, "smaps_rollup sums up");
    pid_t pid = fork();
    if (pid == 0)
        _exit(smaps_field("/proc/self/smaps", (unsigned long) q, "Shared_Dirty:") > 0 ? 0 : 1);
    int st = -1;
    waitpid(pid, &st, 0);
    check(st == 0, "a forked child shares it");
    munmap(p, 3 * 4096);
}

static void *sleeping_thread(void *arg) {
    *(pid_t *) arg = syscall(SYS_gettid);
    sleep(1);
    return NULL;
}
static void test_proc_lists_processes(void) {
    printf("\n== /proc lists processes, not threads ==\n");
    volatile pid_t tid = 0;
    pthread_t t;
    pthread_create(&t, NULL, sleeping_thread, (void *) &tid);
    while (tid == 0)
        usleep(1000);
    int self = 0, thread = 0;
    DIR *dir = opendir("/proc");
    for (struct dirent *e; dir != NULL && (e = readdir(dir)) != NULL;) {
        self += atoi(e->d_name) == getpid();
        thread += atoi(e->d_name) == tid;
    }
    closedir(dir);
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", (int) tid);
    check(self == 1 && thread == 0, "the process is listed, its thread is not");
    check(access(path, R_OK) == 0, "the thread is there by number");
    pthread_join(t, NULL);
}

static void test_connect_refused_again(void) {
    printf("\n== connect() after a refused non-blocking connect ==\n");
    int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(1), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int r = connect(s, (void *) &a, sizeof(a));
    if (r < 0 && errno == EINPROGRESS) {
        struct pollfd pfd = {.fd = s, .events = POLLOUT};
        poll(&pfd, 1, 2000);
        r = connect(s, (void *) &a, sizeof(a));
    }
    check(r < 0 && errno == ECONNREFUSED, "the second connect() gives the error");
    close(s);
}

struct drain { int fd; size_t n; unsigned long sum; };
static void *drain_thread(void *arg) {
    struct drain *d = arg;
    unsigned char b[3000];
    for (ssize_t n; (n = read(d->fd, b, sizeof(b))) > 0;)
        for (ssize_t i = 0; i < n; i++)
            d->sum += (unsigned long) b[i] * (++d->n % 251 + 1);
    return NULL;
}
static void test_transfers(void) {
    printf("\n== sendfile, splice, copy_file_range ==\n");
    char name[] = "/tmp/xferXXXXXX", name2[] = "/tmp/xferXXXXXX";
    int f = mkstemp(name), g = mkstemp(name2);
    enum { SIZE = 2 << 20 };
    unsigned char *data = malloc(SIZE);
    unsigned long sum = 0;
    for (int i = 0; i < SIZE; i++) {
        data[i] = i * 7 + (i >> 9);
        sum += (unsigned long) data[i] * ((i + 1) % 251 + 1);
    }
    write(f, data, SIZE);
    lseek(f, 0, SEEK_SET);

    int s[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    fcntl(s[0], F_SETFL, O_NONBLOCK);
    struct drain d = {.fd = s[1]};
    pthread_t t;
    pthread_create(&t, NULL, drain_thread, &d);
    size_t sent = 0;
    while (sent < SIZE) {
        ssize_t n = syscall(SYS_sendfile, s[0], f, NULL, SIZE - sent);
        if (n < 0 && errno == EAGAIN) {
            struct pollfd p = {.fd = s[0], .events = POLLOUT};
            poll(&p, 1, 5000);
            continue;
        }
        if (n <= 0)
            break;
        sent += n;
    }
    close(s[0]);
    pthread_join(t, NULL);
    close(s[1]);
    check(sent == SIZE && d.n == SIZE && d.sum == sum, "sendfile to a full non-blocking socket loses nothing");

    lseek(f, 0, SEEK_SET);
    ssize_t n = syscall(SYS_copy_file_range, f, NULL, g, NULL, (size_t) 1 << 32, 0);
    check(n > 0, "copy_file_range of 4 GB is not of 0");
    int p[2];
    pipe(p);
    check(syscall(SYS_copy_file_range, p[0], NULL, g, NULL, (size_t) 1, 0) < 0 && errno == EINVAL,
            "copy_file_range from a pipe is EINVAL");
    check(fcntl(p[0], F_GETPIPE_SZ) == 65536, "F_GETPIPE_SZ");
    check(fcntl(f, F_GETPIPE_SZ) < 0 && errno == EBADF, "F_GETPIPE_SZ of a file is EBADF");
    loff_t off = 100000, out = 5;
    n = syscall(SYS_splice, f, &off, p[1], NULL, (size_t) 1 << 20, 0);
    ssize_t m = syscall(SYS_splice, p[0], NULL, g, &out, (size_t) 1 << 20, 0);
    unsigned char *back = malloc(65536);
    check(n > 0 && m == n && off == 100000 + n && out == 5 + n && pread(g, back, n, 5) == n &&
            memcmp(back, data + 100000, n) == 0, "splice file to pipe to file");
    check(syscall(SYS_splice, p[0], NULL, g, NULL, (size_t) 10, 2 /* NONBLOCK */) < 0 && errno == EAGAIN,
            "splice from an empty pipe, not waiting");
    check(syscall(SYS_splice, f, NULL, p[1], &out, (size_t) 10, 0) < 0 && errno == ESPIPE, "a pipe has no offset");
    close(p[0]);
    close(p[1]);

    off_t high = ((off_t) 4 << 30) + 4096;
    pwrite(g, "LOW!", 4, 4096);
    if (pwrite(g, "HIGH", 4, high) == 4) {
        char *a = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, g, high);
        char *b = mmap(NULL, 4096, PROT_READ, MAP_SHARED, g, high);
        check(a != MAP_FAILED && b != MAP_FAILED && memcmp(a, "HIGH", 4) == 0 && memcmp(b, "HIGH", 4) == 0,
                "mmap past 4 GB maps what is there");
    }
    check(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, g, 100) == MAP_FAILED && errno == EINVAL, "mmap offset off a page");
    char *a = mmap(NULL, 8192, PROT_READ, MAP_SHARED, g, 0);
    check(msync(a + 1, 10, MS_SYNC) < 0 && errno == EINVAL && msync(a, 10, MS_SYNC) == 0, "msync wants a page");

    chdir("/tmp");
    check(truncate(name + 5, 3) == 0 && lseek(f, 0, SEEK_END) == 3, "truncate of a relative path");
    check(chown("/tmp/not-there", -1, -1) < 0 && errno == ENOENT, "chown to nobody still needs the file");
    check(open("/tmp/not-there/", O_CREAT | O_WRONLY, 0600) < 0 && errno == EISDIR && access("/tmp/not-there", F_OK) < 0,
            "open(\"name/\", O_CREAT) makes no file");
    close(f);
    close(g);
    unlink(name);
    unlink(name2);
    free(data);
    free(back);
}

static void *dup_thread(void *arg) {
    int me = (int) (intptr_t) arg;
    for (int i = 0; i < 3000; i++) {
        int p[2];
        if (pipe(p) < 0)
            return (void *) 1;
        int a = fcntl(p[1], F_DUPFD_CLOEXEC, 0);
        int b = dup3(p[0], 200 + me, O_CLOEXEC);
        int c = dup(a);
        char in = me * 31 + i, back = 0;
        if (write(c, &in, 1) != 1 || read(b, &back, 1) != 1 || back != in)
            return (void *) 1;
        close(p[0]); close(p[1]); close(a); close(c);
    }
    return NULL;
}
static void test_dup(void) {
    printf("\n== dup ==\n");
    int f = open("/dev/null", O_RDONLY);
    check(dup3(f, f, 0) < 0 && errno == EINVAL, "dup3 onto itself");
    check(dup3(f, -1, 0) < 0 && errno == EBADF, "dup3 to -1");
    check(dup3(f, 1 << 30, 0) < 0 && errno == EBADF, "dup3 past the limit");
    check(fcntl(f, F_DUPFD, -1) < 0 && errno == EINVAL, "F_DUPFD from -1");
    int g = dup3(f, 150, O_CLOEXEC);
    check(g == 150 && fcntl(g, F_GETFD) == FD_CLOEXEC && dup3(f, 150, 0) == 150 && fcntl(150, F_GETFD) == 0,
            "dup3 sets and clears close-on-exec");
    close(150);
    close(f);
    pthread_t t[6];
    int bad = 0;
    for (intptr_t i = 0; i < 6; i++)
        pthread_create(&t[i], NULL, dup_thread, (void *) i);
    for (int i = 0; i < 6; i++) {
        void *r;
        pthread_join(t[i], &r);
        bad += r != NULL;
    }
    check(bad == 0, "threads that dup at once get numbers of their own");
}

static void test_sched(void) {
    printf("\n== affinity, nice, priorities, execveat ==\n");
    unsigned long mask[16] = {1};
    pid_t pid = fork();
    if (pid == 0) {
        int ok = syscall(SYS_sched_setaffinity, 0, sizeof(mask), mask) == 0;
        mask[0] = 0;
        ok = ok && syscall(SYS_sched_getaffinity, 0, sizeof(mask), mask) > 0 && mask[0] == 1;
        ok = ok && setpriority(PRIO_PROCESS, 0, 7) == 0;
        pid_t child = fork();
        if (child == 0)
            _exit(getpriority(PRIO_PROCESS, 0) == 7 ? 0 : 1);
        int st = -1;
        waitpid(child, &st, 0);
        _exit(ok && st == 0 ? 0 : 1);
    }
    int st = -1;
    waitpid(pid, &st, 0);
    check(st == 0, "affinity and nice are kept, and inherited");
    mask[0] = 0;
    check(syscall(SYS_sched_setaffinity, 0, sizeof(mask), mask) < 0 && errno == EINVAL, "an empty affinity");
    check(syscall(SYS_sched_get_priority_min, 1) == 1 && syscall(SYS_sched_get_priority_max, 1) == 99, "SCHED_FIFO has priorities");
    check(syscall(SYS_pidfd_open, -1, 0) < 0 && errno == EINVAL, "pidfd_open(-1)");
    int f = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    pid = fork();
    if (pid == 0) {
        char *argv[] = {"rs", "execveat-child", NULL}, *envp[] = {NULL};
        syscall(SYS_execveat, f, "", argv, envp, AT_EMPTY_PATH);
        _exit(1);
    }
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 42, "execveat of a descriptor");
    close(f);
}

static void test_proc_during_exec(const char *self) {
    printf("\n== /proc of a process that is in exec ==\n");
    pid_t pid = fork();
    if (pid == 0) {
        char left[16];
        snprintf(left, sizeof(left), "%d", 1500);
        execl(self, "rs", "exec-loop", left, NULL);
        _exit(1);
    }
    char path[3][48];
    static const char *const names[] = {"cmdline", "environ", "auxv"};
    for (int i = 0; i < 3; i++)
        snprintf(path[i], sizeof(path[i]), "/proc/%d/%s", pid, names[i]);
    int bad = 0, reads = 0, st;
    while (waitpid(pid, &st, WNOHANG) == 0)
        for (int i = 0; i < 3; i++) {
            char b[4096];
            int f = open(path[i], O_RDONLY);
            if (f < 0)
                continue;
            if (read(f, b, sizeof(b)) < 0 && errno != ESRCH && errno != EACCES && errno != EPERM)
                bad++;
            reads++;
            close(f);
        }
    printf("  (%d reads, %d errors)\n", reads, bad);
    check(bad == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "reads give what there is, not an error");
}

static void test_epoll_edge(void) {
    printf("\n== an edge reports all that is ready ==\n");
    int s[2], ep = epoll_create1(0);
    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    struct epoll_event e = {.events = EPOLLIN | EPOLLOUT | EPOLLET}, out[4];
    epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &e);
    check(epoll_wait(ep, out, 4, 1000) == 1 && out[0].events == EPOLLOUT, "writable");
    check(epoll_wait(ep, out, 4, 50) == 0, "once");
    write(s[1], "x", 1);
    check(epoll_wait(ep, out, 4, 1000) == 1 && out[0].events == (EPOLLIN | EPOLLOUT), "then readable, and still writable");
    check(epoll_wait(ep, out, 4, 50) == 0, "once again");
    close(ep);
    close(s[0]);
    close(s[1]);
}

#if defined(__aarch64__)
// No SVE in the HWCAPs: every SVE instruction is illegal. A libcrypto without
// getauxval() runs these to find out.
static sigjmp_buf sve_jmp;
static void sve_ill(int sig) { siglongjmp(sve_jmp, sig); }
static void test_sve_refused(void) {
    printf("\n== SVE instructions are illegal ==\n");
    if (getauxval(AT_HWCAP) & (1ul << 22)) {
        printf("  SKIP  this CPU has SVE\n");
        return;
    }
    static const uint32_t insns[] = {0x04a03000 /* eor z */, 0x04e03400 /* xar z */, 0x0420e3e0 /* cntb */};
    struct sigaction act = {.sa_handler = sve_ill}, old;
    sigaction(SIGILL, &act, &old);
    uint32_t *code = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 3; i++) {
        uint32_t *f = code + i * 1024;
        f[0] = insns[i];
        f[1] = 0xd65f03c0;
        __builtin___clear_cache((char *) f, (char *) (f + 2));
        int sig = sigsetjmp(sve_jmp, 1);
        if (sig == 0)
            ((void (*)(void)) f)();
        char what[32];
        snprintf(what, sizeof(what), "%08x", insns[i]);
        check(sig == SIGILL, what);
    }
    munmap(code, 3 * 4096);
    sigaction(SIGILL, &old, NULL);
}
#endif

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "execveat-child") == 0)
        return 42;
    if (argc > 2 && strcmp(argv[1], "exec-loop") == 0) {
        int left = atoi(argv[2]);
        if (left == 0)
            return 0;
        snprintf(argv[2], strlen(argv[2]) + 1, "%d", left - 1);
        execv("/proc/self/exe", argv);
        return 1;
    }
    // Optional extra path to check stat/fstat on, e.g. a fakefs mount point.
    const char *extra_path = argc > 1 ? argv[1] : NULL;

    const char *file = "/tmp/regress_file.txt";
    const char *dir = "/tmp/regress_dir";
    const char *link = "/tmp/regress_link";

    unlink(file);
    unlink(link);
    rmdir(dir);
    int fd = open(file, O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        fprintf(stderr, "setup: cannot create %s: %s\n", file, strerror(errno));
        return 2;
    }
    write(fd, "regression\n", 11);
    close(fd);
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "setup: cannot create %s: %s\n", dir, strerror(errno));
        return 2;
    }

    test_o_directory(file, dir);
    test_o_nofollow(file, link);
    test_append_nonblock();
    test_mremap_shared_file();
    test_proc_pid_files();
    test_stat_fstat_agreement(file);
    if (extra_path != NULL)
        test_stat_fstat_agreement(extra_path);
    test_waitpid_across_timeout();
    test_signal_still_interrupts();
    test_waitid_siginfo();
    test_posix_timer_sigev_signal();
    test_unlink_directory();
    test_tcp_query_socket_options();
    test_fdinfo_mountinfo(file);
    test_rw_v2_offsets();
    test_pdeathsig();
    test_flock_layout();
    test_kill_gone_group();
    test_unix_nonblock_connect();
    test_fstatat_empty_path(file);
    test_proc_random_uuid();
    test_statfs_block_size(file);
    test_madvise_dontneed();
    test_maps_hole();
    test_pselect_null_sigmask();
    test_mremap_move_anon();
    test_empty_path(file);
    test_smaps();
    test_opendir_fifo();
    test_listen_again();
    test_drop_root();
    test_sys_cpu();
    test_poll_proc();
    test_utimens();
    test_proc_limits();
    test_proc_lists_processes();
    test_connect_refused_again();
    test_transfers();
    test_dup();
    test_sched();
    test_epoll_edge();
    test_proc_during_exec("/proc/self/exe");
#if defined(__aarch64__)
    test_sve_refused();
#endif

    printf("\n== fstatfs() of a bad descriptor ==\n");
    struct statfs sfs;
    check(fstatfs(-1, &sfs) < 0 && errno == EBADF, "is EBADF");

    printf("\n================ RESULT ================\n");
    printf("  PASS: %d    FAIL: %d\n", pass, fail);

    unlink(file);
    unlink(link);
    rmdir(dir);
    return fail ? 1 : 0;
}
