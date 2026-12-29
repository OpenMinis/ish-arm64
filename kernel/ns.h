// Namespaces: what of the system a process sees, as on Linux. clone(),
// unshare() and setns() give it others, /proc/<pid>/ns shows them.
#ifndef KERNEL_NS_H
#define KERNEL_NS_H

#include <stdatomic.h>
#include <stdbool.h>
#include "misc.h"
#include "util/list.h"

struct fd;
struct task;

enum { NS_UTS, NS_IPC, NS_MNT, NS_COUNT };

// Every namespace begins with this.
struct ns {
    _Atomic unsigned refcount;
    unsigned number;    // uts:[number]
    const struct ns_type *type;
};

struct ns_type {
    const char *name;   // its file in /proc/<pid>/ns
    dword_t flag;       // CLONE_NEW...
    struct ns *first;   // what everything begins in; it never goes
    // A new one, made of the caller's. NULL: no memory.
    struct ns *(*copy)(struct ns *old);
    void (*free)(struct ns *ns);
};
extern const struct ns_type *const ns_types[NS_COUNT];

// The namespaces of a task: one set for all that have the same. A set is never
// changed, a task gets another. Its own thread reads task->nsproxy as it is,
// others with task->general_lock.
struct nsproxy {
    _Atomic unsigned refcount;
    struct ns *ns[NS_COUNT];
};
struct nsproxy *nsproxy_retain(struct nsproxy *set);    // NULL: the first ones
struct nsproxy *nsproxy_of(struct task *task);          // retained; the first ones for no task
void nsproxy_release(struct nsproxy *set);

void ns_init(struct ns *ns, const struct ns_type *type);
struct ns *ns_retain(struct ns *ns);
void ns_release(struct ns *ns);

// The caller's own, not retained; the first one when no guest calls.
struct ns *ns_current(int type);
// Another task's, retained; NULL when it is on its way out.
struct ns *ns_of(struct task *task, int type);

// fork: `task` has its parent's set and no reference to it yet.
int nsproxy_fork(struct task *task, dword_t flags);

// A file that stands for a namespace, takes over the reference; an ERR_PTR.
struct fd *ns_open(struct ns *ns);
// By the name in /proc/<pid>/ns; -1: there is none.
int ns_type_by_name(const char *name);

// kernel/uname.c
struct uts_ns {
    struct ns ns;
    lock_t lock;
    // Empty: the host's name, whatever it is by now.
    char hostname[65];
    char domainname[65];
};
extern const struct ns_type uts_ns_type;
// fs/mount.c
struct mnt_ns {
    struct ns ns;
    struct list mounts;     // struct vfsmount, with mounts_lock
};
extern const struct ns_type mnt_ns_type;
// kernel/shm.c
extern const struct ns_type ipc_ns_type;

#endif
