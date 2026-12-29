#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "util/timer.h"
#include "kernel/calls.h"
#include "kernel/pmu.h"
#include "kernel/task.h"
#include "kernel/diag.h"
#include "kernel/retire.h"
#include "kernel/memory.h"
#include "emu/tlb.h"
#include "kernel/hvf.h"
#include "kernel/ns.h"
#include "kernel/cgroup.h"
#include "platform/platform.h"

__thread struct task *current;

static struct pid pids[MAX_PID + 1] = {};
lock_t pids_lock = LOCK_INITIALIZER;

static bool pid_empty(struct pid *pid) {
    return pid->task == NULL && list_empty(&pid->session) && list_empty(&pid->pgroup);
}

struct pid *pid_get(dword_t id) {
    if (id >= sizeof(pids)/sizeof(pids[0]))
        return NULL;
    struct pid *pid = &pids[id];
    if (pid_empty(pid))
        return NULL;
    return pid;
}

void pid_check(dword_t id) {
    if (id <= MAX_PID && pids[id].ns != NULL && pid_empty(&pids[id]))
        pid_ns_leave(&pids[id]);
}

struct task *pid_get_task_zombie(dword_t id) {
    struct pid *pid = pid_get(id);
    if (pid == NULL)
        return NULL;
    struct task *task = pid->task;
    return task;
}

struct task *pid_get_task(dword_t id) {
    struct task *task = pid_get_task_zombie(id);
    if (task != NULL && task->zombie)
        return NULL;
    return task;
}

struct task *task_create_(struct task *parent) {
    lock(&pids_lock);
    static int cur_pid = 0;
    do {
        cur_pid++;
        if (cur_pid > MAX_PID) cur_pid = 1;
    } while (!pid_empty(&pids[cur_pid]));
    struct pid *pid = &pids[cur_pid];
    pid->id = cur_pid;
    list_init(&pid->session);
    list_init(&pid->pgroup);

    struct task *task = malloc(sizeof(struct task));
    if (task == NULL) {
        // Release pids_lock before bailing out. Returning while still holding
        // it wedged the whole kernel: every later task_create_, pid_get_task
        // and signal delivery blocks on this lock forever, so an allocation
        // failure turned into a total freeze instead of one failed fork.
        // Also roll back the pid slot claimed above, which would otherwise be
        // permanently reserved for a task that was never created.
        pid->id = 0;
        pid->task = NULL;
        unlock(&pids_lock);
        return NULL;
    }
    *task = (struct task) {};
    if (parent != NULL)
        *task = *parent;
    task->pid_ns = NULL;    // (pid_ns_join)
    task->cgroup = NULL;    // (cgroup_fork)
    memset(&task->cgroup_members, 0, sizeof(task->cgroup_members));
    task->thread_running = false;
    task->io_rchar = task->io_wchar = task->io_syscr = task->io_syscw = 0;
#ifdef _WIN32
    // The parent is inside fork(); the child is not (state_dump.c).
    task->sc_active = false;
#endif
    task->pid = pid->id;
    pid->task = task;
    // Copied from the parent above; a new task has not begun exiting.
    atomic_store(&task->exit_started, false);
    // A new child does not inherit PR_SET_PDEATHSIG (fork(2)).
    task->pdeath_signal = 0;
    // Same clock as /proc/uptime: starttime / 100 <= uptime, as on Linux.
    struct timespec born = timespec_now(CLOCK_MONOTONIC);
    task->start_ticks = (unsigned long long) born.tv_sec * 100 + born.tv_nsec / 10000000;

#ifdef GUEST_ARM64
    // Invalidate exclusive monitor after copying parent state.
    // Child must not inherit parent's LDXR reservation, as any context
    // switch or interrupt (including fork/clone) invalidates exclusive state.
    task->cpu.excl_addr = UINT64_MAX;
#endif

    // The poke flag must not be inherited: poked_ptr would alias the parent's
    // _poked byte (cross-task pokes), and a copied _poked=true seeds a
    // permanent one-interrupt-per-block storm in the child.
    task->cpu.poked_ptr = &task->cpu._poked;
    task->cpu._poked = false;
#if defined(GUEST_ARM64)
    task->cpu._in_code = false;
#endif
    cpu_poll_init(&task->cpu);   // its own, not the parent's
#if ISH_MAC_OPT
    task->hvf_vcpu = 0;
#endif

    // Initialize blocking state for deadlock detection.
    task->blocking = false;
    {
        task->last_unblocked_ns = coarse_now_ns();
    }
    list_init(&task->children);
    list_init(&task->siblings);
    if (parent != NULL) {
        task->parent = parent;
        list_add(&parent->children, &task->siblings);
    }
    unlock(&pids_lock);

    task->pending = 0;
    list_init(&task->queue);
    task->clear_tid = 0;
    task->robust_list = 0;
    task->futex_pipe[0] = -1;
    task->futex_pipe[1] = -1;
    task->sctimes = NULL;
#ifdef _WIN32
    task->futex_wake = NULL;
#endif
    task->did_exec = false;
    lock_init(&task->general_lock);

    task->sockrestart = (struct task_sockrestart) {};
    list_init(&task->sockrestart.listen);

    task->waiting_cond = NULL;
    task->waiting_lock = NULL;
    lock_init(&task->waiting_cond_lock);
    cond_init(&task->pause);

    lock_init(&task->ptrace.lock);
    cond_init(&task->ptrace.cond);
    return task;
}

// Deferred-free list for task structs.
// When a task is destroyed, its struct is not immediately freed — instead it's
// placed on this list. The NEXT call to task_destroy will free previously
// deferred structs. This gives leaked/exiting pthreads time to finish accessing
// `current` before the memory is recycled by malloc, preventing use-after-free
// heap corruption.
#define DEFERRED_FREE_MAX 64
static struct task *deferred_free_list[DEFERRED_FREE_MAX];
static int deferred_free_count = 0;
// Must be called with pids_lock held (task_destroy already requires this).
static void flush_deferred_frees(void) {
    for (int i = 0; i < deferred_free_count; i++) {
        free(deferred_free_list[i]);
        deferred_free_list[i] = NULL;
    }
    deferred_free_count = 0;
}

void task_destroy(struct task *task) {
    sockrestart_task_gone(task);
    cpu_poll_release(&task->cpu);
    cgroup_forget(task);
    list_remove(&task->siblings);
    pid_get(task->pid)->task = NULL;
    if (task->pid_ns != NULL && task->pid_ns->init == task)
        task->pid_ns->init = NULL;
    pid_check(task->pid);

    // Flush old deferred frees first — they've had time to quiesce.
    flush_deferred_frees();

    // Zero the struct to poison stale `current` references, then defer the
    // actual free. This way if a leaked pthread is still running, it will
    // hit zeroed fields (NULL group, NULL mem) and crash cleanly rather than
    // silently corrupting a newly-allocated task at the same address.
    // One that the exit valve leaked is known to be running: it still has to
    // give its memory back, whenever it wakes up, and frees the struct itself.
    struct mm *leaked_mm = task->mm_release_deferred ? task->mm : NULL;
    struct mem *leaked_mem = task->mem;     // it may be in the middle of using it
    pid_t_ pid = task->pid;
    memset(task, 0, sizeof(struct task));
    if (leaked_mm != NULL) {
        lock_init(&task->general_lock);
        task->pid = pid;
        task->mm = leaked_mm;
        task->mem = leaked_mem;
        task->mm_release_deferred = true;
        task->exiting = true;
        task->thread_frees = true;
        return;
    }

    if (deferred_free_count < DEFERRED_FREE_MAX) {
        deferred_free_list[deferred_free_count++] = task;
    } else {
        // Overflow — free immediately (rare, only with 64+ concurrent exits)
        free(task);
    }
}

#ifdef _WIN32
static void reap_self(void);
#endif

// [FIX-261114-33] Reaped thread groups, kept allocated for a while.
//
// Field crash (Minis 1.16 (25), iOS 16.0.3, 2026-11-14): SIGABRT in
// free(task->group) under wait4 - free_small -> small_free_list_remove_ptr ->
// free_list_checksum_botch. The group being freed was fine; the free block
// next to it had been written to after its own free. struct task has been
// zeroed and freed late since the leaked-thread fixes, for exactly this
// reason; struct tgroup was freed at once, and a thread that outlives its
// group (the exit safety valve leaves such threads running) reaches it
// through current->group and takes its lock - a write.
//
// The group is left as it is, not poisoned: a late user then finds valid
// locks and fields, as it did while the block happened to be unreused, and
// carries on to its own exit. What changes is that the block is still ours.
// A write that arrives while it is retired is counted and logged with its
// offsets, which names the field and so the writer.
static struct retire_ring retired_groups;

void tgroup_retire(struct tgroup *group, pid_t_ pid) {
    struct retire_report report;
    retire_push(&retired_groups, group, sizeof(struct tgroup), (int) pid, &report);
    if (!report.changed)
        return;
    ish_diag_add(DIAG_GROUP_LATE_WRITE, 1);
    printk("GROUP_LATE_WRITE pid=%d group=%p size=%zu changed=%zu bytes off=%zu..%zu\n",
           report.tag, report.ptr, report.size, report.bytes, report.first, report.last);
}

static void task_run_tlb_cleanup(void *arg) {
#ifdef GUEST_64BIT
    tlb_detach((struct tlb *) arg);   // exited while running guest code
#endif
#if ISH_HVF
    hvf_thread_exit();
#endif
    tlb_free((struct tlb *)arg);
    // [T-ish-mm-leak-refcount-handoff] If the do_exit_group safety valve
    // orphaned this thread (stuck in an uninterruptible host syscall) it
    // deferred the mm_release to here — this runs only when the host pthread
    // actually terminates, i.e. AFTER the thread has left the read_wrlock
    // critical section, so releasing now can't UAF the mem lock. This reclaims
    // the whole guest address space instead of leaking it forever. `current`
    // is a __thread TLS pointer, still valid inside pthread cleanup.
    struct task *self = current;
    if (self != NULL && self->mm_release_deferred && self->mm != NULL) {
        // task_destroy() decides by the flag who frees the struct.
        lock(&pids_lock);
        self->mm_release_deferred = false;
        bool frees = self->thread_frees;
        unlock(&pids_lock);
        // [T-ish-exit-mm-general-lock] Same handoff as do_exit: unpublish the
        // mm under general_lock so a procfs reader cannot lock it after we
        // destroy it, then release outside the lock.
        lock(&self->general_lock);
        struct mm *mm = self->mm;
        self->mm = NULL;
        self->mem = NULL;
        unlock(&self->general_lock);
        // [T-ish-mm-diag] The other half of the SAFETY-VALVE line: when the
        // leaked thread finally unwinds and releases, and what refcount it
        // finds — a value other than 1 here means a second holder.
        printk("[iSH][DEFERRED-RELEASE] pid=%d mm_release from cleanup handler, mm=%p refcount_before=%u\n",
               self->pid, (void *) mm, (unsigned) mm->refcount);
        ish_diag_add(DIAG_DEFERRED_RELEASED, 1);   // [FEAT-261027-15]
        ish_diag_event(DIAG_EV_DEFERRED_RELEASE, (int64_t) mm->refcount, 0);
        mm_release_from(mm, "cleanup_handler");
        if (frees) {
            current = NULL;
            free(self);
        }
    }
    if (self != NULL && self->files_orphaned)
        task_release_files(self);
#ifdef _WIN32
    reap_self();
#endif
}

#ifdef _WIN32
// winpthreads' pthread_exit() runs no pthread_cleanup_push() handlers, only
// the destructors of thread-specific keys, so on Windows the cleanup below
// is a key's: with the handler, no guest thread's TLB was ever freed, and a
// shell loop running /bin/true grew ish.exe by 0.35 MB a run (Minis' 2 GiB
// job limit killed it after 150 s of a polling loop).
static pthread_key_t tlb_key;
static pthread_once_t tlb_key_once = PTHREAD_ONCE_INIT;
static void tlb_key_init(void) {
    if (pthread_key_create(&tlb_key, task_run_tlb_cleanup) != 0)
        die("could not create the TLB key");
}
#endif

void task_run_current() {
    struct cpu_state *cpu = &current->cpu;
    struct tlb *tlb = calloc(1, sizeof(struct tlb));
    if (!tlb) die("could not allocate TLB");

    // Register cleanup so the TLB (and its fiber_frame) is freed even when
    // the thread exits via pthread_exit() from deep in handle_interrupt()
    // (e.g. do_exit() after a native-offloaded execve, or SIGKILL path).
    // Without this, every guest process leaks ~304KB of TLB + ~48KB of
    // fiber_frame, dominating app memory after repeated ffmpeg invocations.
#ifdef _WIN32
    pthread_once(&tlb_key_once, tlb_key_init);
    pthread_setspecific(tlb_key, tlb);
#else
    pthread_cleanup_push(task_run_tlb_cleanup, tlb);
#endif

    if (current->cgroup != NULL && cgroup_is_paused())
        cgroup_pause();

    while (true) {
        // Check for group exit before entering JIT — this catches threads
        // returning from blocking host syscalls (futex, nanosleep, etc.)
        // that were interrupted by SIGUSR1 from do_exit_group.
        // Also bail if our task struct was destroyed (current zeroed or NULLed).
        struct task *self = current;
        if (self == NULL || self->group == NULL) {
            // Task struct was destroyed under us (leaked thread).
            // Exit the host thread silently; cleanup handler frees tlb.
            pthread_exit(NULL);
        }
        if (self->group->doing_group_exit) {
            do_exit(self->group->group_exit_code);
        }
        if (self->mem == NULL) {
            pthread_exit(NULL);
        }
#if ISH_HVF
        // natively, in the VM, when there is one for this thread
        if (hvf_on()) {
            int interrupt = hvf_run(cpu);
            if (interrupt != HVF_NO) {
                handle_interrupt(interrupt);
                continue;
            }
        }
#endif
#if defined(_WIN32) && defined(GUEST_64BIT)
        // a writer waits for this lock: let it have it first (memory.c mem_poke_readers)
        for (int spins = 0; atomic_load(&self->mem->lock.writers_waiting) > 0 && spins < 20000; spins++) {
            struct timespec ts = {0, spins < 100 ? 0 : 20000};
            if (spins < 100) sched_yield(); else nanosleep(&ts, NULL);
        }
#endif
#ifdef FASTMEM
        if (self->mem->mmu.fm_want && self->mem->mmu.fm_base == NULL)
            mem_window_migrate(self->mem);
#endif
        cpu_world_enter();   // [T-ish-jit-flush-deadlock] outside mem->lock
        read_wrlock_behind_writer(&self->mem->lock);
#ifdef GUEST_64BIT
        tlb_attach(tlb, &self->mem->mmu);
#endif
        tlb_refresh(tlb, &self->mem->mmu);
        int interrupt = cpu_run_to_interrupt(cpu, tlb);
#ifdef GUEST_64BIT
        tlb_detach(tlb);
#endif
        read_wrunlock(&self->mem->lock);
        cpu_world_leave();
        handle_interrupt(interrupt);
    }

    // Never reached in practice (loop only exits via pthread_exit/do_exit),
    // but the pop is required for pthread_cleanup_push/pop balance.
#ifndef _WIN32
    pthread_cleanup_pop(1);
#endif
}

static void task_thread_runs(void) {
    current->thread = pthread_self();
    current->thread_running = true;
}

static void *task_thread(void *vtask) {
    current = vtask;
    task_thread_runs();
    // A new thread inherits the signal mask of the thread that created it.
    // An app that starts guest processes from a GCD worker (Minis does) hands
    // every guest thread a mask with SIGUSR1 blocked - Darwin workqueue
    // threads block all asynchronous signals - and fork() passes it on. Then
    // the SIGUSR1 that delivers a guest signal never interrupts a blocking
    // host read, write, accept or flock: such a thread ignores SIGKILL and
    // the exit safety valve leaks it, with its whole address space. Unblock
    // it here so every guest thread can be woken, whoever started it.
    sigset_t wake;
    sigemptyset(&wake);
    sigaddset(&wake, platform_interrupt_signal());
    pthread_sigmask(SIG_UNBLOCK, &wake, NULL);
    ish_diag_thread_own(current->pid);   // [FEAT-261027-15]
    update_thread_name();
#if ISH_MAC_OPT
    pmu_thread_init();
#endif
#ifdef _WIN32
    px_prof_register();
#endif
    task_run_current();
    die("task_thread returned"); // above function call should never return
}

static pthread_attr_t task_thread_attr;
__attribute__((constructor)) static void create_attr() {
    pthread_attr_init(&task_thread_attr);
#ifndef _WIN32
    pthread_attr_setdetachstate(&task_thread_attr, PTHREAD_CREATE_DETACHED);
#endif
#ifdef __linux__
    // Darwin's default for a secondary thread. musl's is 128KB, which
    // execve's frames overrun (sh's fork + exec crashed in generic_openat).
    pthread_attr_setstacksize(&task_thread_attr, 512 * 1024);
#endif
}

#ifdef _WIN32
// winpthreads keeps an event of every detached thread for good, and of one
// pthread_detach()ed after it started, and gives it back only to
// pthread_join() (3000 threads: 3000 events more either way, 2 joined): one
// for every guest thread that ever ran. So task threads are joinable, and as
// each ends (its TLB key's destructor, about the last thing it runs) it
// queues itself for a reaper thread that joins it. The reaper holds no lock,
// so a thread whose last steps take one cannot deadlock against it.
static lock_t reap_lock = LOCK_INITIALIZER;
static cond_t reap_cond = COND_INITIALIZER;
static pthread_t *reap_queue;
static unsigned reap_count, reap_capacity;

static void *reaper(void *unused) {
    (void) unused;
    lock(&reap_lock);
    for (;;) {
        while (reap_count == 0)
            wait_for_ignore_signals(&reap_cond, &reap_lock, NULL);
        pthread_t thread = reap_queue[--reap_count];
        unlock(&reap_lock);
        pthread_join(thread, NULL);
        lock(&reap_lock);
    }
    return NULL;
}

static void reaper_start(void) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (pthread_create(&thread, &attr, reaper, NULL) != 0)
        die("could not start the thread reaper");
    pthread_attr_destroy(&attr);
}

static void reap_self(void) {
    lock(&reap_lock);
    if (reap_count == reap_capacity) {
        unsigned capacity = reap_capacity ? reap_capacity * 2 : 64;
        pthread_t *bigger = realloc(reap_queue, capacity * sizeof(*bigger));
        if (bigger == NULL) {
            // not joined: it keeps its event, nothing worse
            unlock(&reap_lock);
            return;
        }
        reap_queue = bigger;
        reap_capacity = capacity;
    }
    reap_queue[reap_count++] = pthread_self();
    notify_once(&reap_cond);
    unlock(&reap_lock);
}
#endif

// task_start, its thread running first(arg) as the task before the guest's
// code (ish.exe --serve's exec happens there: a failure exits the task)
struct task_first {
    struct task *task;
    void (*first)(void *);
    void *arg;
};
static void *task_thread_first(void *v) {
    struct task_first f = *(struct task_first *) v;
    free(v);
    current = f.task;
    task_thread_runs();
    update_thread_name();
#if ISH_MAC_OPT
    pmu_thread_init();   // the first task's thread counts too (ISH_PMU)
#endif
#ifdef _WIN32
    px_prof_register();
#endif
    f.first(f.arg);
    task_run_current();
    die("task_thread returned");
}

int task_start_first(struct task *task, void (*first)(void *), void *arg) {
#ifdef _WIN32
    static pthread_once_t reaper_once = PTHREAD_ONCE_INIT;
    pthread_once(&reaper_once, reaper_start);
#endif
    struct task_first *f = malloc(sizeof(*f));
    if (f == NULL)
        return _ENOMEM;
    *f = (struct task_first) {task, first, arg};
    int err = pthread_create(&task->thread, &task_thread_attr, task_thread_first, f);
    if (err != 0) {
        free(f);
        return err == EAGAIN ? _EAGAIN : _ENOMEM;
    }
    return 0;
}

int task_start(struct task *task) {
    // pthread_create returns an errno directly and never -1, so the old
    // "< 0" test never fired and a failure fell through to a task whose
    // thread was never started. Under thread-stack exhaustion (EAGAIN) that
    // has to become a guest-visible clone() failure, not a dead task or a
    // die(). [T-ish-jit-oom-abort]
#ifdef _WIN32
    static pthread_once_t reaper_once = PTHREAD_ONCE_INIT;
    pthread_once(&reaper_once, reaper_start);
#endif
#ifndef _WIN32
    // Not before task_thread() unblocks it: the handler has thread variables,
    // and on macOS a thread's first use of one calls malloc(), which the
    // signal may have interrupted doing the same.
    sigset_t wake, before;
    sigemptyset(&wake);
    sigaddset(&wake, platform_interrupt_signal());
    pthread_sigmask(SIG_BLOCK, &wake, &before);
#endif
    int err = pthread_create(&task->thread, &task_thread_attr, task_thread, task);
#ifndef _WIN32
    pthread_sigmask(SIG_SETMASK, &before, NULL);
#endif
    if (err != 0)
        return err == EAGAIN ? _EAGAIN : _ENOMEM;
    return 0;
}

int_t sys_sched_yield() {
    STRACE("sched_yield()");
    sched_yield();
    return 0;
}

void update_thread_name() {
    char name[16]; // As long as Linux will let us make this
    snprintf(name, sizeof(name), "-%d", current->pid);
    size_t pid_width = strlen(name);
    size_t name_width = snprintf(name, sizeof(name), "%s", current->comm);
    sprintf(name + (name_width < sizeof(name) - 1 - pid_width ? name_width : sizeof(name) - 1 - pid_width), "-%d", current->pid);
#if __APPLE__
    pthread_setname_np(name);
#else
    pthread_setname_np(pthread_self(), name);
#endif
    // [FEAT-261027-15] On an app thread (exec from a GCD worker) the name
    // stays after the kernel gives the thread back.
    ish_diag_thread_renamed(current->pid);
}

bool may_change_task(struct task *task) {
    return task == current || current->euid == task->uid || current->euid == task->euid || root_over_task(task);
}

bool may_look_into(struct task *task) {
    if (current == NULL || task->tgid == current->tgid || root_over_task(task))
        return true;
    return !task->undumpable &&
        current->euid == task->uid && current->euid == task->euid && current->euid == task->suid &&
        current->egid == task->gid && current->egid == task->egid && current->egid == task->sgid;
}
