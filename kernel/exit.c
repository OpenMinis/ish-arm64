#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if __APPLE__
#include <malloc/malloc.h>
#endif
#include "fs/vsock.h"
#include "fs/path.h"
#include "util/timer.h"
#include "kernel/calls.h"
#include "kernel/ns.h"
#include "kernel/diag.h"
#include "kernel/pmu.h"
#include "kernel/sctimes.h"
#include "emu/tlb.h"
#include "kernel/mm.h"
#include "kernel/futex.h"
#include "kernel/ptrace.h"
#include "kernel/hvf.h"
#include "fs/fd.h"
#include "fs/tty.h"
#include "kernel/cgroup.h"
#include "platform/platform.h"
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
#endif

static void halt_system(int status);

// Weak default: overridden by main.c in CLI builds.
// In iOS/Xcode builds where main.c is not linked into libish.a,
// this no-op prevents an undefined symbol error.
__attribute__((weak)) void restore_termios(void) {}

static bool exit_tgroup(struct task *task) {
    struct tgroup *group = task->group;
    list_remove(&task->group_links);
    bool group_dead = list_empty(&group->threads);
    if (group_dead) {
        // don't need to lock the group since the only pointers to it come from:
        // - other threads' current->group, but there are none left thanks to that list_empty call
        // - locking pids_lock first, which do_exit did
        if (group->itimer)
            timer_free(group->itimer);
        // [FIX-261031-04] POSIX timers are not freed here (their threads keep
        // firing into this group after it is freed - left for a later fix);
        // count them, and mark their slots gone so such a fire is recorded.
        ish_diag_timer_leak(group);

        // What a session leader left in front of its terminal gets SIGHUP, and
        // the terminal is free for another session.
        if (group->sid == group->leader->pid)
            tty_leader_exits(group);

        // The group will be removed from its group and session by reap_if_zombie,
        // because fish tries to set the pgid to that of an exited but not reaped
        // task.
        // https://github.com/Microsoft/WSL/issues/2786
    } else if (group->itimer != NULL) {
        // [FIX-261120-04] The interval timer signals the thread that called
        // setitimer. That thread going first, with the process living on,
        // left the timer firing into this task after it was freed. Hand it
        // to a thread that stays (SIGALRM is a process signal: any will do).
        struct task *heir = NULL, *other;
        list_for_each_entry(&group->threads, other, group_links) {
            if (heir == NULL || (heir->exiting && !other->exiting))
                heir = other;
        }
        timer_retarget(group->itimer, task, heir);
    }
    return group_dead;
}

void (*exit_hook)(struct task *task, int code) = NULL;
void (*halt_hook)(void) = NULL;

static struct task *find_new_parent(struct task *task) {
    struct task *new_parent;
    list_for_each_entry(&task->group->threads, new_parent, group_links) {
        if (!new_parent->exiting)
            return new_parent;
    }
    return pid_ns_init_of(task);
}

static void waitid_decode_status(struct siginfo_ *info);

// As mm in do_exit: detached under general_lock, released outside it.
// /proc/<pid>/fd readers take general_lock to read task->files and their
// own reference; released with no lock they read a freed or NULL table
// (a host SIGSEGV in proc_pid_fds_readdir, 1 run in 6 of `claude -p`,
// which scans /proc/self/fd while its children exit). Not pids_lock:
// do_exit_group holds that while it waits for us to get through here.
void task_release_files(struct task *task) {
    lock(&task->general_lock);
    struct fdtable *files = task->files;
    struct fs_info *fs = task->fs;
    struct nsproxy *ns = task->nsproxy;
    bool orphaned = task->files_orphaned;
    task->files = NULL;
    task->fs = NULL;
    task->nsproxy = NULL;
    task->files_orphaned = false;
    unlock(&task->general_lock);
    if (files != NULL)
        (orphaned ? fdtable_release_orphan : fdtable_release)(files);
    if (fs != NULL)
        fs_info_release(fs);
    if (ns != NULL)
        nsproxy_release(ns);
}

noreturn void do_exit(int status) {
    if (current && sctimes_enabled())
        sctimes_task_exit(current);
#ifdef GUEST_X86_64
    tlb_stats_exit();
#endif
    /* pid 1 dumps to stderr (the original behaviour). With ISH_PC_HIST_DIR set,
     * EVERY exiting process also dumps its own per-pid histogram file, so a
     * fork'd chain (pip wheel-build subprocesses) is captured whole. */
    extern void dump_pc_hist(void);
    extern void dump_pc_trace(void);
    extern char *getenv(const char *);
    if (current && (current->pid == 1 || getenv("ISH_PC_HIST_DIR"))) {
        dump_pc_hist();
        if (current->pid == 1) dump_pc_trace();
    }
    { extern void dump_wx_stats(void);
      static int wx_dumped = 0;
      if (!wx_dumped && current && current->pid == 1) { wx_dumped = 1; dump_wx_stats(); } }
#if defined(ISH_XJIT) && defined(GUEST_X86_64)
    // a guest process ending: more are coming, the translation cache pays off
    if (current && current->pid != 1) {
        extern void xjit_process_exited(void);
        xjit_process_exited();
    }
#endif
    // If this thread was already marked as leaked by the safety valve,
    // the group leader has finished exiting and the group struct may be
    // freed. Don't touch any shared state — just kill the host thread.
    if (current->exiting) {
        // The mm it was left with is given back in task_run_tlb_cleanup.
        if (!current->mm_release_deferred)
            current = NULL;
        pthread_exit(NULL);
    }
    // [T-ish-exit-valve-progress] From here on this thread is leaving; tell
    // do_exit_group's safety valve not to give up on it while it waits for
    // pids_lock below.
    atomic_store(&current->exit_started, true);

    // Block SIGSEGV during exit to prevent cosmetic crashes from host
    // pthread stack unwinding (especially with many threads exiting at once).
    if (current->group->doing_group_exit) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGSEGV);
        sigaddset(&set, SIGBUS);
        pthread_sigmask(SIG_BLOCK, &set, NULL);
    }

    // has to happen before mm_release
    addr_t clear_tid = current->clear_tid;
    if (clear_tid) {
        pid_t_ zero = 0;
        if (user_put(clear_tid, zero) == 0)
            futex_wake(clear_tid, 1);
    }

    // release all our resources (may already be NULL if force-released by do_exit_group)
    //
    // [T-ish-exit-mm-general-lock] general_lock protects task->mm/task->mem
    // against procfs: /proc/<pid>/{cmdline,environ,stat,statm,maps,mem} take
    // general_lock, check task->mm, then read through task->mem holding only
    // mem->lock as a READER. exec already swaps the mm under general_lock for
    // exactly this reason (exec.c: "otherwise procfs might read the pointer
    // before it's released and then try to lock it after it's released");
    // do_exit did not, and never cleared task->mem at all. So a `ps` reading
    // our entry could take mem->lock the instant mem_destroy unlocked it —
    // pthread_rwlock_destroy returns EBUSY and wrlock_destroy traps (the
    // mem_destroy+352 `brk #1` caught on device 2026-09-19) — or touch the
    // freed mem (EXC_BAD_ACCESS at 0x38 = offsetof(struct mem, lock)). Both
    // reproduce natively in under a second with a fork storm plus concurrent
    // /proc readers (tests/regress/regress_proc_exit_race.sh).
    //
    // Publish "no memory" under general_lock FIRST, then destroy OUTSIDE it: a
    // reader that got in before us holds general_lock for its whole read, so
    // we cannot reach the destroy until it is done; a reader that comes after
    // sees NULL and returns ESRCH-ish. Never destroy under general_lock —
    // mem_destroy closes fds and may take other locks.
    clock_t_ exit_maxrss = current->mem != NULL ? mem_maxrss_kb(current->mem) : 0;   // ru_maxrss, before it goes
    if (current->mm != NULL) {
        lock(&current->general_lock);
        struct mm *mm = current->mm;
        current->mm = NULL;
        current->mem = NULL;
        unlock(&current->general_lock);
#ifdef GUEST_64BIT
        // Not with the TLB, after the parent was told: what is mapped would be
        // in use until then (umount after waitpid: EBUSY).
        tlb_leave();
#endif
        mm_release_from(mm, "do_exit");
        // [T-ish-mm-leak-refcount-handoff] We just released it, so the pthread
        // cleanup handler must NOT release again.
        current->mm_release_deferred = false;
    }
    task_release_files(current);
    // Close per-thread futex wakeup pipe
    if (current->futex_pipe[0] != -1) {
        close(current->futex_pipe[0]);
        current->futex_pipe[0] = -1;
    }
    if (current->futex_pipe[1] != -1) {
        close(current->futex_pipe[1]);
        current->futex_pipe[1] = -1;
    }
#ifdef _WIN32
    if (current->futex_wake != NULL) {
        px_wake_free(current->futex_wake);
        current->futex_wake = NULL;
    }
#endif

    // sighand must be released below so it can be protected by pids_lock
    // since it can be accessed by other threads

    // save things that our parent might be interested in
    current->exit_code = status; // FIXME locking

    // the actual freeing needs pids_lock
    lock(&pids_lock);
    current->exiting = true;
    // together with `exiting`, or rusage_get_group() counts this thread twice
    struct rusage_ rusage = rusage_get_current();
    rusage.maxrss = exit_maxrss;
    lock(&current->group->lock);
    rusage_add(&current->group->rusage, &rusage);
    struct rusage_ group_rusage = current->group->rusage;
    unlock(&current->group->lock);
    cgroup_exit(current);
    // release the sighand (may already be NULL if another thread in the group
    // exited concurrently and released it, e.g. after safety-valve SIGUSR1)
    // [FIX-261120-04] A sender without pids_lock (a timer thread) may be
    // adding to the queue under the sighand's lock right now: empty the slot
    // first, so a later sender sees it gone, then empty the queue under that
    // lock. pids_lock -> sighand->lock is the order kill and /proc already
    // use. An exit that starts while this very thread holds the lock (the
    // owner field is only ever set to the locking thread) does not wait for
    // itself; it frees as it always did.
    struct sighand *exit_sighand = task_sighand_detach(current);
    bool exit_sighand_locked = exit_sighand != NULL &&
        !pthread_equal(exit_sighand->lock.owner, pthread_self());
    if (exit_sighand_locked)
        lock(&exit_sighand->lock);
    struct sigqueue *sigqueue, *sigqueue_tmp;
    list_for_each_entry_safe(&current->queue, sigqueue, sigqueue_tmp, queue) {
        list_remove(&sigqueue->queue);
        free(sigqueue);
    }
    if (exit_sighand_locked)
        unlock(&exit_sighand->lock);
    if (exit_sighand != NULL)
        sighand_release(exit_sighand);
    struct task *leader = current->group->leader;

    // The last thread of a namespace's first process: all others end now.
    if (list_size(&current->group->threads) == 1 && pid_ns_is_init(current))
        pid_ns_end();

    // reparent children
    struct task *new_parent = find_new_parent(current);
    struct task *child, *tmp;
    list_for_each_entry_safe(&current->children, child, tmp, siblings) {
        child->parent = new_parent;
        list_remove(&child->siblings);
        list_add(&new_parent->children, &child->siblings);
        // prctl(PR_SET_PDEATHSIG): the child asked to hear of this
        if (child->pdeath_signal != 0 && !child->zombie && !child->exiting)
            send_signal(child, child->pdeath_signal, (struct siginfo_) {.code = SI_USER_});
    }

    if (exit_tgroup(current)) {
        // If already marked zombie by do_exit_group force path, skip
        if (leader->zombie)
            goto skip_zombie_notify;

        // notify parent that we died
        struct task *parent = leader->parent;
        // A process is its leader: the last thread out of init's group need
        // not be init's first thread (java runs main on another thread), and
        // "reparenting" that group to pid 1 made init its own parent, so the
        // system never halted.
        if (parent == NULL && leader->pid != 1) {
            // Non-init process with no parent - try to find one
            // This can happen during reparenting or if parent exited first
            parent = pid_get_task(1); // Reparent to init
            if (parent == leader)
                parent = NULL;
            if (parent != NULL)
                leader->parent = parent;
        }

        if (parent == NULL) {
            // init died
            halt_system(status);
        } else {
            leader->zombie = true;
            notify(&parent->group->child_exit);
            // Wake any pidfd poller waiting on this pid.
            pidfd_notify_exit(leader->pid);
            struct siginfo_ info = {
                .child.pid = leader->pid,
                .child.uid = current->uid,
                .child.status = current->exit_code,
                .child.utime = clock_from_timeval(group_rusage.utime),
                .child.stime = clock_from_timeval(group_rusage.stime),
            };
            // The exit code and CLD_ code, not the raw wait status: script(1)
            // waited for ever for a SIGCHLD that says CLD_EXITED.
            waitid_decode_status(&info);
            if (leader->exit_signal != 0)
                send_signal(parent, leader->exit_signal, info);
        }

        // The process exited, whichever of its threads left last: report it
        // by its leader, as wait() does. pids_lock keeps the leader unreaped.
        if (exit_hook != NULL)
            exit_hook(leader, status);
    skip_zombie_notify: ;
    }

    vfork_notify(current);
    if (current != leader) {
        struct task *self = current;
        current = NULL;  // Clear before destroy to prevent dangling access
        task_destroy(self);
    } else if (!current->mm_release_deferred) {
        // A zombie now: once pids_lock goes, its parent can reap and free it
        // before this thread's exit has run task_run_tlb_cleanup(), which
        // reads current for a deferred mm release - there is none here. (It
        // read freed memory: ish.exe crashed in about 1 of 4 runs of
        // regress_signal_eintr 3e once that cleanup ran on Windows.)
        current = NULL;
    }
    unlock(&pids_lock);

    pthread_exit(NULL);
}

// execve with other threads in the group. Linux ends them before the new
// program replaces anything (de_thread); here they ran on, in the old memory
// but on the fd table and signal handlers the new program was taking over. Go
// switching toolchains is an execve from a process with a dozen threads: one
// of them wrote its netpoll eventfd after the exec had closed it (O_CLOEXEC),
// got EBADF, and the runtime's "netpollBreak write failed" fatal error took
// down the group, the half-exec'd thread included.
//
// The threads are ended the way an exit_group ends them - SIGKILL and
// doing_group_exit, which every wait and every syscall return looks at - with
// exec_task set, so that each leaves alone. Returns 0 when the caller is the
// only thread left, an error if the group is already exiting or exec'ing.
//
// What Linux also does and this does not: the thread keeps its own pid, where
// there it takes over the leader's. getpid() is the tgid either way.
int exec_kill_other_threads(void) {
    struct tgroup *group = current->group;
    struct task *task;
    lock(&pids_lock);
    lock(&group->lock);
    if (group->doing_group_exit) {
        unlock(&group->lock);
        unlock(&pids_lock);
        return _EINTR;   // the syscall return ends this thread
    }
    int others = 0;
    list_for_each_entry(&group->threads, task, group_links) {
        if (task != current)
            others++;
    }
    if (others == 0) {
        unlock(&group->lock);
        unlock(&pids_lock);
        return 0;
    }
    group->exec_task = current;
    group->group_exit_code = 0;
    group->doing_group_exit = true;

    long wait_interval_us = 50;
    long waited_us = 0, kicked_us = -1;
    const long EXEC_KILL_CAP_US = 30 * 1000000L;
    while (true) {
        others = 0;
        list_for_each_entry(&group->threads, task, group_links) {
            if (task == current)
                continue;
            others++;
            // again every 100ms: a kick can land between a thread's check and
            // its wait
            if (kicked_us < 0 || waited_us - kicked_us >= 100000) {
                deliver_signal(task, SIGKILL_, SIGINFO_NIL);
                group->stopped = false;
                notify(&group->stopped_cond);
            }
        }
        if (kicked_us < 0 || waited_us - kicked_us >= 100000)
            kicked_us = waited_us;
        if (others == 0 || waited_us >= EXEC_KILL_CAP_US)
            break;
        unlock(&group->lock);
        unlock(&pids_lock);
        struct timespec ts = {0, wait_interval_us * 1000L};
        nanosleep(&ts, NULL);
        waited_us += wait_interval_us;
        if (wait_interval_us < 10000)
            wait_interval_us *= 2;
        lock(&pids_lock);
        lock(&group->lock);
    }
    if (others != 0)
        printk("execve: pid=%d: %d other thread(s) still there after %lds, going on without them\n",
                current->pid, others, waited_us / 1000000);
    group->doing_group_exit = false;
    group->exec_task = NULL;
    unlock(&group->lock);
    unlock(&pids_lock);
    return 0;
}

noreturn void do_exit_group(int status) {
#ifdef ISH_GADGET_PROFILE
    extern void dump_gadget_profile(void);
    static int dumped = 0;
    if (!dumped && current && current->pid == 1) {
        dumped = 1;
        dump_gadget_profile();
    }
#endif
    /* Per-process PC histogram for cross-subprocess aggregation (pip build). */
    { extern char *getenv(const char *);
      if (current && getenv("ISH_PC_HIST_DIR")) { extern void dump_pc_hist(void); dump_pc_hist(); } }
    /* Stage trace: dump when init exits (covers all forked guest processes). */
    { extern void dump_stage_trace(void);
      static int st_dumped = 0;
      if (!st_dumped && current && current->pid == 1) { st_dumped = 1; dump_stage_trace(); } }
    /* Block execution profile (trace-AOT recording). */
    { extern void dump_block_prof(void);
      static int bp_dumped = 0;
      if (!bp_dumped && current && current->pid == 1) { bp_dumped = 1; dump_block_prof(); } }
#if ISH_MAC_OPT
    /* ISH_PMU: hardware counters of the thread that ran guest pid 1. */
    { static int pmu_dumped = 0;
      if (current && (getenv("ISH_PMU_ALL") || (!pmu_dumped && current->pid == 1))) { pmu_dumped = 1; pmu_report(current->pid, current->comm); } }
#endif
#ifdef ISH_JIT
    { static int jit_reported = 0;
      if (!jit_reported && current && current->pid == 1) { jit_reported = 1; jit_report(); } }
#endif
    // Leaked thread woke up after group already exited — bail silently.
    if (current->exiting) {
        if (!current->mm_release_deferred)
            current = NULL;
        pthread_exit(NULL);
    }
    struct tgroup *group = current->group;
    lock(&pids_lock);
    lock(&group->lock);
    if (group->exec_task != NULL && group->exec_task != current) {
        // killed by a sibling's execve, not by an exit: only this thread goes
        unlock(&group->lock);
        unlock(&pids_lock);
        do_exit(0);
    }
    bool is_group_leader = false;
    if (!group->doing_group_exit) {
        group->doing_group_exit = true;
        group->group_exit_code = status;
        is_group_leader = true;  // First thread to call exit_group
    } else {
        status = group->group_exit_code;
    }

    // kill everyone else in the group
    int thread_count = 0;
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        thread_count++;
        deliver_signal(task, SIGKILL_, SIGINFO_NIL);
        task->group->stopped = false;
        notify(&task->group->stopped_cond);
    }
    (void)is_group_leader;
    ish_diag_add(DIAG_EXIT_GROUPS, 1);   // [FEAT-261027-15]
    ish_diag_event(DIAG_EV_EXIT_GROUP, thread_count, 0);

    // Only the first thread (group leader) waits for others to exit
    // Other threads exit immediately to avoid deadlock
    if (is_group_leader && thread_count > 1) {
        unlock(&group->lock);
        unlock(&pids_lock);

        // Wait for threads to exit (they're DETACHED so we can't join)
        // Poll the thread count until only current thread remains
        int max_wait_ms = 500 + thread_count * 10;  // Scale with thread count
        if (max_wait_ms > 5000) max_wait_ms = 5000;  // Cap at 5s
        // [T-ish-exit-valve-poll-floor] A thread waiting in poll_wait/epoll
        // notices doing_group_exit at the latest on its next bounded host
        // wakeup, which is up to 1 s away (fs/poll.c bounded_timeout) when the
        // SIGUSR1 kick is missed. A budget under that orphans healthy threads:
        // on an iPhone 11 stress run, 12418 of 12447 "stuck" threads the valve
        // leaked went on to exit by themselves - each leak still costing a pid
        // slot (a leaked task is never removed from the pid table) and racing
        // the valve's fdtable_release (sys_epoll_ctl faults on freed members).
        if (max_wait_ms < 1500) max_wait_ms = 1500;
        // Windows line: the adaptive look-again interval below stays.
        // They are usually gone within a millisecond: look again soon at
        // first, then less and less often, up to every 10ms. (Each look 10ms
        // apart, 15.6 on Windows, made every program with threads take some
        // 60-80ms more to exit.)
        long wait_interval_us = 50;
        long waited_us = 0;
        int waited_ms = 0;
        int last_remaining = -1;

        // [T-ish-exit-valve-progress] Threads that have already entered
        // do_exit are not stuck: they leave the group as soon as they get
        // pids_lock, which many processes exiting at once (several agent
        // shells, a Go program's dozen threads each) can keep busy for well
        // over max_wait_ms. Leaking them there - unlinking a thread from its
        // group and freeing its sighand/files while it is mid-do_exit and
        // about to touch both - is what set up the 2026-10-14 pids_lock wedge
        // (an iPhone 11 stress run leaked every thread of every child: "12
        // stuck threads"). So keep waiting while every remaining thread is
        // exiting, up to EXIT_PROGRESS_CAP_MS.
        const int EXIT_PROGRESS_CAP_MS = 30000;
        while (true) {
            lock(&pids_lock);
            lock(&group->lock);

            // Count threads still in the group (excluding current), and how
            // many of them are already on their way out.
            int remaining = 0;
            int exiting_now = 0;
            list_for_each_entry(&group->threads, task, group_links) {
                if (task != current) {
                    remaining++;
                    if (atomic_load(&task->exit_started))
                        exiting_now++;
                }
            }

            unlock(&group->lock);
            unlock(&pids_lock);

            last_remaining = remaining;

            if (remaining == 0) {
                break;
            }
            if (waited_ms >= max_wait_ms &&
                    (exiting_now < remaining || waited_ms >= EXIT_PROGRESS_CAP_MS)) {
                break;
            }

            // Sleep a bit to let threads exit
            struct timespec ts = {0, wait_interval_us * 1000L};
            nanosleep(&ts, NULL);
            waited_us += wait_interval_us;
            waited_ms = (int) (waited_us / 1000);
            if (wait_interval_us < 10000)
                wait_interval_us *= 2;
        }

        // Some thread is still in the group after the wait: either stuck
        // outside do_exit, or still exiting when EXIT_PROGRESS_CAP_MS ran out.
        if (last_remaining > 0) {
            // Threads are stuck in blocking syscalls and won't exit.
            if (ish_exec_trace())
                printk("SAFETY-VALVE[exit]: pid=%d do_exit_group waited %dms, %d threads still stuck → force kill\n",
                       current->pid, waited_ms, last_remaining);

            // Signal stuck threads with SIGUSR1 repeatedly.
            // Don't use pthread_cancel — it can corrupt malloc state if the
            // thread is cancelled inside malloc/free.
            for (int attempt = 0; attempt < 3; attempt++) {
                lock(&pids_lock);
                lock(&group->lock);
                int still_alive = 0;
                list_for_each_entry(&group->threads, task, group_links) {
                    if (task != current && !task->exiting) {
                        still_alive++;
                        cpu_poke(&task->cpu);
#if ISH_HVF
                        hvf_kick(task);
#endif
                        if (task->thread)
                            pthread_kill(task->thread, platform_interrupt_signal());
                    }
                }
                unlock(&group->lock);
                unlock(&pids_lock);
                if (still_alive == 0) break;
                struct timespec ts2 = {0, 50 * 1000000L};  // 50ms
                nanosleep(&ts2, NULL);
            }

            // If threads are truly stuck in uninterruptible host syscalls,
            // we accept the leak rather than risking heap corruption.
            // Mark them as exiting and remove from the thread group list so
            // that exit_tgroup() sees the group as dead and notifies the parent.
            lock(&pids_lock);
            lock(&group->lock);
            int leaked = 0;
            struct task *orphans = NULL;
            struct task *task_tmp;
            list_for_each_entry_safe(&group->threads, task, task_tmp, group_links) {
                // [T-ish-exit-valve-progress] Never orphan a thread that is
                // already inside do_exit unless it outlasted the cap: it is
                // about to touch its group and sighand, which must stay alive.
                if (task != current && !task->exiting &&
                        (!atomic_load(&task->exit_started) || waited_ms >= EXIT_PROGRESS_CAP_MS)) {
                    task->exiting = true;
                    list_remove(&task->group_links);
                    // Release resources so pipes get EOF and memory is freed.
                    struct sighand *stuck_sighand = task_sighand_detach(task);
                    if (stuck_sighand != NULL)
                        sighand_release(stuck_sighand);
                    // [T-ish-mem-uaf-user-write / T-ish-mm-leak-refcount-handoff]
                    // DO NOT mm_release() a stuck thread's mm HERE. This thread
                    // is, by definition, still running inside an uninterruptible
                    // host syscall (e.g. sys_read → user_write blocked on a
                    // pipe) and may still hold mem->lock and be about to
                    // dereference task->mem. Freeing the mm now is a
                    // use-after-free (EXC_BAD_ACCESS at 0x38 = offsetof(struct
                    // mem, lock)). So keep task->mm/task->mem intact for now, but
                    // DEFER the release to this thread's own pthread cleanup
                    // handler (task_run_current), which runs only after the
                    // thread has left the read_wrlock critical section — so it
                    // both avoids the UAF and, unlike the old "accept the leak"
                    // path, actually reclaims the whole guest address space once
                    // the host pthread finally terminates. If the thread instead
                    // unblocks and re-enters do_exit(), that mm_release()s and
                    // clears the flag, so cleanup won't double-free.
                    task->mm_release_deferred = true;
                    // [T-ish-mm-diag] Unconditional (not exec-trace gated): one
                    // line per leaked thread, once — the flag above is set once.
                    printk("[iSH][SAFETY-VALVE] tid=%d (group pid=%d) marked mm_release_deferred, mm=%p refcount=%u\n",
                           task->pid, current->pid, (void *) task->mm,
                           task->mm ? (unsigned) task->mm->refcount : 0u);
                    leaked++;
                    task->files_next_orphan = orphans;
                    orphans = task;
                }
            }
            unlock(&group->lock);
            // Their files and fs likewise: one woke up in path_normalize() and
            // locked the fs that had been taken from it, which was the end of
            // all of iSH. (Not with group->lock: /proc readers take it inside
            // general_lock. pids_lock keeps the tasks.)
            for (task = orphans; task != NULL; task = task->files_next_orphan) {
                lock(&task->general_lock);
                if (task->files != NULL) {
                    fdtable_orphan(task->files);
                    task->files_orphaned = true;
                }
                unlock(&task->general_lock);
            }
            unlock(&pids_lock);
            // [T-ish-mm-diag] Unconditional: do_exit_group runs once per
            // process, so this is at most one line per exiting process.
            if (leaked > 0) {
                printk("[iSH][SAFETY-VALVE] pid=%d leaked %d stuck threads, mm_release deferred\n",
                       current->pid, leaked);
                ish_diag_add(DIAG_VALVE_LEAKED, (uint64_t) leaked);   // [FEAT-261027-15]
                ish_diag_event(DIAG_EV_VALVE_LEAK, leaked, 0);
            }
        } else {

            // [T-ish-exit-no-fixed-delay] No sleep here. What the threads have
            // left once out of the group - pthread_exit, the key destructors
            // of task.c and vm.c - touches nothing of the group's (Windows
            // dropped its sleep for that reason first). The 50 ms it was made
            // every program with threads take that much longer to exit, and a
            // build runs hundreds of them: `sb version` took 64 ms from its
            // output to its exit, go build of sing-box paid it per package.
#if __APPLE__
            // Hand the malloc zones' free pages back to the system, but at most
            // every 2 s: all guest processes share this host process's zones,
            // and a busy build exits several processes a second.
            static _Atomic uint64_t last_relief_ns;
            struct timespec now_ts;
            clock_gettime(CLOCK_MONOTONIC, &now_ts);
            uint64_t now_ns = (uint64_t) now_ts.tv_sec * 1000000000ull + (uint64_t) now_ts.tv_nsec;
            uint64_t last = atomic_load(&last_relief_ns);
            if (now_ns - last >= 2000000000ull &&
                    atomic_compare_exchange_strong(&last_relief_ns, &last, now_ns))
                malloc_zone_pressure_relief(NULL, 0);
#endif
        }

        lock(&pids_lock);
        lock(&group->lock);
    }

    unlock(&group->lock);
    unlock(&pids_lock);

    do_exit(status);
}

// always called from init process
static int halt_count_tasks(void) {
    int n = 0;
    for (int i = 2; i < MAX_PID; i++) {
        struct task *task = pid_get_task(i);
        if (task != NULL && task != current)
            n++;
    }
    return n;
}

// always called from init process, by do_exit with pids_lock held
static void halt_system(int status) {
#ifdef _WIN32
    px_boot_mark("halt");
#endif
    for (int state = 0; state < 3; state++) {
        int tasks_found = 0;
        for (int i = 2; i < MAX_PID; i++) {
            struct task *task = pid_get_task(i);
            // the caller can be another thread of init (see do_exit): not a
            // task to be killed, and pthread_kill(SIGTERM) on itself would
            // take the whole host process down with status 143
            if (task == current)
                continue;
            if (task != NULL) {
                tasks_found++;
                switch (state) {
                case 0:
                    deliver_signal(task, SIGTERM_, SIGINFO_NIL);
                    break;
                case 1:
                    deliver_signal(task, SIGKILL_, SIGINFO_NIL);
                    break;
                case 2:
                    pthread_kill(task->thread, SIGTERM);
                }
            }
        }
        if (tasks_found == 0 || state == 2)
            break;
        // Give them up to a second to exit. Wait without pids_lock: exiting
        // takes it, so holding it here - as this used to, through a whole
        // sleep(1) per state - kept every task signalled above from
        // finishing its exit, and a process that happened to be exiting when
        // init did (an officecli resident just closed) reached state 2, whose
        // host SIGTERM ended iSH with status 143 before the unmount below.
        for (int waited = 0; waited < 1000 && tasks_found != 0; waited += 10) {
            unlock(&pids_lock);
            struct timespec ts = {0, 10 * 1000000L};
            nanosleep(&ts, NULL);
            lock(&pids_lock);
            tasks_found = halt_count_tasks();
        }
        if (tasks_found == 0)
            break;
    }

    // unmount all filesystems
    lock(&mounts_lock);
    umount_all();
    unlock(&mounts_lock);
    vsock_forget(NULL);
#ifdef _WIN32
    px_boot_mark("unmounted");
#endif

    // Restore host terminal settings before exiting.
    // _exit() does not call atexit handlers, so we must do this explicitly.
    extern void restore_termios(void);
    restore_termios();
    extern void dump_pc_hist(void);
    dump_pc_hist();
    extern void dump_wx_stats(void);
    dump_wx_stats();
#ifdef ISH_XJIT
    extern void xjit_dump_stats(void);
    xjit_dump_stats();
#endif
#if ISH_HOST_VM
    extern void vm_dump_stats(void);
    vm_dump_stats();
#endif
    if (getenv("ISH_XJIT_STATS") != NULL) {
        uint64_t dc[2], pc[6];
        dentry_cache_stats(dc);
        path_cache_stats(pc);
        fprintf(stderr, "[path] components: %llu hits, %llu misses; whole paths: %llu hits, %llu misses\n",
                (unsigned long long) dc[0], (unsigned long long) dc[1], (unsigned long long) pc[0],
                (unsigned long long) (pc[1] + pc[2] + pc[3] + pc[4]));
        extern void meta_cache_stats(uint64_t out[5]);
        uint64_t mc[5];
        meta_cache_stats(mc);
        fprintf(stderr, "[meta] %llu hits, %llu misses; %llu writes, made stale %llu times by others\n",
                (unsigned long long) mc[0], (unsigned long long) mc[1], (unsigned long long) mc[2],
                (unsigned long long) mc[3]);
#ifdef _WIN32
        extern void px_fc_stats(uint64_t out[4]);
        uint64_t fc[4];
        px_fc_stats(fc);
        fprintf(stderr, "[fcache] %llu opens from it, %llu stale; %llu files kept, %llu KB\n",
                (unsigned long long) fc[0], (unsigned long long) fc[1], (unsigned long long) fc[2],
                (unsigned long long) fc[3] >> 10);
#endif
    }

    if (halt_hook != NULL)
        halt_hook();

    // Force exit the entire host process. Orphaned guest threads
    // (stuck in JIT loops after do_exit_group force cleanup) keep
    // the host process alive indefinitely. _exit is safe here since
    // init dying means we're shutting down completely. Report init's status
    // the way exit_hook would have (it never runs for init: we don't return).
#ifdef _WIN32
    px_boot_mark("exit");
#endif
    if (status & 0xff)
        _exit(128 + (status & 0xff));
    _exit((status >> 8) & 0xff);
}

dword_t sys_exit(dword_t status) {
    STRACE("exit(%d)\n", status);
    do_exit(status << 8);
}

dword_t sys_exit_group(dword_t status) {
    STRACE("exit_group(%d)\n", status);
    do_exit_group(status << 8);
}

#define WUNTRACED_ (1 << 1)
#define WCONTINUED_ (1 << 3)
#define WNOWAIT_ (1 << 24)

#define P_PID_ 1
#define P_PGID_ 2

// returns false if the task cannot be reaped and true if the task was reaped
static bool reap_if_zombie(struct task *task, struct siginfo_ *info_out, struct rusage_ *rusage_out, int options) {
    if (!task->zombie)
        return false;
    lock(&task->group->lock);

    dword_t exit_code = task->exit_code;
    if (task->group->doing_group_exit)
        exit_code = task->group->group_exit_code;
    info_out->child.status = exit_code;

    // As on Linux, the usage reported for the child includes what it reaped
    // from its own children (wait_task_zombie reads RUSAGE_BOTH): `time sh -c
    // "node ..."` showed user 0.00 sys 0.00 for everything sh had waited for.
    struct rusage_ rusage = task->group->rusage;
    rusage_add(&rusage, &task->group->children_rusage);
    if (!(options & WNOWAIT_)) {
        lock(&current->group->lock);
        rusage_add(&current->group->children_rusage, &rusage);
        unlock(&current->group->lock);
    }
    if (rusage_out != NULL)
        *rusage_out = rusage;

    unlock(&task->group->lock);

    // WNOWAIT means don't destroy the child, instead leave it so it could be waited for again.
    if (options & WNOWAIT_)
        return true;

    if (ish_exec_trace()) {
        printk("REAP[reaper=%d]: pid=%d exit=0x%x comm=%.16s\n",
               current->pid, task->pid, (unsigned)exit_code, task->comm);
    }

    // tear down group
    cond_destroy(&task->group->child_exit);
    task_leave_session(task);
    list_remove(&task->group->pgroup);
    const dword_t pgid = task->group->pgid, sid = task->group->sid;
    ish_diag_group_gone(task->group);   // [FEAT-261027-15]
    // [FIX-261114-33] Not freed here: see tgroup_retire. Read the pid before
    // task_destroy zeroes the task.
    tgroup_retire(task->group, task->pid);
    atomic_fetch_sub_explicit(&ish_live_guest_procs, 1, memory_order_relaxed);   // [T-ish-freeze-watch]

    task_destroy(task);
    pid_check(pgid);
    pid_check(sid);
    return true;
}

static bool notify_if_stopped(struct task *task, struct siginfo_ *info_out) {
    lock(&task->group->lock);
    bool stopped = task->group->stopped;
    unlock(&task->group->lock);
    if (!stopped || task->group->group_exit_code == 0)
        return false;
    dword_t exit_code = task->group->group_exit_code;
    task->group->group_exit_code = 0;
    info_out->child.status = exit_code;
    return true;
}

static bool reap_if_needed(struct task *task, struct siginfo_ *info_out, struct rusage_ *rusage_out, int options) {
    assert(task_is_leader(task));
    if ((options & WUNTRACED_ && notify_if_stopped(task, info_out)) ||
        (options & WEXITED_ && reap_if_zombie(task, info_out, rusage_out, options))) {
        info_out->sig = SIGCHLD_;
        return true;
    }
    lock(&task->ptrace.lock);
    if (task->ptrace.stopped && task->ptrace.signal) {
        // I had this code here because it made something work, but it's now
        // making GDB think we support events (we don't). I can't remember what
        // it fixed but until then commenting it out for now.
        info_out->child.status = /* task->ptrace.trap_event << 16 |*/ task->ptrace.signal << 8 | 0x7f;
        task->ptrace.signal = 0;
        unlock(&task->ptrace.lock);
        return true;
    }
    unlock(&task->ptrace.lock);
    return false;
}

void pid_ns_end(void) {
    struct pid_ns *ns = current->pid_ns;
    ns->dead = true;
    // Ten seconds at the most: a thread that is stuck in a call of the host's
    // may be left behind (do_exit_group).
    for (int round = 0; round < 200; round++) {
        bool any = false;
        for (pid_t_ nr = 1; nr <= MAX_PID; nr++) {
            struct task *task = ns->ids[nr] != 0 ? pid_get_task_zombie(ns->ids[nr]) : NULL;
            if (task == NULL || task->group == current->group || !task_is_leader(task))
                continue;
            if (task->zombie) {
                if (task->parent != NULL && task->parent->group == current->group) {
                    struct siginfo_ info;
                    reap_if_zombie(task, &info, NULL, 0);
                } else if (task->parent != NULL && task->parent->pid_ns != NULL && pid_ns_is_in(task->parent->pid_ns, ns)) {
                    any = true;     // its parent ends, too, and leaves it to us
                }
                continue;
            }
            any = true;
            if (round % 20 == 0)
                send_process_signal_locked(task->group, SIGKILL_, SIGINFO_NIL);
        }
        if (!any)
            break;
        struct timespec wait = {0, 50 * 1000000};
        wait_for_ignore_signals(&current->group->child_exit, &pids_lock, &wait);
    }
}

int do_wait(int idtype, pid_t_ id, struct siginfo_ *info, struct rusage_ *rusage, int options) {
    if (idtype != P_ALL_ && idtype != P_PID_ && idtype != P_PGID_)
        return _EINVAL;
    if (options & ~(WNOHANG_|WUNTRACED_|WEXITED_|WCONTINUED_|WNOWAIT_|__WALL_))
        return _EINVAL;

    lock(&pids_lock);
    if (idtype == P_PGID_ && id == 0)
        id = current->group->pgid;
    else if (idtype != P_ALL_ && (id = pid_from(id)) == 0) {
        unlock(&pids_lock);
        return _ECHILD;
    }
    int err;
    bool got_signal = false;
    // [T-ish-waitpid-backoff] Seconds to wait on the next fruitless expiry.
    // Local, so each waiter backs off independently.
    time_t wait_backoff_s = 1;
    static const time_t WAIT_BACKOFF_MAX_S = 4;

retry:
    ;
    if (idtype != P_PID_) {
        // look for a zombie child
        bool no_children = true;
        struct task *parent;
        list_for_each_entry(&current->group->threads, parent, group_links) {
            struct task *task;
            list_for_each_entry(&parent->children, task, siblings) {
                if (!task_is_leader(task))
                    continue;
                if (idtype == P_PGID_ && task->group->pgid != id)
                    continue;
                no_children = false;
                info->child.pid = pid_nr(task->pid);
                // Must be read before reap_if_needed: reaping runs
                // task_destroy, which memsets the task struct.
                info->child.uid = uid_nr(task->uid);
                if (reap_if_needed(task, info, rusage, options))
                    goto found_something;
            }
        }
        if (no_children) {
            err = _ECHILD;
            goto error;
        }
    } else {
        // check if this child is a zombie
        struct task *task = pid_get_task_zombie(id);
        err = _ECHILD;
        if (task == NULL || task->parent == NULL || task->parent->group != current->group)
            goto error;
        task = task->group->leader;
        info->child.pid = pid_nr(id);
        info->child.uid = uid_nr(task->uid);
        if (reap_if_needed(task, info, rusage, options))
            goto found_something;
    }

    // WNOHANG leaves the info in an implementation-defined state. set the pid
    // to 0 so wait4 can pass that along correctly. Clear uid alongside it so a
    // "no child ready" result doesn't report the uid of a candidate we scanned.
    info->child.pid = 0;
    info->child.uid = 0;
    if (options & WNOHANG_) {
        info->sig = SIGCHLD_;
        goto found_something;
    }

    err = _EINTR;
    if (got_signal)
        goto error;

    // no matching zombie found, wait for one.
    // Use a bounded timeout to work around macOS condvar issues
    // (pthread_cond_wait can block forever under thread contention).
    //
    // [T-ish-waitpid-backoff] The timeout BACKS OFF on consecutive fruitless
    // expiries: 1s, 2s, then 4s. It is a failsafe for a missed wakeup, not
    // the delivery path — a child that exits calls notify() on child_exit
    // (a pthread_cond_broadcast, exit.c), so a normal reap is immediate no
    // matter what this value is. What the timeout costs is lock traffic: the
    // wait re-acquires the GLOBAL pids_lock to return, then `goto retry`
    // rescans the task list under it. A child that hangs without exiting
    // therefore made its parent grab that lock once a second forever.
    //
    // That is what killed the app on 2026-08-23 20:11: a wedged `ssh` idled
    // 520s, its parent took pids_lock ~520 times, and everything else that
    // needs it — fork, exit, SIGINT delivery, and the terminal's mount on the
    // MAIN THREAD — queued behind it until the 10s scene-update watchdog
    // fired. Backing off cuts those 520 acquisitions to ~132.
    //
    // Capped at 4s, deliberately BELOW iOS's 10s watchdog: this timeout is
    // the only thing that detects a genuinely missed wakeup, and a cap at or
    // above the watchdog would let one such miss stall a main-thread waiter
    // long enough to become the very crash this is meant to prevent. Two
    // ticks still fit inside one watchdog budget.
    //
    // Reset to 1s on ANY progress (see below), so a shell reaping a series of
    // children keeps full responsiveness instead of drifting into a slow
    // poll. Only CONSECUTIVE empty expiries back off.
    //
    // The counter is a local, and child_exit is per-tgroup (task.h), so each
    // waiter backs off independently — one process's backoff cannot delay
    // another's reap.
    current->blocking = true;
    {
        struct timespec waitpid_timeout = {.tv_sec = wait_backoff_s, .tv_nsec = 0};
        // wait_for returns _EINTR (signal), _ETIMEDOUT (deadline expired), or
        // 0 (child_exit was signalled). Only a real signal may set got_signal:
        // treating _ETIMEDOUT as one made every wait for a child that ran
        // longer than the timeout fail with EINTR, which broke gcc (cc1 easily
        // exceeds 1s under emulation) and every other fork+wait caller.
        // On _ETIMEDOUT and 0 alike we just fall through to retry, which
        // rescans for a zombie and reaps it if the child has since exited.
        int wait_err = wait_for(&current->group->child_exit, &pids_lock, &waitpid_timeout);
        if (wait_err == _EINTR)
            got_signal = true;
        if (wait_err == _ETIMEDOUT) {
            // Nothing happened — this waiter is polling a child that has not
            // exited. Back off so it stops hammering pids_lock.
            if (wait_backoff_s < WAIT_BACKOFF_MAX_S)
                wait_backoff_s *= 2;
        } else {
            // child_exit fired (or a signal arrived): something changed, so
            // the next wait starts responsive again.
            wait_backoff_s = 1;
        }
    }
    current->blocking = false;
    // [T-ish-leaked-thread-poll] Same hazard as poll_wait: a thread leaked by
    // do_exit_group's safety valve while it slept here would go on to rescan
    // current->group (freed) with pids_lock held. Bail out; `error` unlocks.
    if (task_orphaned(current)) {
        err = _EINTR;
        goto error;
    }
    {
        // Update last_progress_ns: waitpid is actively polling for a child,
        // this is real work (not a stuck thread). Prevents the poll_wait
        // safety valve from killing a parent waiting for a long-running child.
        uint64_t now = coarse_now_ns();
        current->last_unblocked_ns = now;
        atomic_store_explicit(&current->group->last_progress_ns, now,
                              memory_order_relaxed);
    }
    goto retry;

    info->sig = SIGCHLD_;
found_something:
    unlock(&pids_lock);
    return 0;

error:
    unlock(&pids_lock);
    return err;
}

// Convert the raw wait(2) status word that do_wait produces into the
// (si_code, si_status) pair waitid(2) is specified to return. The encodings
// come from the places that write child.status:
//   sys_exit/sys_exit_group  do_exit(status << 8)   -> low byte 0
//   deliver SIGNAL_KILL      do_exit_group(sig)     -> low byte is the signal
//   deliver SIGNAL_STOP      sig << 8 | 0x7f
//   ptrace stop              signal << 8 | 0x7f
// Nothing in iSH sets the 0x80 core-dump bit today, so CLD_DUMPED is
// unreachable in practice; it is handled anyway so this stays correct if
// core dumps are ever implemented.
static void waitid_decode_status(struct siginfo_ *info) {
    dword_t status = info->child.status;
    info->sig = SIGCHLD_;
    if ((status & 0xff) == 0x7f) {
        // stopped: WIFSTOPPED, signal in the high byte
        info->code = CLD_STOPPED_;
        info->child.status = (status >> 8) & 0xff;
    } else if (status == 0xffff) {
        // continued: WIFCONTINUED. Nothing produces this yet (SIGCONT does not
        // set group_exit_code), but decode it so the case is not silently
        // misreported as an exit if WCONTINUED support lands.
        info->code = CLD_CONTINUED_;
        info->child.status = SIGCONT_;
    } else if ((status & 0x7f) != 0) {
        // terminated by a signal: WIFSIGNALED, signal in the low 7 bits
        info->code = (status & 0x80) ? CLD_DUMPED_ : CLD_KILLED_;
        info->child.status = status & 0x7f;
    } else {
        // normal exit: WIFEXITED, exit code in the high byte
        info->code = CLD_EXITED_;
        info->child.status = (status >> 8) & 0xff;
    }
}

dword_t sys_waitid(int_t idtype, pid_t_ id, addr_t info_addr, int_t options) {
    STRACE("waitid(%d, %d, %#x, %#x)", idtype, id, info_addr, options);
    struct siginfo_ info = {};
    int_t res = do_wait(idtype, id, &info, NULL, options);
    if (res < 0 || (res == 0 && info.child.pid == 0))
        return res;
    // do_wait hands back the raw wait(2)-encoded status, which is what wait4
    // wants but not what waitid does: waitid must report the decoded value in
    // si_status and say which kind of event it was in si_code.
    waitid_decode_status(&info);
    if (info_addr != 0 && user_put(info_addr, info))
        return _EFAULT;
    return 0;
}

dword_t sys_wait4(pid_t_ id, addr_t status_addr, dword_t options, addr_t rusage_addr) {
    STRACE("wait4(%d, %#x, %#x, %#x)", id, status_addr, options, rusage_addr);
    if (options & WNOWAIT_)
        return _EINVAL;

    int idtype;
    if (id > 0)
        idtype = P_PID_;
    else if (id == -1)
        idtype = P_ALL_;
    else {
        idtype = P_PGID_;
        id = -id;
    }

    struct siginfo_ info = {.child.pid = 0xbaba};
    struct rusage_ rusage;
    int_t res = do_wait(idtype, id, &info, &rusage, options | WEXITED_);
    if (res < 0 || (res == 0 && info.child.pid == 0))
        return res;
    if (status_addr != 0 && user_put(status_addr, info.child.status))
        return _EFAULT;
    if (rusage_addr != 0 && user_put(rusage_addr, rusage))
        return _EFAULT;
    return info.child.pid;
}

dword_t sys_waitpid(pid_t_ pid, addr_t status_addr, dword_t options) {
    return sys_wait4(pid, status_addr, options, 0);
}
