// Namespaces: what of the system a process sees, as on Linux. clone(),
// unshare() and setns() give it others, /proc/<pid>/ns shows them.
#ifndef KERNEL_NS_H
#define KERNEL_NS_H

#include <stdatomic.h>
#include <stdbool.h>
#include "misc.h"
#include "util/list.h"
#include "util/sync.h"

struct fd;
struct task;

// (The user namespace first: what is made with it belongs to it.)
enum { NS_USER, NS_UTS, NS_IPC, NS_MNT, NS_PID, NS_NET, NS_CGROUP, NS_COUNT };
struct user_ns;

// Every namespace begins with this.
struct ns {
    _Atomic unsigned refcount;
    unsigned number;    // uts:[number]
    const struct ns_type *type;
    // Whose root has the say in it; NULL: the first one. Of a user namespace: the
    // one it was made in.
    struct user_ns *user;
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

// kernel/user_ns.c
extern const struct ns_type user_ns_type;
struct proc_data;
// The caller's number of a user or a group, 65534 for one it does not have; and
// the other way round, -1: there is none. (-1, which is nobody, stays that.)
dword_t uid_nr(uid_t_ id);
dword_t gid_nr(uid_t_ id);
uid_t_ uid_from(dword_t nr);
uid_t_ gid_from(dword_t nr);
dword_t uid_nr_for(struct task *task, uid_t_ id);
bool ids_are_here(uid_t_ uid, uid_t_ gid);
// Whether the caller is root in `ns`. (NULL: the first one, superuser().)
bool root_in(struct user_ns *ns);
bool is_uid_0(uid_t_ id);       // in the caller's
bool task_is_root(struct task *task);   // in its own
bool user_ns_is_full(struct ns *ns);
int user_ns_may_make(void);     // -errno
void user_ns_entered(struct task *task);
bool user_ns_is_in(struct user_ns *ns, struct user_ns *outer);
uid_t_ user_ns_maker(struct ns *ns);
int user_ns_write_map(struct ns *ns, bool groups, char *text);
void user_ns_show_map(struct ns *ns, bool groups, struct proc_data *buf);
bool user_ns_has_setgroups(struct ns *ns);
int user_ns_set_setgroups(struct ns *ns, bool on);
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
// It went to another user namespace: what is mounted stays as it is.
void mnt_ns_lock(struct mnt_ns *ns);
// kernel/pid_ns.c. In a set (struct nsproxy) it is the one for new processes;
// a task's own never changes (task->pid_ns). With pids_lock.
struct pid;
struct pid_ns {
    struct ns ns;
    struct pid_ns *parent;
    unsigned level;         // 0: the first one, which needs none of the rest
    dword_t *ids;           // by number: the one in the first namespace, 0: free
    dword_t last;
    struct task *init;      // number 1, which gets the orphans, and whose end is that of all
    bool dead;              // it is gone: no process begins here anymore
};
extern const struct ns_type pid_ns_type;
// The number of process, group or session `id` in the caller's namespace, or in
// ns; 0: it is not in there.
dword_t pid_nr(dword_t id);
dword_t pid_nr_in(struct pid_ns *ns, dword_t id);
// The other way round; 0: there is none.
dword_t pid_from(pid_t_ nr);
dword_t pid_from_in(struct pid_ns *ns, pid_t_ nr);
bool pid_ns_is_in(struct pid_ns *ns, struct pid_ns *outer);
int pid_ns_join(struct task *task, struct pid_ns *ns);
void pid_ns_leave(struct pid *pid);
// Who gets the children of `task` when it ends.
struct task *pid_ns_init_of(struct task *task);
// Whether it is number 1 of a namespace that is not the first.
bool pid_ns_is_init(struct task *task);
// The end of number 1: all others end, before it does. pids_lock goes meanwhile.
void pid_ns_end(void);
// kernel/cgroup.c
extern const struct ns_type cgroup_ns_type;
// fs/netns.c
extern const struct ns_type net_ns_type;
// kernel/shm.c
extern const struct ns_type ipc_ns_type;

#endif
