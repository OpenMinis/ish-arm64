// For a program that links the kernel: what it does from threads of its own. Whatever a
// program inside can do by itself with clone(), mount() and /sys/fs/cgroup needs none of
// this; it is for a host that has no such program.
//
//     do_mount(&fakefs, "/there/data", "", "", 0);         // the root (kernel/fs.h)
//     embed_boot(ended, NULL);
//     pid = embed_start(&(struct embed_program) {.file = "/bin/date", .argv = argv, .envp = envp, .fds = {-1, out, err}});
//
// Errors are negative numbers of Linux's (kernel/errno.h). Nothing here is to be called
// from a guest's thread, or from inside of embed_do().
#ifndef KERNEL_EMBED_H
#define KERNEL_EMBED_H
#include <stdbool.h>
#include "misc.h"

struct cgroup;
struct fs_ops;
struct ns;
struct task;

// Process 1, which runs no guest code: a thread waits as it for all that ends. `ended`,
// which may be NULL, is told of each child of process 1, from that thread: what
// embed_start() started, maybe before that has returned, and what lost its parent. The
// status is as wait4() has it. Once.
typedef void (*embed_ended_t)(void *context, dword_t pid, int status);
int embed_boot(embed_ended_t ended, void *context);

// A place for programs: folders and mounts that only those see that are started in it,
// at first the same as everybody's. Who is root there is root over what belongs to that
// (all numbers of users are as outside), but not over the system: no folder of the
// host's can be mounted from inside, and what the host has mounted there stays.
struct embed_place;
struct embed_place *embed_place_new(void);              // or an ERR_PTR
void embed_place_release(struct embed_place *place);    // programs in it go on

// Runs `body` as a process of the host's own, that may do anything, in the folders of
// `place` (NULL: everybody's): generic_open() and the like, and mounts. One at a time.
int embed_do(struct embed_place *place, int (*body)(void *arg), void *arg);
// In such a body, or in embed_program.prepare. A mount that is not to be taken away from
// inside; the point has to be there.
int embed_mount(const struct fs_ops *fs, const char *source, const char *point, const char *options, int flags);
int embed_umount(const char *point);
// What is mounted at `path` becomes the root of the place; what was there before is gone.
int embed_pivot(const char *path);

struct embed_program {
    const char *file;                   // as seen in the place
    const char *const *argv, *const *envp;      // a NULL at the end
    const char *workdir;                // NULL: "/"
    int fds[3];                         // the host's, which keeps them; -1: /dev/null. (On
                                        // Windows the numbers of its C library)
    dword_t uid, gid;
    struct embed_place *place;          // NULL: none
    struct cgroup *group;               // NULL: the root group. cgroup_make() makes one
    // CLONE_NEW...: namespaces that are its own. It is process 1 of a new one for
    // processes, so it gets the orphans in there, and when it ends all others do.
    // A new network has a loopback only, unless it is let out to the host's.
    dword_t namespaces;
    bool let_out;
    const char *hostname;               // with CLONE_NEWUTS_; NULL: the host's
    // Called as the new process, in its place and namespaces, before the program is
    // loaded: for a /proc of its own, limits, a terminal (create_stdio()).
    int (*prepare)(void *arg);
    void *arg;
};
// The number of the process, or an error, also if there is no such program.
int embed_start(const struct embed_program *program);

// The namespace that process has, for ns_release() later; NULL if there is none.
struct ns *embed_namespace(dword_t pid, int type);
// Calls `each` for every process of a control group and those below (NULL: of all), and
// says how many there are.
// With pids_lock: deliver_signal() may be called. Those that are ending are counted, but
// not called for: whoever reads what a program writes sees the end of that a little
// before the program is gone. When this says 0, or `ended` was told of a process, its
// files, its mounts and its place have been given back, and what a file system of a
// released place kept can be opened again.
int embed_each(struct cgroup *group, void (*each)(struct task *leader, void *arg), void *arg);

#endif
