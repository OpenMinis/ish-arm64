// Whom a program runs as after execve(): set-user-ID, what it is told on its
// stack, and what was saved. Run as root.
//
// Build: aarch64-linux-gnu-gcc -static -O1
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static char base[64];

// What a program says of itself when it is run as `who`: "uid euid suid gid
// egid sgid", the same from its auxiliary vector, AT_SECURE and whether it may
// be looked into. Or the error.
static void says(const char *what, const char *program, void (*who)(void), const char *want) {
    int p[2], st;
    char got[128] = "";
    pipe(p);
    pid_t child = fork();
    if (child == 0) {
        dup2(p[1], 1), close(p[0]), close(p[1]);
        who();
        execl(program, program, "ids", NULL);
        dprintf(1, "%s", errno == EACCES ? "EACCES" : strerror(errno));
        _exit(0);
    }
    close(p[1]);
    for (int n = 0, r; (r = read(p[0], got + n, sizeof(got) - 1 - n)) > 0; n += r);
    close(p[0]), waitpid(child, &st, 0);
    int ok = strcmp(got, want) == 0;
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok)
        printf("  \"%s\", not \"%s\"\n", got, want);
    if (ok) passed++; else failed++;
}
static void root(void) {}
static void user(void) { setgroups(0, NULL), setresgid(1000, 1000, 1000), setresuid(1000, 1000, 1000); }
static void user_no_new(void) { user(), prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0); }
static void user_with_saved_root(void) { setgroups(0, NULL), setresgid(1000, 1000, 0), setresuid(1000, 1000, 0); }
static void effective_only(void) { setresuid(1000, 0, 0); }

static void copy(const char *name, int mode, int uid, int gid) {
    char buf[65536];
    int in = open("/proc/self/exe", O_RDONLY), out = open(name, O_CREAT | O_WRONLY, 0600);
    for (ssize_t n; (n = read(in, buf, sizeof(buf))) > 0;)
        write(out, buf, n);
    close(in), close(out), chown(name, uid, gid), chmod(name, mode);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[argc - 1], "ids") == 0) {
        uid_t u, eu, su;
        gid_t g, eg, sg;
        getresuid(&u, &eu, &su), getresgid(&g, &eg, &sg);
        printf("%d %d %d %d %d %d, %lu %lu %lu %lu, %lu %d", u, eu, su, g, eg, sg,
                getauxval(AT_UID), getauxval(AT_EUID), getauxval(AT_GID), getauxval(AT_EGID), getauxval(AT_SECURE), prctl(PR_GET_DUMPABLE) == 1);
        return 0;
    }
    setbuf(stdout, NULL);
    alarm(60);
    sprintf(base, "/tmp/regress_exec_ids.%d", getpid());
    mkdir(base, 0755), chdir(base);
    copy("plain", 0755, 0, 0), copy("suid", 04755, 0, 0), copy("suid-2000", 04755, 2000, 2000), copy("sgid", 02755, 0, 50), copy("sgid-no-x", 02745, 0, 50);
    copy("run-only", 0711, 0, 0), copy("read-only", 0744, 0, 0), copy("nobody", 0644, 0, 0);
    int f = open("script", O_CREAT | O_WRONLY, 0700);
    dprintf(f, "#!%s/plain\n", base), close(f), chmod("script", 06755);
    mkdir("folder", 0755);
    prctl(PR_SET_DUMPABLE, 1);

    says("root", "./plain", root, "0 0 0 0 0 0, 0 0 0 0, 0 1");
    says("a user", "./plain", user, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 1");
    says("set-user-ID", "./suid", user, "1000 0 0 1000 1000 1000, 1000 0 1000 1000, 1 0");
    says("set-user-ID of another, by root", "./suid-2000", root, "0 2000 2000 0 0 0, 0 2000 0 0, 1 0");
    says("set-group-ID", "./sgid", user, "1000 1000 1000 1000 50 50, 1000 1000 1000 50, 1 0");
    says("set-group-ID that the group may not run", "./sgid-no-x", user, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 1");
    says("not with no_new_privs", "./suid", user_no_new, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 1");
    says("not a script", "./script", user, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 1");
    says("root that was only saved is gone", "./plain", user_with_saved_root, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 1");
    says("root for a user stays", "./plain", effective_only, "1000 0 0 0 0 0, 1000 0 0 0, 1 0");
    says("one may run it, not read it", "./run-only", user, "1000 1000 1000 1000 1000 1000, 1000 1000 1000 1000, 0 0");
    says("one may read it, not run it", "./read-only", user, "EACCES");
    says("nobody may run it", "./nobody", root, "EACCES");
    says("a directory", "./folder", root, "EACCES");
    char command[128];
    sprintf(command, "rm -rf %s", base), chdir("/"), system(command);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
