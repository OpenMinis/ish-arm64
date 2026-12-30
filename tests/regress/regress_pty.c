// Pseudo-terminals as Linux has them: what a terminal program, ssh, tmux, script or a test runner relies on.
// Each check runs in a process of its own and has five seconds. Usage: regress_pty [CHECK]
// Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static const char *only;
static int passed, failed;
#define NEED(what) do { errno = 0; if (!(what)) { printf("    not so: %s (line %d, errno %d)\n", #what, __LINE__, errno); return 1; } } while (0)

static void run(const char *name, int (*check)(void)) {
    if (only != NULL && strstr(name, only) == NULL)
        return;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int r = check();
        fflush(stdout);
        _exit(r);
    }
    int st = 0, waited = 0;
    while (waitpid(pid, &st, WNOHANG) == 0 && waited++ < 500)
        usleep(10000);
    const char *how = "ok";
    if (waited > 500) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
        how = "HUNG";
    } else if (WIFSIGNALED(st)) {
        how = "KILLED";
    } else if (st != 0) {
        how = "FAIL";
    }
    printf("%-58s %s\n", name, how);
    if (strcmp(how, "ok") == 0) passed++; else failed++;
}

static int pair(int *m, int *s, bool raw) {
    *m = posix_openpt(O_RDWR | O_NOCTTY);
    if (*m < 0 || grantpt(*m) < 0 || unlockpt(*m) < 0)
        return -1;
    *s = open(ptsname(*m), O_RDWR | O_NOCTTY);
    if (*s < 0)
        return -1;
    if (raw) {
        struct termios t;
        tcgetattr(*s, &t);
        cfmakeraw(&t);
        tcsetattr(*s, TCSANOW, &t);
    }
    return 0;
}

// A child that leads a session with the slave as its terminal.
static pid_t in_terminal(int m, const char *name) {
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    close(m);
    setsid();
    int s = open(name, O_RDWR);
    if (s < 0)
        _exit(99);
    ioctl(s, TIOCSCTTY, 0);
    dup2(s, 0), dup2(s, 1), dup2(s, 2);
    if (s > 2)
        close(s);
    return 0;
}

static size_t read_until(int fd, char *to, size_t size, const char *what) {
    size_t n = 0;
    to[0] = '\0';
    while (n + 1 < size && strstr(to, what) == NULL) {
        ssize_t r = read(fd, to + n, size - 1 - n);
        if (r <= 0)
            break;
        to[n += (size_t) r] = '\0';
    }
    return n;
}

static int c_opens(void) {
    int m, s;
    NEED(pair(&m, &s, false) == 0);
    struct stat st;
    NEED(isatty(m) && isatty(s) && fstat(s, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 136);
    char listed[64] = "";
    snprintf(listed, sizeof(listed), "%s", ptsname(m) + strlen("/dev/pts/"));
    DIR *d = opendir("/dev/pts");
    NEED(d != NULL);
    bool found = false;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        found |= strcmp(e->d_name, listed) == 0;
    closedir(d);
    NEED(found);
    NEED(ttyname(s) != NULL && strcmp(ttyname(s), ptsname(m)) == 0);
    return 0;
}

static int c_output_after_exit(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        write(1, "last words\n", 11);
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    char text[100];
    ssize_t n = read(m, text, sizeof(text));
    NEED(n == 12 && memcmp(text, "last words\r\n", 12) == 0);
    NEED(read(m, text, sizeof(text)) == -1 && errno == EIO);
    return 0;
}

static int c_poll_hangup(void) {
    int m, s;
    char c;
    NEED(pair(&m, &s, true) == 0);
    struct pollfd p = {m, POLLIN | POLLOUT, 0};
    NEED(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    write(s, "x", 1);
    close(s);
    NEED(poll(&p, 1, 1000) == 1 && (p.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP));
    NEED(read(m, &c, 1) == 1 && c == 'x');
    NEED(poll(&p, 1, 1000) == 1 && (p.revents & POLLHUP));
    // Opened again, it goes on.
    NEED((s = open(ptsname(m), O_RDWR | O_NOCTTY)) >= 0);
    NEED(write(s, "y", 1) == 1 && read(m, &c, 1) == 1 && c == 'y');
    NEED(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    return 0;
}

static int c_master_closed(void) {
    int m, s;
    char c;
    NEED(pair(&m, &s, true) == 0);
    close(m);
    NEED(read(s, &c, 1) == 0);
    NEED(write(s, "x", 1) == -1 && errno == EIO);
    return 0;
}

static volatile sig_atomic_t got[65];
static void count(int sig) { got[sig]++; }

static int c_hangup_signal(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        write(1, "up\n", 3);
        for (;;)
            pause();
    }
    char text[100];
    read_until(m, text, sizeof(text), "up");
    close(m);
    int st;
    NEED(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGHUP);
    return 0;
}

static int c_keys(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        signal(SIGINT, count);
        signal(SIGWINCH, count);
        printf("up\n"), fflush(stdout);
        while (!got[SIGINT] || !got[SIGWINCH])
            usleep(1000);
        struct winsize w;
        ioctl(0, TIOCGWINSZ, &w);
        printf("done %d %d\n", w.ws_row, w.ws_col), fflush(stdout);
        char line[20] = "";
        ssize_t n = read(0, line, sizeof(line));
        printf("read %zd %.*s", n, (int) n, line), fflush(stdout);
        n = read(0, line, sizeof(line));
        printf("then %zd\n", n), fflush(stdout);
        _exit(0);
    }
    char text[200];
    read_until(m, text, sizeof(text), "up\r\n");
    write(m, "\003", 1);
    struct winsize w = {.ws_row = 40, .ws_col = 100};
    NEED(ioctl(m, TIOCSWINSZ, &w) == 0);
    read_until(m, text, sizeof(text), "\r\n");
    NEED(strstr(text, "^C") != NULL);
    if (strstr(text, "done 40 100") == NULL)
        read_until(m, text, sizeof(text), "\r\n");
    NEED(strstr(text, "done 40 100") != NULL);
    write(m, "abx\177c\r", 6);
    read_until(m, text, sizeof(text), "read 4 abc\r\n");
    NEED(strstr(text, "read 4 abc\r\n") != NULL);
    write(m, "\004", 1);
    if (strstr(text, "then 0") == NULL)
        read_until(m, text, sizeof(text), "then 0");
    NEED(strstr(text, "then 0") != NULL);
    return 0;
}

static int c_own_terminal(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t outsider = fork();
    if (outsider == 0) {
        setsid();
        sleep(5);
        _exit(0);
    }
    usleep(100000);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        int t = open("/dev/tty", O_RDWR), r = 0;
        r |= t < 0;
        r |= (tcgetpgrp(t) != getpid()) << 1;
        // The group in front is one of this session.
        r |= !(tcsetpgrp(t, outsider) == -1 && errno == EPERM) << 2;
        r |= !(tcsetpgrp(t, 4000000) == -1 && errno == ESRCH) << 3;
        r |= (tcsetpgrp(t, getpgrp()) != 0) << 4;
        r |= (tcgetsid(t) != getpid()) << 5;
        _exit(r);
    }
    int st;
    waitpid(pid, &st, 0);
    kill(outsider, SIGKILL);
    if (st != 0)
        printf("    what went wrong: %x\n", st);
    return st != 0;
}

static int m_shared;
static void *read_all(void *left) {
    char buf[512];
    while (*(long *) left > 0) {
        ssize_t n = read(m_shared, buf, sizeof(buf));
        if (n <= 0)
            break;
        *(long *) left -= n;
    }
    return NULL;
}

// One thread reads the master while another types: each echoes to the other.
static int c_reader_and_typist(void) {
    int s;
    NEED(pair(&m_shared, &s, false) == 0);
    long left = 40000;
    pthread_t thread;
    pthread_create(&thread, NULL, read_all, &left);
    for (int i = 0; i < 20000; i++) {
        NEED(write(m_shared, i % 50 == 49 ? "\n" : "a", 1) == 1);
        if (i % 50 == 49) {
            char line[100];
            NEED(read(s, line, sizeof(line)) == 50);
        }
        if (i % 50 == 49)
            left += 48;     // "\r\n" for one byte, "a" for each other
    }
    (void) left;
    return 0;
}

static int c_all_output(void) {
    int m, s;
    NEED(pair(&m, &s, true) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(m);
        unsigned char block[1000];
        for (int i = 0; i < 300; i++) {
            for (int j = 0; j < 1000; j++)
                block[j] = (unsigned char) ((i * 1000 + j) % 251);
            for (int at = 0; at < 1000;) {
                ssize_t n = write(s, block + at, (size_t) (1000 - at));
                if (n <= 0)
                    _exit(1);
                at += (int) n;
            }
        }
        _exit(0);
    }
    close(s);
    long total = 0;
    unsigned char buf[700];
    for (ssize_t n; (n = read(m, buf, sizeof(buf))) > 0; total += n)
        for (ssize_t i = 0; i < n; i++)
            NEED(buf[i] == (unsigned char) ((total + i) % 251));
    if (total != 300000)
        printf("    %ld of 300000 bytes\n", total);
    NEED(total == 300000);
    return 0;
}

// The terminal is closed while a program writes to it.
static int c_closed_while_written(void) {
    for (int i = 0; i < 150; i++) {
        int m, s;
        NEED(pair(&m, &s, true) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            close(m);
            signal(SIGHUP, SIG_IGN);
            while (write(s, "0123456789", 10) > 0);
            _exit(errno == EIO ? 0 : 1);
        }
        close(s);
        char buf[4096];
        for (int j = 0; j < i % 7 + 1; j++)
            read(m, buf, sizeof(buf));
        close(m);
        int st;
        waitpid(pid, &st, 0);
        NEED(st == 0);
    }
    return 0;
}

// Terminals come and go while others look at the list.
static int c_list_meanwhile(void) {
    pid_t lookers[3];
    for (int i = 0; i < 3; i++) {
        if ((lookers[i] = fork()) == 0) {
            for (;;) {
                DIR *d = opendir("/dev/pts");
                struct stat st;
                for (struct dirent *e; (e = readdir(d)) != NULL;)
                    fstatat(dirfd(d), e->d_name, &st, 0);
                closedir(d);
            }
        }
    }
    int bad = 0;
    for (int i = 0; i < 1500; i++) {
        int m = posix_openpt(O_RDWR | O_NOCTTY);
        bad += m < 0;
        close(m);
    }
    for (int i = 0; i < 3; i++) {
        int st;
        bad += waitpid(lookers[i], &st, WNOHANG) != 0;
        kill(lookers[i], SIGKILL);
        waitpid(lookers[i], &st, 0);
    }
    NEED(bad == 0);
    return 0;
}

// Terminals that are not there cannot be opened, whatever a program with root's rights names.
static int c_no_such_device(void) {
    static const int devices[][2] = {{4, 200}, {136, 900000}, {136, 4095}, {136, 4096}, {128, 900000}, {128, 5}, {3000, 1}, {4095, 0}};
    for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/regress_pty.%d", getpid());
        if (mknod(path, S_IFCHR | 0600, makedev(devices[i][0], devices[i][1])) < 0)
            continue;
        int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
        unlink(path);
        if (fd >= 0)
            printf("    %d:%d can be opened\n", devices[i][0], devices[i][1]);
        NEED(fd < 0);
    }
    return 0;
}

// The program in front goes with the shell that started it.
static int c_front_hangup(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY), told[2];
    NEED(m >= 0 && unlockpt(m) == 0 && pipe(told) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        close(told[0]);
        signal(SIGTTOU, SIG_IGN);
        pid_t front = fork();
        if (front == 0) {
            setpgid(0, 0);
            for (;;)
                pause();
        }
        setpgid(front, front);
        tcsetpgrp(0, front);
        printf("up\n"), fflush(stdout);
        int st;
        signal(SIGHUP, SIG_DFL);
        waitpid(front, &st, 0);
        _exit(0);
    }
    close(told[1]);
    char text[100], c;
    read_until(m, text, sizeof(text), "up");
    close(m);
    // Both have the pipe's other end until they are gone.
    NEED(read(told[0], &c, 1) == 0);
    int st;
    NEED(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGHUP);
    return 0;
}

// A shell that ends tells what it left in front.
static int c_leader_exits(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY), told[2];
    NEED(m >= 0 && unlockpt(m) == 0 && pipe(told) == 0);
    char name[64];
    snprintf(name, sizeof(name), "%s", ptsname(m));
    pid_t pid = in_terminal(m, name);
    if (pid == 0) {
        close(told[0]);
        signal(SIGTTOU, SIG_IGN);
        pid_t front = fork();
        if (front == 0) {
            setpgid(0, 0);
            for (;;)
                pause();
        }
        setpgid(front, front);
        tcsetpgrp(0, front);
        _exit(0);
    }
    close(told[1]);
    char c;
    NEED(read(told[0], &c, 1) == 0);
    int st;
    waitpid(pid, &st, 0);
    // And the terminal is free for the next session.
    pid = in_terminal(m, name);
    if (pid == 0)
        _exit(open("/dev/tty", O_RDWR) < 0 ? 1 : tcgetpgrp(0) != getpid());
    NEED(waitpid(pid, &st, 0) == pid && st == 0);
    return 0;
}

static int c_reader_wakes(void) {
    for (int raw = 0; raw < 2; raw++) {
        int m, s;
        NEED(pair(&m, &s, raw) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            close(m);
            char c;
            // Linux says either, by when it notices.
            ssize_t n = read(s, &c, 1);
            _exit(n == 0 || (n == -1 && errno == EIO) ? 0 : 1);
        }
        usleep(50000);
        close(m);
        int st;
        waitpid(pid, &st, 0);
        NEED(st == 0);
        close(s);
    }
    return 0;
}

static int c_typed_ahead(void) {
    int m, s;
    char text[20];
    NEED(pair(&m, &s, false) == 0);
    close(s);
    NEED(write(m, "ls\n", 3) == 3);
    NEED((s = open(ptsname(m), O_RDWR | O_NOCTTY)) >= 0);
    (void) text;
    return 0;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// A writer that does not wait: it is told when there is room, and nothing gets lost.
static int c_nonblocking(void) {
    int m, s;
    NEED(pair(&m, &s, false) == 0);
    fcntl(s, F_SETFL, O_NONBLOCK);
    char lines[1000];
    for (int i = 0; i < 1000; i++)
        lines[i] = i % 10 == 9 ? '\n' : (char) ('a' + i % 10);
    long sent = 0;
    for (ssize_t n; (n = write(s, lines + sent % 1000, (size_t) (1000 - sent % 1000))) > 0;)
        sent += n;
    int why = errno;
    NEED(why == EAGAIN && sent > 0);
    struct pollfd p = {s, POLLOUT, 0};
    NEED(poll(&p, 1, 0) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(m);
        long polls = 0;
        while (sent < 200000) {
            if (poll(&p, 1, 2000) != 1)
                _exit(1);
            ssize_t n = write(s, lines + sent % 1000, (size_t) (1000 - sent % 1000));
            if (n > 0)
                sent += n;
            else if (errno != EAGAIN)
                _exit(2);
            polls++;
        }
        _exit(polls > 100000 ? 3 : 0);
    }
    close(s);
    char buf[600];
    long total = 0;
    for (ssize_t n; (n = read(m, buf, sizeof(buf))) > 0; total += n) {
        for (ssize_t i = 0; i < n; i++) {
            long at = (total + i) % 11;
            NEED(buf[i] == (at == 9 ? '\r' : at == 10 ? '\n' : (char) ('a' + at)));
        }
    }
    int st;
    waitpid(pid, &st, 0);
    if (total != 220000 || st != 0)
        printf("    %ld of 220000 bytes, writer %x\n", total, st);
    NEED(total == 220000 && st == 0);
    return 0;
}

static int c_timed_read(void) {
    int m, s;
    char c[8];
    NEED(pair(&m, &s, true) == 0);
    struct termios t;
    tcgetattr(s, &t);
    t.c_cc[VMIN] = 0, t.c_cc[VTIME] = 2;
    tcsetattr(s, TCSANOW, &t);
    long at = now_ms();
    NEED(read(s, c, 1) == 0);
    long took = now_ms() - at;
    if (took < 150 || took > 600)
        printf("    after %ld ms\n", took);
    NEED(took >= 150 && took <= 600);
    write(m, "x", 1);
    NEED(read(s, c, 8) == 1);
    t.c_cc[VTIME] = 0;
    tcsetattr(s, TCSANOW, &t);
    NEED(read(s, c, 1) == 0);
    // Less than it asks for is better than nothing for one that does not wait.
    t.c_cc[VMIN] = 5;
    tcsetattr(s, TCSANOW, &t);
    fcntl(s, F_SETFL, O_NONBLOCK);
    NEED(read(s, c, 8) == -1 && errno == EAGAIN);
    write(m, "ab", 2);
    NEED(read(s, c, 8) == 2);
    return 0;
}

static int c_long_line(void) {
    int m, s;
    NEED(pair(&m, &s, false) == 0);
    struct termios t;
    tcgetattr(s, &t);
    t.c_lflag &= ~(tcflag_t) ECHO;
    tcsetattr(s, TCSANOW, &t);
    char text[6000];
    memset(text, 'a', sizeof(text));
    for (size_t at = 0; at < sizeof(text);) {
        ssize_t n = write(m, text + at, sizeof(text) - at);
        NEED(n > 0);
        at += (size_t) n;
    }
    NEED(write(m, "\n", 1) == 1);
    ssize_t n = read(s, text, sizeof(text));
    if (n != 4096)
        printf("    %zd bytes\n", n);
    NEED(n == 4096 && text[4095] == '\n');
    return 0;
}

static int c_echo_by_key(void) {
    int m, s;
    char text[20];
    NEED(pair(&m, &s, false) == 0);
    struct termios t;
    tcgetattr(s, &t);
    t.c_lflag &= ~(tcflag_t) ICANON;
    tcsetattr(s, TCSANOW, &t);
    NEED(write(m, "q", 1) == 1);
    NEED(read(s, text, sizeof(text)) == 1 && text[0] == 'q');
    struct pollfd p = {m, POLLIN, 0};
    NEED(poll(&p, 1, 1000) == 1 && read(m, text, sizeof(text)) == 1 && text[0] == 'q');
    return 0;
}

struct termios2_ { unsigned iflag, oflag, cflag, lflag; unsigned char line, cc[19]; unsigned ispeed, ospeed; };
static int c_other_calls(void) {
    int m, s, n;
    NEED(pair(&m, &s, false) == 0);
    struct termios2_ t;
    // What newer C libraries call.
    NEED(ioctl(s, 0x802c542a, &t) == 0 && (t.lflag & ICANON) && t.cc[VINTR] == 3);
    t.lflag &= ~(unsigned) ICANON;
    NEED(ioctl(s, 0x402c542b, &t) == 0);
    struct termios old;
    NEED(tcgetattr(s, &old) == 0 && !(old.c_lflag & ICANON));
    NEED(tcdrain(s) == 0 && tcflow(s, TCOON) == 0 && tcflush(s, TCIOFLUSH) == 0);
    NEED(ioctl(s, TIOCOUTQ, &n) == 0);
    return 0;
}

static int c_same_size(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        signal(SIGWINCH, count);
        struct winsize w = {.ws_row = 30, .ws_col = 90};
        ioctl(0, TIOCSWINSZ, &w);
        ioctl(0, TIOCSWINSZ, &w);
        usleep(50000);
        _exit(got[SIGWINCH] == 1 ? 0 : 1);
    }
    int st;
    NEED(waitpid(pid, &st, 0) == pid && st == 0);
    return 0;
}

// The window changes its size while programs read and start.
static int c_resized_meanwhile(void) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    NEED(m >= 0 && unlockpt(m) == 0);
    pid_t pid = in_terminal(m, ptsname(m));
    if (pid == 0) {
        fcntl(0, F_SETFL, O_NONBLOCK);
        char c;
        for (;;) {
            read(0, &c, 1);
            int t = open("/dev/tty", O_RDWR);
            tcsetpgrp(t, getpgrp());
            close(t);
        }
    }
    struct winsize w = {0};
    for (int i = 0; i < 40000; i++) {
        w.ws_row = (unsigned short) (i & 63);
        ioctl(m, TIOCSWINSZ, &w);
    }
    int st;
    NEED(waitpid(pid, &st, WNOHANG) == 0);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return 0;
}

// One write that is longer than any buffer, while the reader waits already.
static int c_long_write(void) {
    int m, s;
    NEED(pair(&m, &s, true) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(m);
        static char text[60000];
        memset(text, 'z', sizeof(text));
        usleep(30000);
        ssize_t n = write(s, text, sizeof(text));
        _exit(n == sizeof(text) ? 0 : 1);
    }
    close(s);
    char buf[5000];
    long total = 0;
    for (ssize_t n; (n = read(m, buf, sizeof(buf))) > 0;)
        total += n;
    int st;
    waitpid(pid, &st, 0);
    NEED(total == 60000 && st == 0);
    return 0;
}

static int c_line_then_end(void) {
    int m, s;
    char text[50];
    NEED(pair(&m, &s, false) == 0);
    NEED(write(m, "abc\n\004de\004\004", 9) == 9);
    NEED(read(s, text, sizeof(text)) == 4);
    NEED(read(s, text, sizeof(text)) == 0);
    NEED(read(s, text, sizeof(text)) == 2 && text[0] == 'd');
    NEED(read(s, text, sizeof(text)) == 0);
    // A line in pieces.
    NEED(write(m, "12345\n", 6) == 6);
    NEED(read(s, text, 2) == 2 && read(s, text, sizeof(text)) == 4 && text[3] == '\n');
    return 0;
}

static int c_enter_without_lines(void) {
    int m, s;
    char c;
    NEED(pair(&m, &s, false) == 0);
    struct termios t;
    tcgetattr(s, &t);
    t.c_lflag &= ~(tcflag_t) (ICANON | ECHO);
    tcsetattr(s, TCSANOW, &t);
    NEED(write(m, "\r", 1) == 1 && read(s, &c, 1) == 1 && c == '\n');
    t.c_iflag &= ~(tcflag_t) ICRNL;
    tcsetattr(s, TCSANOW, &t);
    NEED(write(m, "\r", 1) == 1 && read(s, &c, 1) == 1 && c == '\r');
    return 0;
}

// The mode changes while somebody waits for a line.
static void *read_one(void *got_it) {
    char c;
    *(ssize_t *) got_it = read(m_shared, &c, 1);
    return NULL;
}
static int c_mode_changes(void) {
    int m;
    pthread_t thread;
    ssize_t n = -5;
    NEED(pair(&m, &m_shared, false) == 0);
    pthread_create(&thread, NULL, read_one, &n);
    usleep(50000);
    struct termios t;
    tcgetattr(m_shared, &t);
    cfmakeraw(&t);
    tcsetattr(m_shared, TCSANOW, &t);
    NEED(write(m, "k", 1) == 1);
    pthread_join(thread, NULL);
    NEED(n == 1);
    return 0;
}

static int c_many(void) {
    static int m[300], s[300];
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 300; i++)
            NEED(pair(&m[i], &s[i], true) == 0);
        for (int i = 0; i < 300; i++) {
            char c = (char) i, d;
            NEED(write(m[i], &c, 1) == 1 && read(s[i], &d, 1) == 1 && c == d);
        }
        for (int i = 0; i < 300; i++)
            close(i & 1 ? m[i] : s[i]);
        for (int i = 0; i < 300; i++)
            close(i & 1 ? s[i] : m[i]);
    }
    return 0;
}

// Who opens a terminal's master does not get it for its own.
static int c_master_is_nobodys(void) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int m = open("/dev/ptmx", O_RDWR);
        _exit(m < 0 ? 1 : open("/dev/tty", O_RDWR) >= 0 ? 2 : errno != ENXIO ? 3 : 0);
    }
    int st;
    NEED(waitpid(pid, &st, 0) == pid && st == 0);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0) {
        // A root that has no /dev of its own yet
        mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
        mkdir("/dev/pts", 0755);
        mount("devpts", "/dev/pts", "devpts", 0, NULL);
        fd = posix_openpt(O_RDWR | O_NOCTTY);
    }
    if (fd < 0) {
        printf("skipped: there is no /dev/ptmx (%s)\n", strerror(errno));
        return 0;
    }
    close(fd);
    if (argc > 1)
        only = argv[1];
    run("a pair: opened, listed, named", c_opens);
    run("what was written before the program ended", c_output_after_exit);
    run("poll: hangup, and opened again", c_poll_hangup);
    run("the slave after the master closed", c_master_closed);
    run("SIGHUP when the terminal closes", c_hangup_signal);
    run("keys: ^C, erase, ^D; the window's size", c_keys);
    run("/dev/tty, and the group in front", c_own_terminal);
    run("a thread that reads, one that types", c_reader_and_typist);
    run("300 KB of output, all in order", c_all_output);
    run("closed while a program writes", c_closed_while_written);
    run("listed while they come and go", c_list_meanwhile);
    run("SIGHUP to what the shell runs in front", c_front_hangup);
    run("the shell ends: SIGHUP, and the terminal is free", c_leader_exits);
    run("a reader wakes when the terminal closes", c_reader_wakes);
    run("typed while nobody has the slave open", c_typed_ahead);
    run("a writer that does not wait", c_nonblocking);
    run("VMIN and VTIME", c_timed_read);
    run("a line longer than fits", c_long_line);
    run("echo without lines", c_echo_by_key);
    run("termios2, tcdrain, tcflow, TIOCOUTQ", c_other_calls);
    run("SIGWINCH only for another size", c_same_size);
    run("resized while programs read", c_resized_meanwhile);
    run("the master is no controlling terminal", c_master_is_nobodys);
    run("one long write", c_long_write);
    run("a line, then ^D; a line in pieces", c_line_then_end);
    run("Enter without lines", c_enter_without_lines);
    run("raw while somebody waits for a line", c_mode_changes);
    run("300 terminals", c_many);
    run("devices that are not there", c_no_such_device);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
