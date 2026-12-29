#include "fs/netfs.h"
#include "debug.h"
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include "kernel/calls.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "kernel/native_offload.h"
#include "kernel/vdso.h"
#include "kernel/diag.h"
#include "emu/interrupt.h"
#include "kernel/hvf.h"
#include "kernel/ns.h"
#include "platform/platform.h"

#if is_gcc(9)
#pragma GCC diagnostic ignored "-Waddress-of-packed-member"
#endif


int xsave_extra = 0;
int fxsave_extra = 0;
static void sigmask_set(sigset_t_ set);
static void altstack_to_user(struct task *task, struct stack_t_ *user_stack);
static bool is_on_altstack(addr_t sp, struct task *task);

static int signal_is_blockable(int sig) {
    return sig != SIGKILL_ && sig != SIGSTOP_;
}

#define UNBLOCKABLE_MASK (sig_mask(SIGKILL_) | sig_mask(SIGSTOP_))

#define SIGNAL_IGNORE 0
#define SIGNAL_KILL 1
#define SIGNAL_CALL_HANDLER 2
#define SIGNAL_STOP 3

static int signal_action(struct sighand *sighand, int sig) {
    // [FIX-261031-04] action[] has NUM_SIGS entries: a number outside it would
    // index past the array (the 10-31 SIGBUS read action[0x40814800]).
    // send_signal refuses such numbers first; this keeps any other caller
    // from reading out of bounds.
    if (sig < 1 || sig >= NUM_SIGS)
        return SIGNAL_IGNORE;
    if (signal_is_blockable(sig)) {
        struct sigaction_ *action = &sighand->action[sig];
        if (action->handler == SIG_IGN_)
            return SIGNAL_IGNORE;
        if (action->handler != SIG_DFL_)
            return SIGNAL_CALL_HANDLER;
    }

    switch (sig) {
        case SIGURG_: case SIGCONT_: case SIGCHLD_:
        case SIGIO_: case SIGWINCH_:
            return SIGNAL_IGNORE;

        case SIGSTOP_: case SIGTSTP_: case SIGTTIN_: case SIGTTOU_:
            return SIGNAL_STOP;

        default:
            return SIGNAL_KILL;
    }
}

// Real-time signals (>= SIGRTMIN) queue: each delivery is a distinct instance
// and must not be coalesced. Standard signals coalesce (one pending bit).
// JSC's thread resume path uses RT signals (RTMIN/RT_1/RT_2); dropping a
// duplicate as "already pending" loses a resume and wedges the GC handshake.
#define SIGRTMIN_ 32
// [FIX-261120-04] task->sighand is cleared by the task's own do_exit (and by
// the stuck-thread cleanup) under pids_lock. Senders that hold pids_lock
// (kill, /proc) are safe; a timer thread is not one of them, and an interval
// ITIMER_REAL firing while its process exited read the pointer, locked it,
// and then found it NULL (SIGSEGV in deliver_signal_unlocked, crash point
// BMSbJxXTmk3lJ83-5fdtjL) or freed. This lock makes "read the slot and take a
// reference" atomic against "clear the slot". It is a leaf: nothing else is
// locked while it is held.
static lock_t sighand_slot_lock = LOCK_INITIALIZER;

struct sighand *task_sighand_retain(struct task *task) {
    lock(&sighand_slot_lock);
    struct sighand *sighand = task->sighand;
    if (sighand != NULL)
        sighand->refcount++;
    unlock(&sighand_slot_lock);
    return sighand;
}

struct sighand *task_sighand_detach(struct task *task) {
    lock(&sighand_slot_lock);
    struct sighand *sighand = task->sighand;
    task->sighand = NULL;
    unlock(&sighand_slot_lock);
    return sighand;
}

// `sighand` is the caller's locked, referenced task->sighand. The task's slot
// may be cleared while the lock is dropped below, so it is never read again.
static void deliver_signal_unlocked(struct task *task, struct sighand *sighand, int sig, struct siginfo_ info) {
    if (sig < SIGRTMIN_ && sigset_has(task->pending, sig))
        return;

    sigset_add(&task->pending, sig);
    struct sigqueue *sigqueue = malloc(sizeof(struct sigqueue));
    sigqueue->info = info;
    sigqueue->info.sig = sig;
    list_add_tail(&task->queue, &sigqueue->queue);

    if (sigset_has(task->blocked & ~task->waiting, sig) && signal_is_blockable(sig))
        return;

    if (task != current) {
        // [T-netfs-host-call] A thread blocked in a netfs host callback is in
        // host code and never looks at the guest signal queue, like an
        // in-process offload handler. On a FATAL signal — SIGKILL, or an
        // unblocked one whose action is the default "terminate" — ask the host
        // to return. Decided here, under sighand->lock, which signal_action
        // needs; the call is made below, with the lock released. A signal the
        // program handles itself does not interrupt stat/open/getdents, which
        // the kernel would not restart (design §2-②, Q11).
        bool netfs_cancel = atomic_load_explicit(&task->netfs_call, memory_order_acquire) != 0 &&
            (sig == SIGKILL_ || signal_action(sighand, sig) == SIGNAL_KILL);
        pthread_kill(task->thread, platform_interrupt_signal());

        // wake up any pthread condition waiters
        // actual madness, I hope to god it's correct
        // must release the sighand lock while going insane, to avoid a deadlock
        unlock(&sighand->lock);
        if (netfs_cancel)
            netfs_cancel_task_call(task);
        // Wake up the target thread's condvar wait.
        // We don't acquire waiting_lock (the associated mutex) because:
        // 1. It may be held by the target thread inside pthread_cond_wait,
        //    and spinning on it blocks the condvar from returning.
        // 2. pthread_cond_broadcast() is safe without the mutex — worst case
        //    is a spurious wakeup, which wait_for() handles via re-checking.
        lock(&task->waiting_cond_lock);
        if (task->waiting_cond != NULL)
            notify(task->waiting_cond);
        unlock(&task->waiting_cond_lock);
        lock(&sighand->lock);
    }
}

static void force_signal_locked(int sig, struct siginfo_ info) {
    struct sighand *sighand = current->sighand;
    struct sigaction_ *action = &sighand->action[sig];
    if (sigset_has(current->blocked, sig) || action->handler == SIG_IGN_) {
        *action = (struct sigaction_) {.handler = SIG_DFL_};
        sigset_del(&current->blocked, sig);
    }
    deliver_signal_unlocked(current, sighand, sig, info);
}

void force_signal(int sig, struct siginfo_ info) {
    if (current->sighand == NULL)
        return;
    lock(&current->sighand->lock);
    force_signal_locked(sig, info);
    unlock(&current->sighand->lock);
}

// [T-ish-sigframe-fail-deadlock] A signal frame that cannot be written (the
// stack or altstack is unmapped) ends in SIGSEGV, as Linux's force_sigsegv:
// unblocked, and back to the default action when SIGSEGV itself could not be
// delivered, so it kills instead of failing on the same stack for ever. Runs
// under current->sighand->lock (receive_signals holds it): deliver_signal
// would take it again and hang the thread, and the whole emulator with it
// once exit_group waits for that lock (Chromium's crashpad handler, killed by
// SIGPIPE with a dead stack, left `chromium --dump-dom | grep -q` hanging).
static void force_sigsegv_locked(int sig) {
    if (sig == SIGSEGV_)
        current->sighand->action[SIGSEGV_] = (struct sigaction_) {.handler = SIG_DFL_};
    sigset_del(&current->blocked, SIGSEGV_);
    force_signal_locked(SIGSEGV_, SIGINFO_NIL);
}

// [T-netfs-host-call] Whether `task` has a signal pending that will end it:
// SIGKILL, or an unblocked signal whose action is the default "terminate".
// netfs checks this before every host call, under sighand->lock, after it has
// published the call id - so a fatal signal either is seen here or sees the id
// and cancels the call (deliver_signal_unlocked), never neither.
bool task_fatal_signal_pending(struct task *task) {
    if (task->sighand == NULL || (task->group != NULL && task->group->doing_group_exit))
        return true;
    lock(&task->sighand->lock);
    bool fatal = sigset_has(task->pending, SIGKILL_);
    sigset_t_ deliverable = task->pending & ~task->blocked;
    for (int sig = 1; !fatal && sig < NUM_SIGS; sig++) {
        if (sigset_has(deliverable, sig) && signal_action(task->sighand, sig) == SIGNAL_KILL)
            fatal = true;
    }
    unlock(&task->sighand->lock);
    return fatal;
}

void deliver_signal(struct task *task, int sig, struct siginfo_ info) {
    struct sighand *sighand = task_sighand_retain(task);
    if (sighand == NULL)
        return;
    lock(&sighand->lock);
    // Detached since: the task is past the point of taking signals.
    if (task->sighand == sighand)
        deliver_signal_unlocked(task, sighand, sig, info);
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);
    cpu_poke(&task->cpu);
#if ISH_HVF
    hvf_kick(task);
#endif
}

void send_signal(struct task *task, int sig, struct siginfo_ info) {
    // signal zero is for testing whether a process exists
    if (sig == 0)
        return;
    // [FIX-261031-04] Not a signal number iSH has: dropped like signal zero,
    // and recorded (a POSIX timer's stored signal was the 10-31 source).
    if (sig < 0 || sig >= NUM_SIGS) {
        ish_diag_add(DIAG_SEND_SIGNAL_OOB, 1);
        ish_diag_event(DIAG_EV_SEND_SIGNAL_OOB, sig, task ? (int64_t) task->pid : -1);
        return;
    }
    if (task->zombie || task->exiting)
        return;
#ifdef GUEST_ARM64
    if ((sig == SIGTRAP_ || sig == SIGABRT_ || sig == SIGILL_ || sig == SIGSEGV_ || sig == SIGBUS_)
        && ish_exec_trace())
        fprintf(stderr, "SIGNAL_TRACE: sig=%d pc=0x%llx pid=%d sp=0x%llx lr=0x%llx fault=0x%llx\n",
                sig, (unsigned long long)task->cpu.pc, task->pid,
                (unsigned long long)task->cpu.sp,
                (unsigned long long)task->cpu.regs[30],
                (unsigned long long)task->cpu.segfault_addr);
#endif

    // Who runs a pid namespace gets from inside only what it has a handler for,
    // and from outside SIGKILL and SIGSTOP, too.
    if (pid_ns_is_init(task) && !sigset_has(task->blocked, sig)) {
        bool inside = current != NULL && current->pid_ns != NULL && pid_ns_is_in(current->pid_ns, task->pid_ns);
        struct sighand *handlers = task->sighand;
        if ((inside || (sig != SIGKILL_ && sig != SIGSTOP_)) && (handlers == NULL || handlers->action[sig].handler == SIG_DFL_))
            return;
    }
    if (info.code == SI_USER_ || info.code == SI_TKILL_ || (sig == SIGCHLD_ && info.code > 0)) {
        info.kill.pid = pid_nr_in(task->pid_ns, info.kill.pid);
        info.kill.uid = uid_nr_for(task, info.kill.uid);
    }

    // Native offload: forward signal to the host native process
    if (native_offload_forward_signal(task, sig))
        return;

    struct sighand *sighand = task_sighand_retain(task);
    if (sighand == NULL)
        return;
    lock(&sighand->lock);
    // [FIX-261120-04] Detached since the reference was taken: the task is in
    // do_exit and its signal queue is being, or has been, emptied.
    if (task->sighand != sighand) {
        unlock(&sighand->lock);
        sighand_release(sighand);
        return;
    }
    // A blocked signal waits even if its action is to be ignored: sigwait() and
    // signalfd take SIGCHLD and SIGWINCH that way. It is dropped if unblocked.
    if (signal_action(sighand, sig) != SIGNAL_IGNORE || sigset_has(task->blocked, sig)) {
        deliver_signal_unlocked(task, sighand, sig, info);
        // Poke the target CPU so it exits the JIT loop at the next gadget
        // boundary instead of waiting for INT_TIMER (up to 1024 cycles).
        // This reduces signal delivery latency from ~1024 to ~1 gadget.
        cpu_poke(&task->cpu);
#if ISH_HVF
        hvf_kick(task);
#endif
    }
    unlock(&sighand->lock);
    sighand_release(sighand);
    signalfd_wake(sig);

    if (sig == SIGCONT_ || sig == SIGKILL_) {
        lock(&task->group->lock);
        task->group->stopped = false;
        notify(&task->group->stopped_cond);
        unlock(&task->group->lock);
    }
}

bool try_self_signal(int sig) {
    assert(sig == SIGTTIN_ || sig == SIGTTOU_);

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    bool can_send = signal_action(sighand, sig) != SIGNAL_IGNORE &&
        !sigset_has(current->blocked, sig);
    if (can_send)
        deliver_signal_unlocked(current, sighand, sig, SIGINFO_NIL);
    unlock(&sighand->lock);
    return can_send;
}

static struct task *process_signal_target(struct task *task, int sig);

int send_group_signal_locked(dword_t pgid, int sig, struct siginfo_ info) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        return _ESRCH;
    struct tgroup *tgroup;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        send_signal(process_signal_target(tgroup->leader, sig), sig, info);
    }
    return 0;
}

int send_group_signal(dword_t pgid, int sig, struct siginfo_ info) {
    lock(&pids_lock);
    int err = send_group_signal_locked(pgid, sig, info);
    unlock(&pids_lock);
    return err;
}

void send_process_signal_locked(struct tgroup *group, int sig, struct siginfo_ info) {
    send_signal(process_signal_target(group->leader, sig), sig, info);
}

// every process of session sid (ish.exe --serve's commands)
int send_session_signal(dword_t sid, int sig, struct siginfo_ info) {
    lock(&pids_lock);
    struct pid *pid = pid_get(sid);
    int sent = 0;
    if (pid != NULL) {
        struct tgroup *tgroup;
        list_for_each_entry(&pid->session, tgroup, session) {
            if (tgroup->leader->zombie)
                continue;
            send_signal(process_signal_target(tgroup->leader, sig), sig, info);
            sent++;
        }
    }
    unlock(&pids_lock);
    return sent > 0 ? 0 : _ESRCH;
}

#ifdef _WIN32
// every process descended from one command of ish.exe --serve, wherever it
// went (setsid, a double fork); how many got it
int send_tree_signal(uint64_t tree, int sig, struct siginfo_ info) {
    int sent = 0;
    lock(&pids_lock);
    for (dword_t p = 2; p <= MAX_PID; p++) {
        struct task *t = pid_get_task(p);
        if (t == NULL || t != t->group->leader || t->group->serve_tree != tree ||
                list_empty(&t->group->threads))
            continue;
        send_signal(process_signal_target(t, sig), sig, info);
        sent++;
    }
    unlock(&pids_lock);
    return sent;
}
#endif

// every process but init
int send_all_signal(int sig, struct siginfo_ info) {
    lock(&pids_lock);
    int sent = 0;
    for (dword_t id = 2; id <= MAX_PID; id++) {
        struct task *task = pid_get_task(id);
        if (task == NULL || task->zombie || task != task->group->leader)
            continue;
        send_signal(process_signal_target(task, sig), sig, info);
        sent++;
    }
    unlock(&pids_lock);
    return sent > 0 ? 0 : _ESRCH;
}

static addr_t sigreturn_trampoline(const char *name) {
    addr_t sigreturn_addr = vdso_symbol(name);
    if (sigreturn_addr == 0) {
        die("sigreturn not found in vdso, this should never happen");
    }
    return current->mm->vdso + sigreturn_addr;
}

int sigset_size_valid(dword_t size) {
#if defined(GUEST_64BIT)
    return size >= sizeof(sigset_t_) && (size % sizeof(sigset_t_) == 0);
#else
    return size == sizeof(sigset_t_);
#endif
}

int user_get_sigset(addr_t addr, dword_t size, sigset_t_ *out) {
    if (!sigset_size_valid(size))
        return _EINVAL;
#if defined(GUEST_64BIT)
    uint64_t word = 0;
    if (user_read(addr, &word, sizeof(word)))
        return _EFAULT;
    *out = (sigset_t_) word;
    return 0;
#else
    if (user_get(addr, *out))
        return _EFAULT;
    return 0;
#endif
}

int user_put_sigset(addr_t addr, dword_t size, sigset_t_ set) {
    if (!sigset_size_valid(size))
        return _EINVAL;
#if defined(GUEST_64BIT)
    uint64_t word = (uint64_t) set;
    if (user_write(addr, &word, sizeof(word)))
        return _EFAULT;
    dword_t remaining = size - sizeof(word);
    addr_t pos = addr + sizeof(word);
    static const byte_t zeros[16] = {0};
    while (remaining > 0) {
        dword_t chunk = remaining > sizeof(zeros) ? sizeof(zeros) : remaining;
        if (user_write(pos, zeros, chunk))
            return _EFAULT;
        pos += chunk;
        remaining -= chunk;
    }
    return 0;
#else
    if (user_put(addr, set))
        return _EFAULT;
    return 0;
#endif
}

#if defined(GUEST_64BIT)
struct sigaction_arm64_kernel {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask[1];
};

static int user_get_sigaction_arm64(addr_t addr, dword_t sigset_size, struct sigaction_ *out) {
    uint64_t handler = 0;
    uint64_t flags = 0;
    uint64_t restorer = 0;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_read(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    sigset_t_ mask = 0;
    int err = user_get_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, &mask);
    if (err)
        return err;
    *out = (struct sigaction_) {
        .handler = (addr_t) handler,
        .flags = (dword_t) flags,
        .restorer = (addr_t) restorer,
        .mask = mask,
    };
    return 0;
}

static int user_put_sigaction_arm64(addr_t addr, dword_t sigset_size, const struct sigaction_ *in) {
    uint64_t handler = (uint64_t) in->handler;
    uint64_t flags = (uint64_t) in->flags;
    uint64_t restorer = (uint64_t) in->restorer;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, handler), &handler, sizeof(handler)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, flags), &flags, sizeof(flags)))
        return _EFAULT;
    if (user_write(addr + offsetof(struct sigaction_arm64_kernel, restorer), &restorer, sizeof(restorer)))
        return _EFAULT;
    return user_put_sigset(addr + offsetof(struct sigaction_arm64_kernel, mask), sigset_size, in->mask);
}
#endif

#if defined(GUEST_ARM64)
// ARM64 signal handling - matches Linux kernel sigcontext layout

static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    // Store full ARM64 state needed for sigreturn
    // NOTE: Do NOT call arm64_sync_nzcv() here!
    // The JIT maintains cpu->nzcv directly (via mrs/str in store_flags).
    // The individual byte flags (nf/zf/cf/vf) are stale and must not
    // overwrite the correct nzcv value. See also: MEMORY.md NZCV lesson.

    // Clear the entire structure first
    memset(sc, 0, sizeof(*sc));

    sc->fault_address = cpu->segfault_addr;
    memcpy(sc->regs, cpu->regs, sizeof(cpu->regs));
    sc->sp = cpu->sp;
    sc->pc = cpu->pc;
    sc->pstate = cpu->nzcv;

    // Set up FPSIMD context in the extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)sc->__reserved;
    fpsimd->magic = FPSIMD_MAGIC;
    fpsimd->size = sizeof(struct fpsimd_context_);
    fpsimd->fpsr = cpu->fpsr;
    fpsimd->fpcr = cpu->fpcr;
    // Copy vector registers
    for (int i = 0; i < 32; i++) {
        fpsimd->vregs[i] = cpu->fp[i].q;
    }

    // Terminate the extension list with null entry
    uint32_t *term = (uint32_t *)(sc->__reserved + sizeof(struct fpsimd_context_));
    term[0] = 0;  // magic = 0 terminates
    term[1] = 0;  // size = 0
}
#elif defined(GUEST_X86_64)
static void save_fpstate(struct fpstate_ *fp, struct cpu_state *cpu) {
    memset(fp, 0, sizeof(*fp));
    fp->cwd = cpu->fcw;
    fp->swd = cpu->fsw;
    for (int i = 0; i < 8; i++)
        memcpy(&fp->st_space[i * 4], &cpu->fp[(cpu->top + i) % 8], 10);
    fp->mxcsr = cpu->mxcsr;
    fp->mxcsr_mask = 0xffff;
    memcpy(fp->xmm_space, cpu->xmm, sizeof(fp->xmm_space));
}

static void restore_fpstate(struct cpu_state *cpu, const struct fpstate_ *fp) {
    cpu->fcw = fp->cwd;
    cpu->fsw = fp->swd;
    for (int i = 0; i < 8; i++)
        memcpy(&cpu->fp[(cpu->top + i) % 8], &fp->st_space[i * 4], 10);
    cpu->mxcsr = fp->mxcsr & 0xffff;
    memcpy(cpu->xmm, fp->xmm_space, sizeof(fp->xmm_space));
}

static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    memset(sc, 0, sizeof(*sc));
    sc->r8 = cpu->r8;
    sc->r9 = cpu->r9;
    sc->r10 = cpu->r10;
    sc->r11 = cpu->r11;
    sc->r12 = cpu->r12;
    sc->r13 = cpu->r13;
    sc->r14 = cpu->r14;
    sc->r15 = cpu->r15;
    sc->di = cpu->rdi;
    sc->si = cpu->rsi;
    sc->bp = cpu->rbp;
    sc->bx = cpu->rbx;
    sc->dx = cpu->rdx;
    sc->ax = cpu->rax;
    sc->cx = cpu->rcx;
    sc->sp = cpu->rsp;
    sc->ip = cpu->rip;
    collapse_flags(cpu);
    sc->flags = cpu->eflags;
    sc->cs = 0x33; // __USER_CS
    sc->ss = 0x2b; // __USER_DS
    sc->trapno = cpu->trapno;
    if (cpu->trapno == INT_GPF)
        sc->cr2 = cpu->segfault_addr;
    sc->oldmask = current->blocked;
}
#else
// The x87/MMX/SSE state, saved below the signal frame where sigcontext's
// fpstate points (as Linux does), and restored by sigreturn. Without it a
// handler that touches the XMM registers -- Go's signal handler does, through
// memmove -- hands the interrupted code corrupted registers.
static void save_fpstate(struct fpstate_ *fp, struct cpu_state *cpu) {
    memset(fp, 0, sizeof(*fp));
    fp->cw = 0xffff0000 | cpu->fcw;
    fp->sw = 0xffff0000 | cpu->fsw;
    fp->tag = 0xffffffff;
    for (int i = 0; i < 8; i++) {
        float80 *st = &cpu->fp[(cpu->top + i) % 8];
        memcpy(&fp->st[i], st, 10);
        memcpy(&fp->fxsr_st[i], st, 10);
    }
    fp->magic = 0; // FXSR data follows
    fp->_fxsr_env[0] = cpu->fcw | ((dword_t) cpu->fsw << 16);
    fp->mxcsr = cpu->mxcsr;
    memcpy(fp->xmm, cpu->xmm, sizeof(fp->xmm));
    // iSH keeps the MMX registers apart from the x87 stack
    static_assert(sizeof(fp->padding) >= sizeof(cpu->mm), "room for mm");
    memcpy(fp->padding, cpu->mm, sizeof(cpu->mm));
}

static void restore_fpstate(struct cpu_state *cpu, const struct fpstate_ *fp) {
    cpu->fcw = fp->cw;
    cpu->fsw = fp->sw;
    for (int i = 0; i < 8; i++)
        memcpy(&cpu->fp[(cpu->top + i) % 8], fp->magic == 0 ? (const void *) &fp->fxsr_st[i] : (const void *) &fp->st[i], 10);
    if (fp->magic == 0) {
        cpu->mxcsr = fp->mxcsr & 0xffff;
        memcpy(cpu->xmm, fp->xmm, sizeof(cpu->xmm));
        memcpy(cpu->mm, fp->padding, sizeof(cpu->mm));
    }
}

static void setup_sigcontext(struct sigcontext_ *sc, struct cpu_state *cpu) {
    sc->ax = cpu->eax;
    sc->bx = cpu->ebx;
    sc->cx = cpu->ecx;
    sc->dx = cpu->edx;
    sc->di = cpu->edi;
    sc->si = cpu->esi;
    sc->bp = cpu->ebp;
    sc->sp = sc->sp_at_signal = cpu->esp;
    sc->ip = cpu->eip;
    collapse_flags(cpu);
    sc->flags = cpu->eflags;
    sc->trapno = cpu->trapno;
    if (cpu->trapno == INT_GPF)
        sc->cr2 = cpu->segfault_addr;
    // TODO more shit
    sc->oldmask = current->blocked & 0xffffffff;
}
#endif

#ifdef GUEST_X86_64
static void setup_rt_sigframe(struct siginfo_ *info, struct rt_sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_rt_sigreturn");
    frame->info = *info;
    frame->uc.flags = 0;
    frame->uc.link = 0;
    altstack_to_user(current, &frame->uc.stack);
    setup_sigcontext(&frame->uc.mcontext, &current->cpu);
    frame->uc.sigmask = current->blocked;
}
#else
static void setup_sigframe(struct siginfo_ *info, struct sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_sigreturn");
    frame->sig = info->sig;
    setup_sigcontext(&frame->sc, &current->cpu);
    frame->extramask = current->blocked >> 32;

    static const struct {
        uint16_t popmov;
        uint32_t nr_sigreturn;
        uint16_t int80;
    } __attribute__((packed)) retcode = {
        .popmov = 0xb858,
        .nr_sigreturn = 113,
        .int80 = 0x80cd,
    };
    memcpy(frame->retcode, &retcode, sizeof(retcode));
}

static void setup_rt_sigframe(struct siginfo_ *info, struct rt_sigframe_ *frame) {
    frame->restorer = sigreturn_trampoline("__kernel_rt_sigreturn");
    frame->sig = info->sig;
    frame->info = *info;
    frame->uc.flags = 0;
    frame->uc.link = 0;
    altstack_to_user(current, &frame->uc.stack);
    setup_sigcontext(&frame->uc.mcontext, &current->cpu);
    frame->uc.sigmask = current->blocked;

    static const struct {
        uint8_t mov;
        uint32_t nr_rt_sigreturn;
        uint16_t int80;
        uint8_t pad;
    } __attribute__((packed)) rt_retcode = {
        .mov = 0xb8,
        .nr_rt_sigreturn = 173,
        .int80 = 0x80cd,
    };
    memcpy(frame->retcode, &rt_retcode, sizeof(rt_retcode));
}
#endif

// `mask` is what is blocked while a handler runs, before it adds its own. Only
// sigsuspend() and the like make it another one than current->blocked, which is
// what the handler's return brings back.
static void block_for_handler(const struct sigaction_ *action, int sig, sigset_t_ *mask) {
    *mask |= action->mask;
    // By default the signal will be blocked while in the handler, but sigaction
    // is allowed to customize this.
    if (!(action->flags & SA_NODEFER_))
        sigset_add(mask, sig);
    *mask &= ~UNBLOCKABLE_MASK;
    current->blocked = *mask;
}

#ifdef GUEST_X86_64
// Long mode signal delivery (arch/x86/kernel/signal_64.c): the frame goes
// below the 128-byte red zone (or on the altstack), under the fxsave area,
// with rsp + 8 16-byte aligned as at a function entry.
static void setup_frame_x86_64(struct sigaction_ *action, struct siginfo_ *info, sigset_t_ *mask) {
    struct cpu_state *cpu = &current->cpu;
    // SA_RESTART: rewind over `syscall` and put the number back in rax
    if ((action->flags & SA_RESTART_) && current->syscall_restartable &&
            cpu->rip == current->syscall_restart_pc) {
        cpu->rip -= 2;
        cpu->rax = current->syscall_restart_num;
    }
    // Either way a handler ran: without SA_RESTART it sees EINTR, and the
    // no-handler restart in receive_signals() must not fire as well.
    current->syscall_restartable = false;

    struct rt_sigframe_ frame = {};
    setup_rt_sigframe(info, &frame);

    addr_t sp = cpu->rsp - 128;
    if ((action->flags & SA_ONSTACK_) && current->altstack &&
            !is_on_altstack(cpu->rsp, current))
        sp = current->altstack + current->altstack_size;

    sp -= sizeof(struct fpstate_);
    sp &= ~(addr_t) 0x3f;
    addr_t fpstate_addr = sp;
    struct fpstate_ fps;
    save_fpstate(&fps, cpu);
    if (user_write(fpstate_addr, &fps, sizeof(fps)))
        fpstate_addr = 0;
    frame.uc.mcontext.fpstate = fpstate_addr;

    sp -= sizeof(frame);
    sp = (sp & ~(addr_t) 0xf) - 8;

    if (user_write(sp, &frame, sizeof(frame))) {
        printk("failed to install frame for %d at %#llx\n", info->sig, (unsigned long long) sp);
        force_sigsegv_locked(info->sig);
        return;
    }
    block_for_handler(action, info->sig, mask);

    cpu->rsp = sp;
    cpu->rip = action->handler;
    cpu->rdi = info->sig;
    cpu->rsi = sp + offsetof(struct rt_sigframe_, info);
    cpu->rdx = sp + offsetof(struct rt_sigframe_, uc);
    cpu->rax = 0;
    // the handler starts with a clean FPU and DF clear, like on Linux
    cpu->fcw = 0x37f;
    cpu->fsw = 0;
    cpu->mxcsr = 0x1f80;
    collapse_flags(cpu);
    cpu->eflags &= ~DF_FLAG;
    cpu->df_offset = 1;
    expand_flags(cpu);
}
#endif

// One that was blocked as it came (see send_signal): number 1 of a pid namespace
// is ended by what it has no handler for only if it did it itself, a fault.
static bool spares_init(struct siginfo_ *info) {
    if (!pid_ns_is_init(current) || info->sig == SIGKILL_ || info->sig == SIGSTOP_)
        return false;
    bool fault = info->sig == SIGSEGV_ || info->sig == SIGBUS_ || info->sig == SIGILL_ || info->sig == SIGFPE_ || info->sig == SIGTRAP_;
    return !(fault && info->code > 0);
}

static void receive_signal(struct sighand *sighand, struct siginfo_ *info, sigset_t_ *mask) {
    int sig = info->sig;
    STRACE("%d receiving signal %d\n", current->pid, sig);

    int action_type = signal_action(sighand, sig);
    if ((action_type == SIGNAL_KILL || action_type == SIGNAL_STOP) && spares_init(info))
        return;
    switch (action_type) {
        case SIGNAL_IGNORE:
            return;

        case SIGNAL_STOP:
            lock(&current->group->lock);
            current->group->stopped = true;
            current->group->group_exit_code = sig << 8 | 0x7f;
            unlock(&current->group->lock);
            return;

        case SIGNAL_KILL:
            unlock(&sighand->lock); // do_exit must be called without this lock
#ifdef GUEST_ARM64
            // V8 ends itself with BRK #0 (IMMEDIATE_CRASH, SIGTRAP) or abort()
            // after a failed CHECK or when out of memory. That is a crash like
            // any other: the message on stderr and the signal are all the
            // caller has to tell it from success (#37).
            if ((sig == SIGTRAP_ || sig == SIGABRT_) && ish_exec_trace()) {
                struct cpu_state *cpu = &current->cpu;
                fprintf(stderr, "V8_%s: pc=0x%llx x0=0x%llx sp=%llx fp=%llx lr=%llx\n",
                        sig == SIGTRAP_ ? "SIGTRAP" : "SIGABRT",
                        (unsigned long long)cpu->pc,
                        (unsigned long long)cpu->regs[0],
                        (unsigned long long)cpu->sp,
                        (unsigned long long)cpu->regs[29],
                        (unsigned long long)cpu->regs[30]);
            }
            // V8 scope corruption GPF cascade: the deep frame unwind in
            // handle_interrupt may leave a background thread with a corrupt
            // PC pointing into the V8 heap. When that thread tries to
            // execute "code" at a heap address, it gets SIGILL.
            // Flush the host-side stdout/stderr pipes before killing the
            // process group, so buffered output (e.g. npm help) is visible.
            if (sig == SIGILL_ || sig == SIGBUS_) {
                struct cpu_state *cpu = &current->cpu;
                if (cpu->pc >= 0xb0000000 && cpu->pc < 0xf0000000) {
                    do_exit_group(1 << 8);
                    return;
                }
            }
#endif
            do_exit_group(sig);
    }

    struct sigaction_ *action = &sighand->action[info->sig];
#ifdef GUEST_X86_64
    setup_frame_x86_64(action, info, mask);
#else
    bool need_siginfo = action->flags & SA_SIGINFO_;
#if defined(GUEST_ARM64)
    // ARM64 only provides __kernel_rt_sigreturn in the VDSO.
    // Always use an rt_sigframe for signal delivery.
    need_siginfo = true;

    // SA_RESTART: if this handler asked for automatic restart and the syscall
    // we're interrupting returned EINTR, rewind PC to the `svc #0` instruction
    // (4 bytes back) and restore the original first argument (x0), which the
    // return value clobbered. The signal frame we save next captures this
    // rewound PC, so when the handler returns via rt_sigreturn the syscall
    // re-executes instead of surfacing EINTR. Load-bearing for JSC's SIGPWR
    // GC-safepoint handshake, which registers SA_RESTART and otherwise
    // livelocks re-signalling a thread whose futex keeps returning EINTR.
    // syscall_restartable is a sticky flag: it stays set if an earlier EINTR
    // futex/epoll/read/write delivered a signal whose handler lacked SA_RESTART
    // (no rewind happened). Guarding the rewind on the flag alone is unsafe —
    // a later non-syscall interrupt (INT_TIMER every ~1024 blocks, INT_GPF on
    // demand-map/CoW) runs receive_signals() too, and if a NEW SA_RESTART signal
    // is pending it would rewind PC into the middle of ordinary code. Require
    // cpu.pc to still equal the interrupted syscall's return PC (svc_addr+4), so
    // the rewind can only fire when we truly are just past that svc.
    if ((action->flags & SA_RESTART_) && current->syscall_restartable &&
            current->cpu.pc == current->syscall_restart_pc) {
        current->cpu.pc -= 4;
        current->cpu.regs[0] = current->syscall_restart_arg0;
    }
    // Either way a handler ran: without SA_RESTART it sees EINTR, and the
    // no-handler restart in receive_signals() must not fire as well.
    current->syscall_restartable = false;
#else
    // x86: rewind over `int $0x80` and put the syscall number back in eax.
    if ((action->flags & SA_RESTART_) && current->syscall_restartable &&
            current->cpu.eip == current->syscall_restart_pc) {
        current->cpu.eip -= 2;
        current->cpu.eax = current->syscall_restart_num;
        current->syscall_restartable = false;
    }
#endif

    // setup the frame
    union {
        struct sigframe_ sigframe;
        struct rt_sigframe_ rt_sigframe;
    } frame = {};
    size_t frame_size;
    if (need_siginfo) {
        setup_rt_sigframe(info, &frame.rt_sigframe);
        frame_size = sizeof(frame.rt_sigframe);
    } else {
        setup_sigframe(info, &frame.sigframe);
        frame_size = sizeof(frame.sigframe);
    }

#if defined(GUEST_ARM64)
    addr_t sp = current->cpu.sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t sp = current->cpu.esp;
#endif
    // Only switch to the alternate signal stack when the handler was
    // registered with SA_ONSTACK. iSH previously switched whenever an altstack
    // existed at all, ignoring the flag — that put EVERY handler on the
    // altstack. JSC's GC installs an altstack (for SIGSEGV) but registers its
    // SIGPWR thread-suspend handler WITHOUT SA_ONSTACK: that handler compares
    // the interrupted sp against the thread's own stack bounds to decide
    // whether to actually suspend (sem_post + sigsuspend) or bail. Running it
    // on the altstack made sp fall outside those bounds, so the handler took
    // the bail path and never parked — the GC suspender then re-signalled
    // forever (the claude-cli startup deadlock).
    if ((action->flags & SA_ONSTACK_) && current->altstack &&
            !is_on_altstack(sp, current)) {
        sp = current->altstack + current->altstack_size;
    }
    if (xsave_extra) {
        // do as the kernel does
        // this is superhypermega condensed version of fpu__alloc_mathframe in
        // arch/x86/kernel/fpu/signal.c
        sp -= xsave_extra;
        sp &=~ 0x3f;
        sp -= fxsave_extra;
    }
#if !defined(GUEST_ARM64)
    // FPU state area (fpu__alloc_mathframe): 16-byte aligned, below the frame
    sp -= sizeof(struct fpstate_);
    sp &= ~0xf;
    addr_t fpstate_addr = sp;
    {
        struct fpstate_ fps;
        save_fpstate(&fps, &current->cpu);
        if (user_write(fpstate_addr, &fps, sizeof(fps)))
            fpstate_addr = 0;
        if (need_siginfo)
            frame.rt_sigframe.uc.mcontext.fpstate = fpstate_addr;
        else
            frame.sigframe.sc.fpstate = fpstate_addr;
    }
#endif
    sp -= frame_size;
#if defined(GUEST_ARM64)
    // ARM64 requires the stack to be 16-byte aligned.
    sp &= ~0xf;
#else
    // align sp + 4 on a 16-byte boundary because that's what the abi says
    sp = ((sp + 4) & ~0xf) - 4;
#endif

    // these have to be filled in after the location of the frame is known
    if (need_siginfo) {
        frame.rt_sigframe.pinfo = sp + offsetof(struct rt_sigframe_, info);
        frame.rt_sigframe.puc = sp + offsetof(struct rt_sigframe_, uc);
    }

    // install frame. The registers are changed only after that: without a
    // stack for this handler, SIGSEGV's may have one, and it is told where the
    // program was.
    if (user_write(sp, &frame, frame_size)) {
        printk("failed to install frame for %d at %#x\n", info->sig, sp);
        force_sigsegv_locked(info->sig);
        return;
    }
    block_for_handler(action, info->sig, mask);

    // set up registers for signal handler
#if defined(GUEST_ARM64)
    // ARM64 spec: exceptions clear the exclusive monitor
    current->cpu.excl_addr = UINT64_MAX;
    current->cpu.pc = action->handler;
    current->cpu.sp = sp;
    // ARM64 ABI: x0=signum, x1=siginfo*, x2=ucontext*
    current->cpu.regs[0] = info->sig;
    current->cpu.regs[1] = frame.rt_sigframe.pinfo;
    current->cpu.regs[2] = frame.rt_sigframe.puc;
    // Set LR to the signal return trampoline.
    current->cpu.regs[30] = frame.rt_sigframe.restorer;
#else
    current->cpu.eax = info->sig;
    current->cpu.eip = action->handler;
    current->cpu.esp = sp;
    if (need_siginfo) {
        current->cpu.edx = frame.rt_sigframe.pinfo;
        current->cpu.ecx = frame.rt_sigframe.puc;
    }
    // the handler starts with a clean FPU, like on Linux
    current->cpu.fcw = 0x37f;
    current->cpu.fsw = 0;
    current->cpu.mxcsr = 0x1f80;
#endif
#endif // GUEST_X86_64

    if (action->flags & SA_RESETHAND_)
        *action = (struct sigaction_) {.handler = SIG_DFL_};
}

void signal_delivery_stop(int sig, struct siginfo_ *info) {
    lock(&current->ptrace.lock);
    current->ptrace.stopped = true;
    current->ptrace.signal = sig;
    current->ptrace.info = *info;
    unlock(&current->ptrace.lock);

    // Without the lock of the caller's: the parent may be a thread of this very
    // process, with the same handlers and the same lock. With pids_lock, by
    // which a parent goes, and which is taken before the other everywhere.
    unlock(&current->sighand->lock);
    lock(&pids_lock);
    if (current->parent != NULL) {
        notify(&current->parent->group->child_exit);
        // TODO add siginfo
        send_signal(current->parent, current->group->leader->exit_signal, SIGINFO_NIL);
    }
    unlock(&pids_lock);

    lock(&current->ptrace.lock);
    while (current->ptrace.stopped) {
        wait_for_ignore_signals(&current->ptrace.cond, &current->ptrace.lock, NULL);
        lock(&current->sighand->lock);
        bool got_sigkill = sigset_has(current->pending, SIGKILL_);
        unlock(&current->sighand->lock);
        if (got_sigkill) {
            STRACE("%d received a SIGKILL in signal delivery stop\n", current->pid);
            current->ptrace.stopped = false;    // who asks after it now finds nobody
            unlock(&current->ptrace.lock);
            do_exit_group(SIGKILL_);
        }
    }
    unlock(&current->ptrace.lock);
    lock(&current->sighand->lock);
}

// Take a queued signal in `set` off a task's queue: the oldest, but one that
// the thread raised itself, a fault, before all others. Its frame has to say
// where the thread was. With another signal's frame made first, that was the
// start of the other one's handler. sighand->lock is held.
static bool take_signal(struct task *task, sigset_t_ set, struct siginfo_ *info) {
    const sigset_t_ faults = sig_mask(SIGILL_) | sig_mask(SIGTRAP_) | sig_mask(SIGBUS_) |
        sig_mask(SIGFPE_) | sig_mask(SIGSEGV_) | sig_mask(SIGSYS_);
    struct sigqueue *sigqueue, *taken = NULL;
    list_for_each_entry(&task->queue, sigqueue, queue) {
        if (!sigset_has(set, sigqueue->info.sig))
            continue;
        bool fault = sigset_has(faults, sigqueue->info.sig) && sigqueue->info.code > SI_USER_;
        if (fault || taken == NULL)
            taken = sigqueue;
        if (fault)
            break;
    }
    if (taken == NULL)
        return false;
    *info = taken->info;
    list_remove(&taken->queue);
    free(taken);
    // The signal stays pending only while another instance of it is
    // queued (real-time signals). Left set, the bit made every later one
    // look like a duplicate, so a sigwait() loop saw each signal once.
    list_for_each_entry(&task->queue, sigqueue, queue) {
        if (sigqueue->info.sig == info->sig)
            return true;
    }
    sigset_del(&task->pending, info->sig);
    return true;
}

void receive_signals() {
    struct sighand *sighand = current->sighand;
    if (sighand == NULL)
        return;
    // Usually there is nothing to do. This runs at every syscall return,
    // and taking the sighand lock, shared by the threads of a process, at
    // that rate had the 12 threads of a typst compile waiting on it (15% of
    // the emulator's mutex waits). pending is set under that lock and the
    // sender then pokes the thread (deliver_signal_unlocked), so a signal
    // this unlocked read misses is received at the interrupt the poke causes.
    if (__atomic_load_n(&current->pending, __ATOMIC_ACQUIRE) == 0 && !current->has_saved_mask &&
            !__atomic_load_n(&current->group->stopped, __ATOMIC_ACQUIRE))
        return;

    lock(&current->group->lock);
    bool was_stopped = current->group->stopped;
    unlock(&current->group->lock);
    lock(&sighand->lock);

    // A saved mask means that the last system call was a call like sigsuspend
    // that changes the mask during the call. Only ignore a signal right now if
    // it was both blocked during the call and should still be blocked after
    // the call.
    sigset_t_ mask = current->blocked;
    if (current->has_saved_mask) {
        current->has_saved_mask = false;
        current->blocked = current->saved_mask;
    }

    // Both can change with each signal: what a handler blocks stays in the
    // queue until it returns.
    struct siginfo_ info;
    bool received = false;
    while (take_signal(current, ~(mask & current->blocked), &info)) {
        received = true;

        if (current->ptrace.traced && info.sig != SIGKILL_) {
            // This notifies the parent, goes to sleep, and waits for the
            // parent to tell it to continue.
            // Any signals received while waiting are left on the queue, except
            // for SIGKILL_, which causes an immediate exit.
            signal_delivery_stop(info.sig, &info);
        } else {
            receive_signal(sighand, &info, &mask);
        }
    }

#if defined(GUEST_ARM64)
    // The signals that interrupted a restartable syscall ran no handler (they
    // were ignored, or stopped and continued us): Linux restarts the syscall
    // transparently, so the caller never sees this EINTR. A handler, if one
    // ran, has already settled it and cleared the flag.
    if (received && current->syscall_restartable &&
            current->cpu.pc == current->syscall_restart_pc &&
            current->cpu.regs[0] == (uint64_t) (int64_t) _EINTR) {
        current->cpu.pc -= 4;
        current->cpu.regs[0] = current->syscall_restart_arg0;
        current->syscall_restartable = false;
    }
#elif defined(GUEST_X86_64)
    if (received && current->syscall_restartable &&
            current->cpu.rip == current->syscall_restart_pc &&
            current->cpu.rax == (uint64_t) (int64_t) _EINTR) {
        current->cpu.rip -= 2;
        current->cpu.rax = current->syscall_restart_num;
        current->syscall_restartable = false;
    }
#endif
    (void) received;

    unlock(&sighand->lock);

    // this got moved out of the switch case in receive_signal to fix locking problems
    if (!was_stopped) {
        lock(&current->group->lock);
        bool now_stopped = current->group->stopped;
        unlock(&current->group->lock);
        if (now_stopped) {
            lock(&pids_lock);
            // init has no parent to tell (`kill -STOP 1` faulted here)
            if (current->parent != NULL) {
                notify(&current->parent->group->child_exit);
                // TODO add siginfo
                send_signal(current->parent, current->group->leader->exit_signal, SIGINFO_NIL);
            }
            unlock(&pids_lock);
        }
    }
}

#if defined(GUEST_X86_64)
static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    cpu->r8 = context->r8;
    cpu->r9 = context->r9;
    cpu->r10 = context->r10;
    cpu->r11 = context->r11;
    cpu->r12 = context->r12;
    cpu->r13 = context->r13;
    cpu->r14 = context->r14;
    cpu->r15 = context->r15;
    cpu->rdi = context->di;
    cpu->rsi = context->si;
    cpu->rbp = context->bp;
    cpu->rbx = context->bx;
    cpu->rdx = context->dx;
    cpu->rax = context->ax;
    cpu->rcx = context->cx;
    cpu->rsp = context->sp;
    cpu->rip = context->ip;
    collapse_flags(cpu);
    // AC, RF, OF, DF, TF, SF, ZF, AF, PF, CF, as on i386
    const dword_t use_flags = 0b1010000110111010101;
    cpu->eflags = (context->flags & use_flags) | (cpu->eflags & ~use_flags);
    cpu->df_offset = (cpu->eflags & DF_FLAG) ? -1 : 1;
    expand_flags(cpu);
}

int64_t sys_rt_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct rt_sigframe_ frame;
    // the handler's ret popped pretcode
    addr_t frame_addr = cpu->rsp - 8;
    if (user_get(frame_addr, frame)) {
        force_signal(SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.uc.mcontext, cpu);
    if (frame.uc.mcontext.fpstate != 0) {
        struct fpstate_ fps;
        if (user_get(frame.uc.mcontext.fpstate, fps) == 0)
            restore_fpstate(cpu, &fps);
    }

    lock(&current->sighand->lock);
    if (!is_on_altstack(frame_addr, current) &&
            frame.uc.stack.size >= MINSIGSTKSZ_) {
        current->altstack = frame.uc.stack.stack;
        current->altstack_size = frame.uc.stack.size;
    }
    sigmask_set(frame.uc.sigmask);
    unlock(&current->sighand->lock);
    return (int64_t) cpu->rax;
}

int64_t sys_sigreturn() {
    return _ENOSYS;
}
#elif defined(GUEST_ARM64)
static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    memcpy(cpu->regs, context->regs, sizeof(cpu->regs));
    cpu->sp = context->sp;
    cpu->pc = context->pc;
    arm64_set_nzcv(cpu, (uint32_t)context->pstate);

    // Restore FPSIMD context from extension area
    struct fpsimd_context_ *fpsimd = (struct fpsimd_context_ *)context->__reserved;
    if (fpsimd->magic == FPSIMD_MAGIC) {
        cpu->fpsr = fpsimd->fpsr;
        cpu->fpcr = fpsimd->fpcr;
        for (int i = 0; i < 32; i++) {
            cpu->fp[i].q = fpsimd->vregs[i];
        }
    }
}
#else
static void restore_sigcontext(struct sigcontext_ *context, struct cpu_state *cpu) {
    cpu->eax = context->ax;
    cpu->ebx = context->bx;
    cpu->ecx = context->cx;
    cpu->edx = context->dx;
    cpu->edi = context->di;
    cpu->esi = context->si;
    cpu->ebp = context->bp;
    cpu->esp = context->sp;
    cpu->eip = context->ip;
    collapse_flags(cpu);

    // Use AC, RF, OF, DF, TF, SF, ZF, AF, PF, CF
#define USE_FLAGS 0b1010000110111010101
    cpu->eflags = (context->flags & USE_FLAGS) | (cpu->eflags & ~USE_FLAGS);
    // The gadgets read the arithmetic flags from the lazy state (res, cf,
    // of, flags_res...), which still holds the handler's last operation:
    // rebuild it from the restored eflags, or the interrupted code's next
    // jcc tests the handler's flags (Go's `TESTL $7, ptr; JZ` between a
    // preemption signal and its sigreturn panicked "unaligned 64-bit atomic").
    expand_flags(cpu);
}
#endif

#ifndef GUEST_X86_64
int64_t sys_rt_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct rt_sigframe_ frame;
#if defined(GUEST_ARM64)
    addr_t sp = cpu->sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t sp = cpu->esp;
#endif
#if defined(GUEST_ARM64)
    // ARM64 keeps SP pointing at the start of the frame.
    addr_t frame_addr = sp;
#else
    // esp/sp points past the first field of the frame
    addr_t frame_addr = sp - offsetof(struct rt_sigframe_, sig);
#endif
    if (user_get(frame_addr, frame)) {
        force_signal(SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.uc.mcontext, cpu);
#if !defined(GUEST_ARM64)
    if (frame.uc.mcontext.fpstate != 0) {
        struct fpstate_ fps;
        if (user_get(frame.uc.mcontext.fpstate, fps) == 0)
            restore_fpstate(cpu, &fps);
    }
#endif

    lock(&current->sighand->lock);
    // FIXME this duplicates logic from sys_sigaltstack
    if (!is_on_altstack(sp, current) &&
            frame.uc.stack.size >= MINSIGSTKSZ_) {
        current->altstack = frame.uc.stack.stack;
        current->altstack_size = frame.uc.stack.size;
    }
    sigmask_set(frame.uc.sigmask);
    unlock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    // Return the full 64-bit x0 from the restored context.
    // IMPORTANT: The caller (handle_interrupt) must NOT modify x0 after
    // this returns, because the full register state was restored from the
    // signal frame. We return int64_t to preserve all 64 bits.
    return (int64_t)cpu->regs[0];
#else
    return cpu->eax;
#endif
}

int64_t sys_sigreturn() {
    struct cpu_state *cpu = &current->cpu;
    struct sigframe_ frame;
#if defined(GUEST_ARM64)
    addr_t sp = cpu->sp;  // Use addr_t (64-bit) for ARM64
#else
    dword_t sp = cpu->esp;
#endif
#if defined(GUEST_ARM64)
    // ARM64 keeps SP pointing at the start of the frame.
    addr_t frame_addr = sp;
#else
    // esp/sp points past the first two fields of the frame
    addr_t frame_addr = sp - offsetof(struct sigframe_, sc);
#endif
    if (user_get(frame_addr, frame)) {
        force_signal(SIGSEGV_, SIGINFO_NIL);
        return _EFAULT;
    }
    restore_sigcontext(&frame.sc, cpu);
#if !defined(GUEST_ARM64)
    if (frame.sc.fpstate != 0) {
        struct fpstate_ fps;
        if (user_get(frame.sc.fpstate, fps) == 0)
            restore_fpstate(cpu, &fps);
    }
#endif

    lock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    sigmask_set(current->blocked);
#else
    sigset_t_ oldmask = ((sigset_t_) frame.extramask << 32) | frame.sc.oldmask;
    sigmask_set(oldmask);
#endif
    unlock(&current->sighand->lock);
#if defined(GUEST_ARM64)
    return (int64_t)cpu->regs[0];
#else
    return cpu->eax;
#endif
}

#endif // GUEST_X86_64

struct sighand *sighand_new() {
    struct sighand *sighand = malloc(sizeof(struct sighand));
    if (sighand == NULL)
        return NULL;
    memset(sighand, 0, sizeof(struct sighand));
    sighand->refcount = 1;
    lock_init(&sighand->lock);
    return sighand;
}

struct sighand *sighand_copy(struct sighand *sighand) {
    struct sighand *new_sighand = sighand_new();
    if (new_sighand == NULL)
        return NULL;
    memcpy(new_sighand->action, sighand->action, sizeof(new_sighand->action));
    return new_sighand;
}

void sighand_release(struct sighand *sighand) {
    if (--sighand->refcount == 0) {
        free(sighand);
    }
}

static int do_sigaction(int sig, const struct sigaction_ *action, struct sigaction_ *oldaction) {
    // A negative one, too: action[] is written at this number.
    if (sig < 1 || sig >= NUM_SIGS)
        return _EINVAL;
    if (!signal_is_blockable(sig))
        return _EINVAL;

    struct sighand *sighand = current->sighand;
    lock(&sighand->lock);
    if (oldaction)
        *oldaction = sighand->action[sig];
    if (action)
        sighand->action[sig] = *action;
    unlock(&sighand->lock);
    return 0;
}

dword_t sys_rt_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr, dword_t sigset_size) {
    if (!sigset_size_valid(sigset_size))
        return _EINVAL;
    struct sigaction_ action = {}, oldaction;
    if (action_addr != 0) {
#if defined(GUEST_64BIT)
        int err = user_get_sigaction_arm64(action_addr, sigset_size, &action);
        if (err)
            return err;
#else
        if (user_get(action_addr, action))
            return _EFAULT;
#endif
    }
    STRACE("rt_sigaction(%d, %#x {handler=%#x, flags=%#x, restorer=%#x, mask=%#llx}, 0x%x, %d)", signum,
            action_addr, action.handler, action.flags, action.restorer,
            (unsigned long long) action.mask, oldaction_addr, sigset_size);

    int err = do_sigaction(signum,
            action_addr ? &action : NULL,
            oldaction_addr ? &oldaction : NULL);
    if (err < 0)
        return err;

    if (oldaction_addr != 0)
    {
#if defined(GUEST_64BIT)
        int err = user_put_sigaction_arm64(oldaction_addr, sigset_size, &oldaction);
        if (err)
            return err;
#else
        if (user_put(oldaction_addr, oldaction))
            return _EFAULT;
#endif
    }
    return err;
}

dword_t sys_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr) {
    return sys_rt_sigaction(signum, action_addr, oldaction_addr, 1);
}

static void sigmask_set(sigset_t_ set) {
    current->blocked = (set & ~UNBLOCKABLE_MASK);
}

static void sigmask_set_temp_unlocked(sigset_t_ mask) {
    current->saved_mask = current->blocked;
    current->has_saved_mask = true;
    sigmask_set(mask);
}

void sigmask_set_temp(sigset_t_ mask) {
    lock(&current->sighand->lock);
    sigmask_set_temp_unlocked(mask);
    unlock(&current->sighand->lock);
}

static int do_sigprocmask(dword_t how, sigset_t_ set) {
    if (how == SIG_BLOCK_)
        sigmask_set(current->blocked | set);
    else if (how == SIG_UNBLOCK_)
        sigmask_set(current->blocked & ~set);
    else if (how == SIG_SETMASK_)
        sigmask_set(set);
    else
        return _EINVAL;
    return 0;
}

dword_t sys_rt_sigprocmask(dword_t how, addr_t set_addr, addr_t oldset_addr, dword_t size) {
    if (!sigset_size_valid(size))
        return _EINVAL;

    sigset_t_ set;
    if (set_addr != 0) {
        int err = user_get_sigset(set_addr, size, &set);
        if (err)
            return err;
    }
    STRACE("rt_sigprocmask(%s, %#llx, %#x, %d)",
            how == SIG_BLOCK_ ? "SIG_BLOCK" :
            how == SIG_UNBLOCK_ ? "SIG_UNBLOCK" :
            how == SIG_SETMASK_ ? "SIG_SETMASK" : "??",
            set_addr != 0 ? (long long) set : -1, oldset_addr, size);

    if (oldset_addr != 0) {
        int err = user_put_sigset(oldset_addr, size, current->blocked);
        if (err)
            return err;
    }
    if (set_addr != 0) {
        struct sighand *sighand = current->sighand;
        lock(&sighand->lock);
        int err = do_sigprocmask(how, set);
        unlock(&sighand->lock);
        if (err < 0)
            return err;
    }
    return 0;
}

int_t sys_rt_sigpending(addr_t set_addr, dword_t size) {
    STRACE("rt_sigpending(%#x, %d)", set_addr, size);
    // as defined by the standard
    sigset_t_ pending = current->pending & current->blocked;
    return user_put_sigset(set_addr, size, pending);
}

static bool is_on_altstack(addr_t sp, struct task *task) {
    return sp > task->altstack && sp <= task->altstack + task->altstack_size;
}

static void altstack_to_user(struct task *task, struct stack_t_ *user_stack) {
    user_stack->stack = task->altstack;
    user_stack->size = task->altstack_size;
    user_stack->flags = 0;
    if (task->altstack == 0)
        user_stack->flags |= SS_DISABLE_;
#if defined(GUEST_ARM64)
    if (is_on_altstack(task->cpu.sp, task))
#else
    if (is_on_altstack(task->cpu.esp, task))
#endif
        user_stack->flags |= SS_ONSTACK_;
}

dword_t sys_sigaltstack(addr_t ss_addr, addr_t old_ss_addr) {
    STRACE("sigaltstack(0x%x, 0x%x)", ss_addr, old_ss_addr);
    // only ever touched by its own thread: no lock
    if (old_ss_addr != 0) {
        struct stack_t_ old_ss;
        altstack_to_user(current, &old_ss);
        if (user_put(old_ss_addr, old_ss))
            return _EFAULT;
    }
    if (ss_addr != 0) {
#if defined(GUEST_ARM64)
        if (is_on_altstack(current->cpu.sp, current))
#else
        if (is_on_altstack(current->cpu.esp, current))
#endif
            return _EPERM;
        struct stack_t_ ss;
        if (user_get(ss_addr, ss))
            return _EFAULT;
        if (ss.flags & SS_DISABLE_) {
            current->altstack = 0;
            current->altstack_size = 0;
        } else {
            if (ss.size < MINSIGSTKSZ_)
                return _ENOMEM;
            current->altstack = ss.stack;
            current->altstack_size = ss.size;
        }
    }
    return 0;
}

int_t sys_rt_sigsuspend(addr_t mask_addr, uint_t size) {
    sigset_t_ mask;
    int err = user_get_sigset(mask_addr, size, &mask);
    if (err)
        return err;
    STRACE("sigsuspend(0x%llx) = ...\n", (long long) mask);

    lock(&current->sighand->lock);
    sigmask_set_temp_unlocked(mask);
    while (wait_for(&current->pause, &current->sighand->lock, NULL) != _EINTR)
        continue;
    unlock(&current->sighand->lock);
    STRACE("%d done sigsuspend", current->pid);
    return _EINTR;
}

int_t sys_pause() {
    lock(&current->sighand->lock);
    while (wait_for(&current->pause, &current->sighand->lock, NULL) != _EINTR)
        continue;
    unlock(&current->sighand->lock);
    return _EINTR;
}

// Consume a signal in `set` pending for this thread, or for `other` (NULL, or
// a thread sharing this one's sighand), waiting for one if `wait`: until
// `timeout` has passed, or for ever if it is NULL.
static int dequeue_signal(sigset_t_ set, bool wait, struct timespec *timeout, struct task *other, struct siginfo_ *info) {
    lock(&current->sighand->lock);
    assert(current->waiting == 0);
    current->waiting = set;
    // A signal in `set` is normally BLOCKED by the caller — that is how
    // sigwait/sigtimedwait are used (bind9's isc_app_run blocks SIGTERM/SIGINT
    // in every thread and waits for them here). wait_for() classifies a wakeup
    // as "real" only when (pending & ~blocked) != 0, so a delivery of a blocked
    // signal — the only kind this syscall exists to consume — always reads as a
    // spurious wakeup: deliver_signal queues it and notifies waiting_cond, we
    // wake, wait_for returns 0, and the old `while (wait_err == 0)` loop went
    // straight back to sleep. Forever. Field case: bind-tools nslookup prints
    // its answer, isc_app_shutdown raises SIGTERM at the sigwaiting main
    // thread, the wake is discarded, and the process hangs with
    // pending=0x4002 blocked=0x4003 (SIGTERM+SIGINT delivered, never consumed);
    // Ctrl-C dies the same way, and only unblockable SIGKILL gets through.
    // The loop must therefore check for awaited-signal arrival itself, before
    // every sleep — which also consumes a signal that was already pending on
    // entry, as POSIX requires.
    int err = 0;
    while (!take_signal(current, set, info) && !(other != NULL && take_signal(other, set, info))) {
        err = wait ? wait_for(&current->pause, &current->sighand->lock, timeout) : _EAGAIN;
        if (err != 0) {
            // It may have come with whatever ended the wait
            if (take_signal(current, set, info))
                err = 0;
            break;
        }
    }
    current->waiting = 0;
    unlock(&current->sighand->lock);
    return err == _ETIMEDOUT ? _EAGAIN : err;
}

int signal_dequeue(sigset_t_ set, bool wait, struct task *other, struct siginfo_ *info) {
    return dequeue_signal(set, wait, NULL, other, info);
}

int_t sys_rt_sigtimedwait(addr_t set_addr, addr_t info_addr, addr_t timeout_addr, uint_t set_size) {
    sigset_t_ set;
    int err = user_get_sigset(set_addr, set_size, &set);
    if (err)
        return err;
    struct timespec timeout;
    if (timeout_addr != 0) {
        struct timespec_ fake_timeout;
        if (user_get(timeout_addr, fake_timeout))
            return _EFAULT;
        if (!timespec_take(&fake_timeout))
            return _EINVAL;
        timeout.tv_sec = fake_timeout.sec;
        timeout.tv_nsec = fake_timeout.nsec;
    }
    STRACE("sigtimedwait(%#llx, %#x, %#x) = ...\n", (long long) set, info_addr, timeout_addr);

    struct siginfo_ info;
    err = dequeue_signal(set, true, timeout_addr == 0 ? NULL : &timeout, NULL, &info);
    if (err < 0)
        return err;
    if (info_addr != 0)
        if (user_put(info_addr, info))
            return _EFAULT;
    STRACE("done sigtimedwait = %d\n", info.sig);
    return info.sig;
}

// A signal sent to a process goes to one of its threads that does not block
// it, the leader when it can take it (Linux's complete_signal()); with every
// thread blocking it, it stays pending on the leader. It used to always go
// to the leader, so a process whose main thread blocks a signal that another
// thread waits for (the usual signal-handling-thread pattern) never ran the
// handler. Called with pids_lock held.
static struct task *process_signal_target(struct task *task, int sig) {
    struct tgroup *group = task->group;
    struct task *leader = group->leader;
    if (sig == SIGKILL_ || sig == SIGSTOP_)
        return leader;
    lock(&group->lock);
    struct task *target = leader;
    if (leader->exiting || leader->zombie || leader->sighand == NULL ||
            sigset_has(leader->blocked & ~leader->waiting, sig)) {
        struct task *t;
        list_for_each_entry(&group->threads, t, group_links) {
            if (!t->exiting && !t->zombie && t->sighand != NULL &&
                    !sigset_has(t->blocked & ~t->waiting, sig)) {
                target = t;
                break;
            }
        }
    }
    unlock(&group->lock);
    return target;
}

static int kill_task(struct task *task, dword_t sig) {
    if (current->uid != task->uid &&
            current->uid != task->suid &&
            current->euid != task->uid &&
            current->euid != task->suid &&
            !root_over_task(task))
        return _EPERM;
    struct siginfo_ info = {
        .code = SI_USER_,
        .kill.pid = current->tgid,
        .kill.uid = current->uid,
    };
    send_signal(task, sig, info);
    return 0;
}

// kill() and friends address the process the task belongs to.
static int kill_process(struct task *task, dword_t sig) {
    return kill_task(sig == 0 ? task : process_signal_target(task, sig), sig);
}

// pids_lock is held, and do_kill releases it.
// [T-ish-kill-group-double-unlock] A process group that no longer exists
// used to unlock it here too, so do_kill unlocked it twice: harmless by luck
// with pthread mutexes, but on Windows an SRW lock released twice stays
// locked with no owner, and every fork, exit, kill and /proc read waited
// forever (codex killing its finished code-mode host's group).
static int kill_group(pid_t_ pgid, dword_t sig) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        return _ESRCH;
    struct tgroup *tgroup;
    int err = _EPERM;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        int kill_err = kill_process(tgroup->leader, sig);
        // killing a group should return an error only if no process can be signaled
        if (err == _EPERM)
            err = kill_err;
    }
    return err;
}

static int kill_everything(dword_t sig) {
    int err = _EPERM;
    for (int i = 2; i < MAX_PID; i++) {
        struct task *task = pid_get_task(i);
        if (task == NULL || task == current || !task_is_leader(task) || pid_nr(i) <= 1)
            continue;
        int kill_err = kill_process(task, sig);
        if (err == _EPERM)
            err = kill_err;
    }
    return err;
}

static int do_kill(pid_t_ pid, dword_t sig, pid_t_ tgid, bool thread) {
    STRACE("kill(%d, %d)", pid, sig);
    if (sig >= NUM_SIGS)
        return _EINVAL;
    int err;
    lock(&pids_lock);
    // by the numbers of the first namespace from here on
    if (pid == 0)
        pid = -current->group->pgid;
    else if (pid != -1)
        pid = pid > 0 ? (pid_t_) pid_from(pid) : -(pid_t_) pid_from(-pid);
    if (tgid != 0)
        tgid = pid_from(tgid);
    if (pid == 0) {
        unlock(&pids_lock);
        return _ESRCH;
    }

    if (pid == -1) {
        err = kill_everything(sig);
    } else if (pid < 0) {
        err = kill_group(-pid, sig);
    } else {
        struct task *task = pid_get_task(pid);
        if (task == NULL) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        // If tgid is nonzero, it must be correct
        if (tgid != 0 && task->tgid != tgid) {
            unlock(&pids_lock);
            return _ESRCH;
        }

        err = thread ? kill_task(task, sig) : kill_process(task, sig);
    }

    unlock(&pids_lock);
    return err;
}

dword_t sys_kill(pid_t_ pid, dword_t sig) {
    return do_kill(pid, sig, 0, false);
}
dword_t sys_tgkill(pid_t_ tgid, pid_t_ tid, dword_t sig) {
    if (tid <= 0 || tgid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, tgid, true);
}
dword_t sys_tkill(pid_t_ tid, dword_t sig) {
    if (tid <= 0)
        return _EINVAL;
    return do_kill(tid, sig, 0, true);
}
