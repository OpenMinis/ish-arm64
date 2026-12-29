#ifndef SIGNAL_H
#define SIGNAL_H

#include "misc.h"
#include "util/list.h"
#include "util/sync.h"
struct task;

typedef qword_t sigset_t_;

#define SIG_ERR_ -1
#define SIG_DFL_ 0
#define SIG_IGN_ 1

#define SA_ONSTACK_ 0x08000000
#define SA_SIGINFO_ 4
#define SA_RESTART_ 0x10000000
#define SA_NODEFER_ 0x40000000
#define SA_RESETHAND_ 0x80000000

struct sigaction_ {
    addr_t handler;
    dword_t flags;
    addr_t restorer;
    sigset_t_ mask;
} __attribute__((packed));

#define NUM_SIGS 64

#define	SIGHUP_    1
#define	SIGINT_    2
#define	SIGQUIT_   3
#define	SIGILL_    4
#define	SIGTRAP_   5
#define	SIGABRT_   6
#define	SIGIOT_    6
#define	SIGBUS_    7
#define	SIGFPE_    8
#define	SIGKILL_   9
#define	SIGUSR1_   10
#define	SIGSEGV_   11
#define	SIGUSR2_   12
#define	SIGPIPE_   13
#define	SIGALRM_   14
#define	SIGTERM_   15
#define	SIGSTKFLT_ 16
#define	SIGCHLD_   17
#define	SIGCONT_   18
#define	SIGSTOP_   19
#define	SIGTSTP_   20
#define	SIGTTIN_   21
#define	SIGTTOU_   22
#define	SIGURG_    23
#define	SIGXCPU_   24
#define	SIGXFSZ_   25
#define	SIGVTALRM_ 26
#define	SIGPROF_   27
#define	SIGWINCH_  28
#define	SIGIO_     29
#define	SIGPWR_    30
#define SIGSYS_    31

#define SI_USER_ 0
#define SI_TIMER_ -2
#define SI_TKILL_ -6
#define SI_KERNEL_ 128
// SIGFPE's codes
#define FPE_INTDIV_ 1
#define FPE_FLTINV_ 7
// si_code values for SIGCHLD (see waitid(2))
#define CLD_EXITED_ 1
#define CLD_KILLED_ 2
#define CLD_DUMPED_ 3
#define CLD_TRAPPED_ 4
#define CLD_STOPPED_ 5
#define CLD_CONTINUED_ 6
#define TRAP_TRACE_ 2
#define BUS_ADRALN_ 1
#define SEGV_MAPERR_ 1
#define SEGV_ACCERR_ 2
#define BUS_ADRERR_ 2

union sigval_ {
    int_t sv_int;
    addr_t sv_ptr;
};

struct siginfo_ {
    int_t sig;
    int_t sig_errno;
    int_t code;
    union {
        struct {
            pid_t_ pid;
            uid_t_ uid;
        } kill;
        struct {
            pid_t_ pid;
            uid_t_ uid;
            int_t status;
            clock_t_ utime;
            clock_t_ stime;
        } child;
        struct {
            addr_t addr;
        } fault;
        struct {
            addr_t addr;
            int_t syscall;
        } sigsys;
        struct {
            int_t timer;
            int_t overrun;
            union sigval_ value;
            int_t _private;
        } timer;
    };
};

// a reasonable default siginfo
static const struct siginfo_ SIGINFO_NIL = {
    .code = SI_KERNEL_,
};

struct sigqueue {
    struct list queue;
    struct siginfo_ info;
};

struct sigevent_ {
    union sigval_ value;  // offset 0, size 8
    int_t signo;          // offset 8, size 4
    int_t method;         // offset 12, size 4
#ifdef GUEST_64BIT
    // ARM64: struct sigevent is 64 bytes with additional fields
    // sigev_notify_function, sigev_notify_attributes, padding
    union {
        pid_t_ tid;       // for SIGEV_THREAD_ID
        char _pad[48];    // padding to reach 64 bytes total (8+4+4+48=64)
    };
#else
    pid_t_ tid;
#endif
};

// send a signal
// you better make sure the task isn't gonna get freed under me (pids_lock or current)
void send_signal(struct task *task, int sig, struct siginfo_ info);
// send a signal without regard for whether the signal is blocked or ignored
void deliver_signal(struct task *task, int sig, struct siginfo_ info);
// send current a signal for what it did itself, a fault: it cannot wait or be
// ignored, the thread would only do the same again. Blocked or ignored it ends
// the process, as Linux's force_sig_fault() does.
void force_signal(int sig, struct siginfo_ info);
// send a signal to current if it's not blocked or ignored, return whether that worked
// exists specifically for sending SIGTTIN/SIGTTOU
bool try_self_signal(int sig);
// send a signal to all processes in a group, could return ESRCH
int send_group_signal(dword_t pgid, int sig, struct siginfo_ info);
// The same with pids_lock held, for a group and for one process.
int send_group_signal_locked(dword_t pgid, int sig, struct siginfo_ info);
struct tgroup;
void send_process_signal_locked(struct tgroup *group, int sig, struct siginfo_ info);
int send_session_signal(dword_t sid, int sig, struct siginfo_ info);
#ifdef PLATFORM_WINDOWS
int send_tree_signal(uint64_t tree, int sig, struct siginfo_ info);
#endif
int send_all_signal(int sig, struct siginfo_ info);
// check for and deliver pending signals on current
// must be called without pids_lock, current->group->lock, or current->sighand->lock
void receive_signals(void);
// set the signal mask, restore it to what it was before on the next receive_signals call
void sigmask_set_temp(sigset_t_ mask);

struct sighand {
    atomic_uint refcount;
    struct sigaction_ action[NUM_SIGS];
    lock_t lock;
};
struct sighand *sighand_new(void);
struct sighand *sighand_copy(struct sighand *sighand);
void sighand_release(struct sighand *sighand);
// [FIX-261120-04] task->sighand read or cleared from a thread that does not
// hold pids_lock. retain: the slot's sighand with one more reference (release
// it), or NULL. detach: empties the slot and hands back what was in it,
// reference included.
struct task;
struct sighand *task_sighand_retain(struct task *task);
struct sighand *task_sighand_detach(struct task *task);

dword_t sys_rt_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr, dword_t sigset_size);
dword_t sys_sigaction(dword_t signum, addr_t action_addr, addr_t oldaction_addr);
int64_t sys_rt_sigreturn(void);
int64_t sys_sigreturn(void);

#define SIG_BLOCK_ 0
#define SIG_UNBLOCK_ 1
#define SIG_SETMASK_ 2
typedef uint64_t sigset_t_;
dword_t sys_rt_sigprocmask(dword_t how, addr_t set, addr_t oldset, dword_t size);
int_t sys_rt_sigpending(addr_t set_addr, dword_t size);

int sigset_size_valid(dword_t size);
int user_get_sigset(addr_t addr, dword_t size, sigset_t_ *out);
int user_put_sigset(addr_t addr, dword_t size, sigset_t_ set);

static inline sigset_t_ sig_mask(int sig) {
    assert(sig >= 1 && sig < NUM_SIGS);
    return 1ull << (sig - 1);
}

static inline bool sigset_has(sigset_t_ set, int sig) {
    return !!(set & sig_mask(sig));
}
static inline void sigset_add(sigset_t_ *set, int sig) {
    *set |= sig_mask(sig);
}
static inline void sigset_del(sigset_t_ *set, int sig) {
    *set &= ~sig_mask(sig);
}

#if defined(GUEST_64BIT)
struct stack_t_ {
    uint64_t stack;    // ss_sp: 8 bytes on ARM64
    int32_t flags;     // ss_flags: 4 bytes
    uint32_t _pad;     // padding for alignment
    uint64_t size;     // ss_size: 8 bytes on ARM64
};
#ifdef GUEST_X86_64
#define MINSIGSTKSZ_ 2048
#else
#define MINSIGSTKSZ_ 6144
#endif
#else
struct stack_t_ {
    addr_t stack;
    dword_t flags;
    dword_t size;
};
#define MINSIGSTKSZ_ 2048
#endif
#define SS_ONSTACK_ 1
#define SS_DISABLE_ 2
dword_t sys_sigaltstack(addr_t ss, addr_t old_ss);

int_t sys_rt_sigsuspend(addr_t mask_addr, uint_t size);
int_t sys_pause(void);
int_t sys_rt_sigtimedwait(addr_t set_addr, addr_t info_addr, addr_t timeout_addr, uint_t set_size);
int_t sys_signalfd4(int_t f, addr_t mask_addr, uint_t sigset_size, int_t flags);
int_t sys_signalfd(int_t f, addr_t mask_addr, uint_t sigset_size);

// For signalfd: consume a signal in `set` pending for the current thread or for
// `other`. _EAGAIN if there is none and `wait` is false.
int signal_dequeue(sigset_t_ set, bool wait, struct task *other, struct siginfo_ *info);
// Wake whoever waits on a signalfd for `sig`. Takes poll locks, so never call
// it with a sighand locked: poll_wait locks the sighand inside its own lock.
void signalfd_wake(int sig);

dword_t sys_kill(pid_t_ pid, dword_t sig);
dword_t sys_tkill(pid_t_ tid, dword_t sig);
dword_t sys_tgkill(pid_t_ tgid, pid_t_ tid, dword_t sig);

// signal frame structs. There's a good chance this should go in its own header file

// thanks kernel for giving me something to copy/paste
#if defined(GUEST_ARM64)
// ARM64 sigcontext matches Linux kernel (arch/arm64/include/uapi/asm/sigcontext.h)
#define FPSIMD_MAGIC 0x46508001
#define ESR_MAGIC    0x45535201

// FPSIMD context within the sigcontext extension area
struct fpsimd_context_ {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    __uint128_t vregs[32];
};

struct sigcontext_ {
    uint64_t fault_address;  // This was missing!
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    // Extension area for FPSIMD state. [T-ish-sigframe-mcontext-176] Linux
    // declares it __aligned__(16), which makes the whole sigcontext 16-byte
    // aligned: __reserved sits at offset 288 and uc_mcontext at offset 176 of
    // the ucontext. musl's mcontext_t and Go's runtime (defs_linux_arm64.go:
    // `_pad2 [8]byte // sigcontext must be aligned to 16-byte`) both read it
    // there. Commit 6cb58825 dropped the attribute believing Go reads 168;
    // with mcontext at 168 every register a handler reads or writes through
    // the ucontext is off by one slot (Go's nil-pointer panics could not be
    // recovered, and async preemption hung).
    uint8_t __reserved[4096] __attribute__((aligned(16)));
};

struct ucontext_ {
    uint64_t flags;
    uint64_t link;
    struct stack_t_ stack;
    sigset_t_ sigmask;
    uint8_t __padding[128 - sizeof(sigset_t_)];  // Pad to fixed offset
    struct sigcontext_ mcontext;
};
_Static_assert(offsetof(struct sigcontext_, __reserved) == 288, "arm64 sigcontext.__reserved offset");
_Static_assert(offsetof(struct ucontext_, mcontext) == 176, "arm64 ucontext.uc_mcontext offset");

struct sigframe_ {
    addr_t restorer;
    dword_t sig;
    struct sigcontext_ sc;
    dword_t extramask;
    char retcode[8];
};

struct rt_sigframe_ {
    addr_t restorer;
    int_t sig;
    addr_t pinfo;
    addr_t puc;
    union {
        struct siginfo_ info;
        char __pad[128];
    };
    struct ucontext_ uc;
    char retcode[8];
};
#elif defined(GUEST_X86_64)
// arch/x86/include/uapi/asm/sigcontext.h (struct sigcontext_64): the order
// of musl's and glibc's gregs[]
struct sigcontext_ {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t di, si, bp, bx, dx, ax, cx, sp, ip;
    uint64_t flags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2;
    uint64_t fpstate; // the fxsave area below the frame
    uint64_t reserved1[8];
};
static_assert(sizeof(struct sigcontext_) == 256, "x86_64 sigcontext size");

struct ucontext_ {
    uint64_t flags;
    uint64_t link;
    struct stack_t_ stack;
    struct sigcontext_ mcontext;
    sigset_t_ sigmask;
};

// the fxsave image (struct _fpstate_64)
struct fpstate_ {
    uint16_t cwd, swd, twd, fop;
    uint64_t rip, rdp;
    uint32_t mxcsr, mxcsr_mask;
    uint32_t st_space[32]; // 8 registers, 16 bytes each
    uint32_t xmm_space[64]; // 16 registers
    uint32_t reserved2[12];
    uint32_t sw_reserved[12];
};
static_assert(sizeof(struct fpstate_) == 512, "x86_64 fpstate size");

// There is no non-rt frame on x86_64. The handler returns into restorer
// (pretcode), so rt_sigreturn finds the frame at rsp - 8.
struct rt_sigframe_ {
    addr_t restorer;
    struct ucontext_ uc;
    union {
        struct siginfo_ info;
        char __pad[128];
    };
};
#else
struct sigcontext_ {
    word_t gs, __gsh;
    word_t fs, __fsh;
    word_t es, __esh;
    word_t ds, __dsh;
    dword_t di;
    dword_t si;
    dword_t bp;
    dword_t sp;
    dword_t bx;
    dword_t dx;
    dword_t cx;
    dword_t ax;
    dword_t trapno;
    dword_t err;
    dword_t ip;
    word_t cs, __csh;
    dword_t flags;
    dword_t sp_at_signal;
    word_t ss, __ssh;

    dword_t fpstate;
    dword_t oldmask;
    dword_t cr2;
};

struct ucontext_ {
    uint_t flags;
    uint_t link;
    struct stack_t_ stack;
    struct sigcontext_ mcontext;
    sigset_t_ sigmask;
} __attribute__((packed));

struct fpreg_ {
    word_t significand[4];
    word_t exponent;
};

struct fpxreg_ {
    word_t significand[4];
    word_t exponent;
    word_t padding[3];
};

struct xmmreg_ {
    uint32_t element[4];
};

struct fpstate_ {
    /* Regular FPU environment.  */
    dword_t cw;
    dword_t sw;
    dword_t tag;
    dword_t ipoff;
    dword_t cssel;
    dword_t dataoff;
    dword_t datasel;
    struct fpreg_ st[8];
    word_t status;
    word_t magic;

    /* FXSR FPU environment.  */
    dword_t _fxsr_env[6];
    dword_t mxcsr;
    dword_t reserved;
    struct fpxreg_ fxsr_st[8];
    struct xmmreg_ xmm[8];
    dword_t padding[56];
};

struct sigframe_ {
    addr_t restorer;
    dword_t sig;
    struct sigcontext_ sc;
    struct fpstate_ fpstate;
    dword_t extramask;
    char retcode[8];
};

struct rt_sigframe_ {
    addr_t restorer;
    int_t sig;
    addr_t pinfo;
    addr_t puc;
    union {
        struct siginfo_ info;
        char __pad[128];
    };
    struct ucontext_ uc;
    char retcode[8];
};
#endif

// On a 64-bit system with 32-bit emulation, the fpu state is stored in extra
// space at the end of the frame, not in the frame itself. We store the fpu
// state in the frame where it should be, and ptraceomatic will set this. If
// they are set we'll add some padding to the bottom to the frame to make
// everything align.
extern int xsave_extra;
extern int fxsave_extra;

struct task;
// [T-netfs-host-call] see kernel/signal.c
bool task_fatal_signal_pending(struct task *task);

#endif
