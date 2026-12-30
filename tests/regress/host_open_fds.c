// Host program: host_open_fds PID [FD...] lists the descriptors of a process
// that a program it starts would get, all but 0, 1, 2 and the FDs given. An
// app that embeds the emulator starts programs of its own from any thread.
// Exit status 1 if there is one.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#else
#include <dirent.h>
#include <unistd.h>
#endif

static int seen, unmarked, allowed_count;
static char **allowed;
static void found(int fd, bool marked, const char *what) {
    if (fd <= 2) return;
    for (int i = 0; i < allowed_count; i++)
        if (atoi(allowed[i]) == fd) return;
    seen++;
    if (marked) return;
    unmarked++;
    printf("not close-on-exec: %d %s\n", fd, what);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    int pid = atoi(argv[1]);
    allowed = argv + 2, allowed_count = argc - 2;
#if defined(__APPLE__)
    static struct proc_fdinfo all[4096];
    int size = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, all, sizeof(all));
    if (size <= 0) return perror("proc_pidinfo"), 2;
    for (int i = 0; i < size / (int) sizeof(all[0]); i++) {
        int fd = all[i].proc_fd;
        struct proc_fileinfo *info;
        union { struct vnode_fdinfowithpath file; struct socket_fdinfo socket; struct pipe_fdinfo pipe; struct kqueue_fdinfo kqueue; } u;
        char what[1200];
        switch (all[i].proc_fdtype) {
        case PROX_FDTYPE_VNODE:
            if (proc_pidfdinfo(pid, fd, PROC_PIDFDVNODEPATHINFO, &u.file, sizeof(u.file)) <= 0) continue;
            info = &u.file.pfi, snprintf(what, sizeof(what), "%s", u.file.pvip.vip_path); break;
        case PROX_FDTYPE_SOCKET:
            if (proc_pidfdinfo(pid, fd, PROC_PIDFDSOCKETINFO, &u.socket, sizeof(u.socket)) <= 0) continue;
            info = &u.socket.pfi, snprintf(what, sizeof(what), "socket of family %d", u.socket.psi.soi_family); break;
        case PROX_FDTYPE_PIPE:
            if (proc_pidfdinfo(pid, fd, PROC_PIDFDPIPEINFO, &u.pipe, sizeof(u.pipe)) <= 0) continue;
            info = &u.pipe.pfi, strcpy(what, "pipe"); break;
        default: continue;  // a kqueue is not inherited
        }
        found(fd, info->fi_status & PROC_FP_CLEXEC, what);
    }
#else
    char path[300], what[300], line[200];
    snprintf(path, sizeof(path), "/proc/%d/fdinfo", pid);
    DIR *dir = opendir(path);
    if (dir == NULL) return perror(path), 2;
    for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
        if (entry->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "/proc/%d/fdinfo/%s", pid, entry->d_name);
        FILE *f = fopen(path, "r");
        if (f == NULL) continue;
        unsigned flags = 02000000;
        while (fgets(line, sizeof(line), f)) sscanf(line, "flags: %o", &flags);
        fclose(f);
        snprintf(path, sizeof(path), "/proc/%d/fd/%s", pid, entry->d_name);
        ssize_t n = readlink(path, what, sizeof(what) - 1);
        what[n < 0 ? 0 : n] = 0;
        found(atoi(entry->d_name), flags & 02000000, what);
    }
    closedir(dir);
#endif
    printf("%d descriptors, %d not close-on-exec\n", seen, unmarked);
    return unmarked != 0;
}
