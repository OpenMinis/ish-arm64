#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include "emu/cpu.h"
#include "kernel/mm.h"
#include "kernel/fs.h"
#include "kernel/signal.h"
#include "kernel/resource.h"
#include "fs/sockrestart.h"
#include "util/list.h"
#include "util/timer.h"
#include "util/sync.h"

// everything here is private to the thread executing this task and needs no
// locking, unless otherwise specified
struct task {
    struct cpu_state cpu;
#if ISH_MAC_OPT
    // + 1: the Hypervisor.framework vCPU running this task (kernel/hvf.c), 0 if none
    _Atomic uint64_t hvf_vcpu;
#endif
    struct mm *mm; // locked by general_lock
    struct mem *mem; // pointer to mm.mem, for convenience
    pthread_t thread;
    uint64_t threadid;

    struct tgroup *group; // immutable
    struct list group_links;
    pid_t_ pid, tgid; // immutable; what a guest gets to see is pid_nr() of them (kernel/ns.h)
    struct pid_ns *pid_ns; // immutable, kept by its struct pid; NULL: the first one
    uid_t_ uid, gid;
    uid_t_ euid, egid;
    uid_t_ suid, sgid;
#define MAX_GROUPS 32
    unsigned ngroups;
    uid_t_ groups[MAX_GROUPS];
    char comm[16] __strncpy_safe; // locked by general_lock
    bool did_exec; // for that one annoying setsid edge case
    bool undumpable; // prctl(PR_SET_DUMPABLE, 0); inherited by fork, cleared by exec
    bool no_new_privs; // prctl(PR_SET_NO_NEW_PRIVS, 1); inherited by fork and exec, never cleared
    bool keepcaps; // prctl(PR_SET_KEEPCAPS): root's permissions outlive setuid; cleared by exec
    bool ns_root; // of its user namespace, whoever it is there: it has just come in; until exec, or until it was 0 and changes that
    bool kept_setid; // they did: may still change its user and groups; until capset or exec
    dword_t dropped_caps; // prctl(PR_CAPBSET_DROP)
    qword_t affinity; // sched_setaffinity, 0 for all CPUs; kept by fork and exec, like nice
    int nice;
    unsigned long long start_ticks; // CLOCK_MONOTONIC at creation, in 1/100 s (/proc/pid/stat starttime)
    int pdeath_signal; // prctl(PR_SET_PDEATHSIG): sent when the parent thread exits; 0 in a new child

    struct fdtable *files;
    struct fs_info *fs;
    // kernel/cgroup.h: its group, NULL: the root; its place there while it lives;
    // the CPU time it had when it came there; and whether it stands still.
    struct cgroup *cgroup;
    struct list cgroup_members;
    uint64_t cgroup_user, cgroup_system, cgroup_looked;
    bool cgroup_paused;
    bool cgroup_still;  // (while a freeze is awaited) in the kernel, without using any time
    bool in_kernel;     // handle_interrupt()
    struct nsproxy *nsproxy; // kernel/ns.h; NULL once it is on its way out

    // locked by sighand->lock
    struct sighand *sighand;
    // sigaltstack() is per thread on Linux, not per sighand: Go gives every
    // thread its own signal stack, and sharing one (the last thread's) made
    // concurrent handlers run on each other's stacks.
    addr_t altstack;
    dword_t altstack_size;
    sigset_t_ blocked;
    sigset_t_ pending;
    sigset_t_ waiting; // if nonzero, an ongoing call to sigtimedwait is waiting on these
    struct list queue;
    cond_t pause; // please don't signal this
    // private
    sigset_t_ saved_mask;
    bool has_saved_mask;

    // Set when thread is in a blocking syscall (futex_wait, poll_wait, etc.)
    // Used for deadlock detection: if all threads are blocking, it's a hang.
    bool blocking;
    // Per-thread pipe for futex_wait wakeup (reused across calls to avoid
    // pipe creation overhead in Go runtime spin loops)
    int futex_pipe[2]; // [0]=read, [1]=write; -1 if not yet created
    void *sctimes;     // ISH_SYSCALL_TIMES (kernel/sctimes.c)
#ifdef PLATFORM_WINDOWS
    // Windows: an event instead (a pipe there is two loopback sockets, and
    // every wait a WSAPoll); NULL if not yet created
    void *futex_wake;
    // The guest snapshot (kernel/state_dump.c): the syscall this task is in
    // (x86_64 guest), its arguments, and since when (GetTickCount64 ms).
    // Written by the task itself at entry and exit, read by the snapshot.
    bool sc_active;
    unsigned sc_nr;
    uint64_t sc_args[6];
    uint64_t sc_since_ms;
#endif
    // Timestamp (CLOCK_MONOTONIC ns) of last time blocking became false.
    // Used by deadlock detector to check how long ALL threads have been stuck.
    uint64_t last_unblocked_ns;

    struct {
        // Locks all ptrace-related things
        lock_t lock;
        cond_t cond;

        bool traced;
        bool stopped;
        int signal;
        struct siginfo_ info;
        int trap_event;
    } ptrace;

    // locked by pids_lock
    struct task *parent;
    struct list children;
    struct list siblings;

    addr_t clear_tid;
    addr_t robust_list;

    // SA_RESTART support: on each syscall entry we snapshot the number and the
    // first arg (x0/ebx), which the return value overwrites. If the syscall is
    // interrupted (returns EINTR) and a signal with SA_RESTART is then
    // delivered, receive_signals rewinds PC to the syscall instruction and
    // restores the original first arg so the syscall re-executes — matching
    // Linux. Without it, JSC's SIGPWR-based GC safepoint handshake (which
    // registers SA_RESTART) livelocks on a futex that keeps returning EINTR.
    unsigned syscall_restart_num;
    uint64_t syscall_restart_arg0;
    uint64_t syscall_restart_pc; // cpu.pc at syscall entry (== svc_addr+4); the
                                 // SA_RESTART rewind only fires when cpu.pc still
                                 // equals this, so a stale syscall_restartable
                                 // flag can't corrupt PC on a later interrupt.
    bool syscall_restartable; // this syscall returned EINTR and may restart

    // locked by pids_lock
    dword_t exit_code;
    bool zombie;
    bool exiting;
    // [T-ish-mm-leak-refcount-handoff] Set by the do_exit_group safety valve
    // when it orphans a thread stuck in an uninterruptible host syscall: the
    // valve can't mm_release() now (the thread may still hold mem->lock inside
    // user_write → UAF, see T-ish-mem-uaf-user-write), so it hands the release
    // off to this thread's own pthread cleanup handler, which runs only after
    // the thread has left the read_wrlock critical section. Prevents the mm
    // (whole guest address space) from leaking forever when the thread never
    // re-enters do_exit(). Cleared once released so it never double-frees.
    bool mm_release_deferred;
    // Set with it, under general_lock: files is an orphan's (fdtable_orphan),
    // and this thread releases it and fs itself, as it may still use both.
    bool files_orphaned;
    struct task *files_next_orphan;   // do_exit_group's list of them
    // The leaked thread frees this struct itself: it outlives its reaping (task_destroy).
    bool thread_frees;
    // [T-ish-exit-valve-progress] Set by the thread itself on entering
    // do_exit, before it queues for pids_lock. do_exit_group's safety valve
    // reads it to tell a thread that is already exiting (merely waiting its
    // turn for the lock) from one stuck elsewhere.
    _Atomic bool exit_started;

    // this structure is allocated on the stack of the parent's clone() call
    struct vfork_info {
        bool done;
        cond_t cond;
        lock_t lock;
    } *vfork;
    int exit_signal;

    // lock for anything that needs locking but is not covered by some other lock
    // specifically: comm, mm
    lock_t general_lock;

    // [T-ish-fork-rate] How hard THIS task has been forking lately: an
    // exponentially weighted forks-per-second with a 1 s time constant, only
    // ever touched by the task itself inside sys_clone. A fresh shell doing a
    // handful of forks (a tool call) stays "light" and bypasses the global
    // fork-rate governor; the looping shells of a fork storm do not.
    uint64_t fork_rate_last_ns;
    double fork_rate_ewma;

    struct task_sockrestart sockrestart;

    // Native offload: when is_native_proxy is true, this task is waiting
    // for a host-native process instead of running emulated code.
    pid_t native_pid;
    bool is_native_proxy;

    // [T-ish-offload-signal-forward] Set while this task is executing an
    // IN-PROCESS offload handler (native_offload_add_handler). Distinct from
    // is_native_proxy, which covers only the posix_spawn shape: a handler runs
    // on this very thread with no host pid, so a signal can't be forwarded with
    // kill() — it has to go through the handler's abort callback instead.
    // Points into the static offload registry, which lives for the process
    // lifetime, so it never dangles. NULL when not in a handler.
    void *native_offload_entry;

    // current condition/lock, so it can be notified in case of a signal
    cond_t *waiting_cond;
    lock_t *waiting_lock;
    lock_t waiting_cond_lock;

    // [T-netfs-host-call] Id of the netfs host call this task is blocked in,
    // 0 when none. Written by the task's own thread around the call (fs/netfs.c),
    // read by the signalling thread to cancel it on a fatal signal. Last in the
    // struct so no existing field moves.
    _Atomic uint64_t netfs_call;

    // `thread` is this task's: until its thread runs, it is a copy of the
    // parent's
    _Atomic bool thread_running;

    // /proc/<pid>/io (fs/proc/pid.c): calls to and bytes through the read
    // and write syscalls (kernel/fs.c, the fast paths in kernel/calls.c),
    // counted by the task's own thread; a reader may see a torn sum.
    uint64_t io_rchar, io_wchar, io_syscr, io_syscw;
};

// current will always give the process that is currently executing
// if I have to stop using __thread, current will become a macro
extern __thread struct task *current;

static inline void task_set_mm(struct task *task, struct mm *mm) {
    task->mm = mm;
    task->mem = &task->mm->mem;
    task->cpu.mmu = &task->mem->mmu;
}

// Creates a new process, initializes most fields from the parent. Specify
// parent as NULL to create the init process. Returns NULL if out of memory.
// Ends with an underscore because there's a mach function by the same name
struct task *task_create_(struct task *parent);
// Removes the process from the process table and frees it. Must be called with pids_lock.
void task_destroy(struct task *task);
// [FIX-261114-33] Give up a reaped thread group. It is freed later (kernel/retire.h),
// so a thread that still holds it does not write into freed memory.
// pids_lock must be held.
void tgroup_retire(struct tgroup *group, pid_t_ pid);

// misc
void vfork_notify(struct task *task);
pid_t_ task_setsid(struct task *task);
void task_leave_session(struct task *task);

struct posix_timer {
    struct timer *timer;
    int_t timer_id;
    struct tgroup *tgroup;
    pid_t_ thread_pid;
    int_t signal;
    union sigval_ sig_value;
    _Atomic int_t overrun;      // what the last time that it went off left out
    // [FIX-261031-04] Diagnostics only (kernel/diag.h): DIAG_TIMER_MAGIC from
    // timer_create until timer_delete or the group's death, and the order of
    // creation, so a fire on a timer that is gone can be told apart.
    uint32_t magic;
    uint32_t seq;
};

// struct thread_group is way too long to type comfortably
struct tgroup {
    struct list threads; // locked by pids_lock, by majority vote
    bool diag_node; // [FEAT-261027-15] runs node (kernel/diag.c keeps the live count)
    struct task *leader; // immutable
    struct rusage_ rusage;

    int oom_score_adj; // /proc/<pid>/oom_score_adj: kept and inherited, no more

    // locked by pids_lock
    pid_t_ sid, pgid;
    struct list session;
    struct list pgroup;
#ifdef PLATFORM_WINDOWS
    // ish.exe --serve: the command this process descends from, 0 for none.
    // Set on a command's first process and copied by fork; setsid and being
    // reparented to init leave it alone, unlike sid and ppid.
    uint64_t serve_tree;
#endif

    bool stopped;
    cond_t stopped_cond;

    struct tty *tty;
    // Of a session leader whose terminal was hung up: the group that was in
    // front there, for when the leader ends (tty_leader_exits).
    pid_t_ tty_front;
    struct timer *itimer;
#define TIMERS_MAX 16
    struct posix_timer posix_timers[TIMERS_MAX];

    struct rlimit_ limits[RLIMIT_NLIMITS_];

    // From https://twitter.com/tblodt/status/957706819236904960
    // > there are two distinct ways for a p̶r̶o̶c̶e̶s̶s̶ thread group to exit:
    // > 
    // > - each thread calls exit
    // > wait will return the exit code for the group leader
    // > 
    // > - any thread calls exit_group
    // > the SIGNAL_GROUP_EXIT flag will be set and wait will return the status passed to exit_group
    //
    // TODO locking
    bool doing_group_exit;
    // The thread that is in execve and ending the others, when there is one.
    // doing_group_exit is set for as long as it waits, which is what gets
    // them out of whatever they are in; they then leave one by one (do_exit)
    // and the group lives on. Under group->lock.
    struct task *exec_task;
    dword_t group_exit_code;

    struct rusage_ children_rusage;
    cond_t child_exit;

    dword_t personality;

    // Monotonically increasing syscall counter for deadlock detection.
    atomic_uint syscall_count;

    // Timestamp of last real progress (non-blocking syscall completion).
    // Updated atomically. Used by futex/poll safety valves to detect
    // process-wide hangs where all threads are idle.
    _Atomic uint64_t last_progress_ns;

    // Opaque per-thread-group context for host integrations (e.g. fakefs
    // path-translate hook). Inherited verbatim on fork via tgroup_copy().
    // iSH itself never interprets this value; host registers a meaning.
    uint64_t fs_context;

    // for everything in this struct not locked by something else
    lock_t lock;
};

static inline bool task_is_leader(struct task *task) {
    return task->group->leader == task;
}

// [T-ish-leaked-thread-poll] True once do_exit_group's safety valve has given
// up on this thread (it sets `exiting` and unlinks it from the group), or once
// task_destroy has zeroed the struct under it (group == NULL). Such a thread's
// group, sighand and files are gone or about to be freed, so a wait loop that
// wakes up must leave before touching any of them: return to the syscall
// dispatcher, whose post-syscall guard (calls.c) pthread_exits the thread.
// Only valid for `current`: no other thread may be leaked while it runs.
static inline bool task_orphaned(struct task *task) {
    return task->exiting || task->group == NULL;
}

struct pid {
    dword_t id;
    struct task *task;
    struct list session;
    struct list pgroup;
    // In a pid namespace that is not the first: the innermost, retained, and
    // the number in it and in each around it, by their level.
    struct pid_ns *ns;
#define PID_NS_LEVELS 8
    dword_t numbers[PID_NS_LEVELS];
};

// synchronizes obtaining a pointer to a task and freeing that task
extern lock_t pids_lock;
// these functions must be called with pids_lock
struct pid *pid_get(dword_t pid);
// After a process, or a group or session of its number, is gone: it may be free.
void pid_check(dword_t id);
struct task *pid_get_task(dword_t pid);
struct task *pid_get_task_zombie(dword_t id); // don't return null if the task exists as a zombie

#define MAX_PID (1 << 15) // oughta be enough

// [T-ish-cpu-top] Successful fork/clone count (kernel/fork.c), for host diagnostics.
extern _Atomic uint64_t ish_guest_forks;

// [T-ish-freeze-watch] Lock-free progress counters for the host's freeze
// detector (kernel/freeze_watch.h): every completed syscall, and guest
// processes (thread groups) created and not yet reaped. Relaxed atomics only;
// readers must never need a kernel lock to see them.
extern _Atomic uint64_t ish_guest_syscalls;
extern _Atomic int64_t ish_live_guest_procs;

// [T-ish-fork-rate] Global fork-rate governor: a token bucket that every
// non-thread clone() draws from. When it is empty, heavy forkers sleep until
// their token arrives (never denied, only delayed); light forkers (see
// task->fork_rate_ewma) go through. per_sec == 0 turns it off. The host sets
// the rate from thermal state; the CLI reads ISH_FORK_RATE=per_sec[,burst].
void ish_set_fork_rate_limit(unsigned per_sec, unsigned burst);
void ish_fork_rate_stats(uint64_t *throttled, uint64_t *bypassed, uint64_t *sleep_ns);

// TODO document
// Starts the task's thread. Returns 0, or a negative guest errno (_EAGAIN when
// the host is out of thread resources) -- callers must not assume success.
__attribute__((warn_unused_result))
int task_start(struct task *task);
int task_start_first(struct task *task, void (*first)(void *), void *arg);
// lets go of files and fs (the task itself, when it exits)
void task_release_files(struct task *task);
void task_run_current(void);

extern void (*exit_hook)(struct task *task, int code);
// called when init's end has stopped every process and unmounted, just
// before the host process exits
extern void (*halt_hook)(void);

typedef int (*ish_timer_tick_hook_t)(void);
void ish_set_timer_tick_hook(ish_timer_tick_hook_t hook);
bool ish_timer_tick_hook_set(void);

// [fork-guard] Called in sys_clone before a new task is created.
// Return 0 to allow the fork, or a negative errno (e.g. _EAGAIN) to deny it;
// the value is returned to the guest verbatim and no task is created.
// Set with ish_set_fork_guard(); pass NULL to remove. Thread-safe via atomic store.
// The callback runs on the forking thread and must not allocate or take kernel locks.
typedef int (*ish_fork_guard_t)(void);
void ish_set_fork_guard(ish_fork_guard_t guard);

// Root, and so whoever has all rights (there is no other way to have some of
// them here): in the first user namespace, which is over the whole system; or in
// the caller's own. More of it in kernel/ns.h.
bool superuser(void);
bool is_root_here(void);
// Whether a file, or a process, is one that such a root has the say over.
struct statbuf;
bool root_over(const struct statbuf *stat);
bool root_over_task(struct task *task);
// Whether the caller may change how `task` runs (its priority, limits, CPUs).
bool may_change_task(struct task *task);
// Whether it may look into it: memory, environment, files. With pids_lock.
bool may_look_into(struct task *task);
// CAP_SETUID and CAP_SETGID
#define may_setid() (is_root_here() || (current != NULL && current->kept_setid))
bool may_setgroups(void);

// Update the thread name to match the current task, in the format "comm-pid".
// Will ensure that the -pid part always fits, then will fit as much of comm as possible.
void update_thread_name(void);

#endif
