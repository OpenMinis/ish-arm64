// Control groups, version 2: a tree of groups of processes, what each may use and
// what it does use. The files are in fs/cgroup.c.
#ifndef KERNEL_CGROUP_H
#define KERNEL_CGROUP_H

#include <stdatomic.h>
#include <stdbool.h>
#include <limits.h>
#include "kernel/ns.h"
#include "util/list.h"
#include "util/sync.h"

struct mem;
struct task;
struct tgroup;
struct statbuf;

enum { CGROUP_CPU = 1, CGROUP_MEMORY = 2, CGROUP_PIDS = 4, CGROUP_CONTROLLERS = 7 };
#define CGROUP_MAX LONG_MAX     // "max": no limit
#define CGROUP_FILES 48         // at most, and the directory itself

// Where a task has no pointer (task->cgroup == NULL) it is in the root, for which
// nothing is counted: who has no use for groups does not pay for them.
struct cgroup {
    _Atomic unsigned refs;
    uint64_t id;
    char *name;                 // "" for the root
    struct cgroup *parent;
    unsigned level;

    // With cgroup_lock:
    struct list children, siblings;
    struct list members;        // living tasks, by cgroup_members
    bool dead;                  // rmdir()
    unsigned enabled;           // cgroup.subtree_control: the controllers of its children
    long max_depth, max_descendants;
    long living;                // tasks, in it and below
    bool freeze;                // cgroup.freeze
    bool was_populated, was_frozen; // as cgroup.events said last
    struct list events_fds;     // open cgroup.events
    struct { uid_t_ uid, gid; mode_t_ mode; } files[CGROUP_FILES];

    // All of these count what is below, too.
    long pids, pids_max, pids_peak, pids_events;

    _Atomic long mapped;        // anonymous pages that are mapped, touched or not
    long touched;               // how many were, when it was looked at
    uint64_t touched_at;        // us
    long touched_peak;
    long memory_min, memory_low, memory_high, memory_max, swap_max;     // bytes
    bool oom_group;
    bool memory_over;           // more was touched than memory_max
    long events_max, events_oom, events_oom_kill;

    uint64_t cpu_user, cpu_system;  // us, of tasks that have gone
    long cpu_weight;
    long cpu_quota, cpu_period;     // us; CGROUP_MAX: no limit
    int64_t cpu_left;               // us of the quota
    uint64_t cpu_seen, cpu_seen_at; // usage when it was looked at, and when that was
    uint64_t periods, periods_throttled, throttled_us, period_us;
    _Atomic bool throttled;
    bool was_throttled;             // in this period
};

extern struct cgroup cgroup_root;
extern lock_t cgroup_lock;      // taken after pids_lock

struct cgroup *cgroup_retain(struct cgroup *group);
void cgroup_release(struct cgroup *group);
bool cgroup_is_in(struct cgroup *group, struct cgroup *outer);
struct cgroup *cgroup_of(struct task *task);    // retained
struct cgroup *cgroup_current_root(void);       // of the caller's namespace

// Tasks. All with pids_lock, but cgroup_fork().
int cgroup_fork(struct task *task, struct cgroup *into);    // NULL: the caller's; _EAGAIN: pids.max
void cgroup_exit(struct task *task);            // it is over; its number is not free yet
void cgroup_forget(struct task *task);          // now it is
// The whole process; its memory, retained, is for cgroup_mem_move(), without locks.
struct mm;
int cgroup_attach(struct tgroup *process, struct cgroup *to, struct mm **memory);
// Before a thread goes on: not while its group is frozen or has used its time.
void cgroup_pause(void);
void cgroup_freeze(struct cgroup *group, bool on);
bool cgroup_is_paused(void);

// Memory
void cgroup_mem_begin(struct mem *mem, struct mem *of);     // the caller's: a new one, or a copy
void cgroup_mem_end(struct mem *mem);
void cgroup_mem_move(struct mm *mm, struct cgroup *to);  // gives it back
void cgroup_mem_charge(struct mem *mem, long pages);

// The files' side, with cgroup_lock where it changes something
int cgroup_make(struct cgroup *parent, const char *name, struct cgroup **made);
int cgroup_remove(struct cgroup *group);
bool cgroup_may_mix(struct cgroup *group);
void cgroup_kill(struct cgroup *group);         // takes the locks
void cgroup_watch(void);                        // a limit was set, or freeze
void cgroup_limit_cpu(struct cgroup *group, long quota, long period);   // takes the locks
long cgroup_touched(struct cgroup *group);      // pages in memory; takes the locks
void cgroup_cpu_usage(struct cgroup *group, uint64_t *user, uint64_t *system);  // us; with both locks
bool cgroup_is_frozen(struct cgroup *group);
void cgroup_events_changed(struct cgroup *group);   // fs/cgroup.c: what cgroup.events says

struct cgroup_ns {
    struct ns ns;
    struct cgroup *root;
};
// The path of `group` seen from `root`; "/.." where it is not below it.
extern const struct fs_ops cgroupfs;
struct cgroup *cgroup_of_fd(fd_t f);   // a folder of cgroup2 that the caller may move into; retained, or an error
int cgroup_path(struct cgroup *group, struct cgroup *root, char *buf, size_t size);

#endif
