// Address spaces run as is on Linux (platform/hostmem.h's px_vm_*, for
// asbestos/guest-x86_64/vm.c), with ISH_HOSTPROC=1: a host process (the
// helper) per address space maps the window's memfd (platform/linux/window.c)
// at the guest's own addresses and runs the guest's code there, a thread for
// each of its threads. A seccomp filter makes every system call not made by
// the helper's own code a SIGSYS; the handler leaves the registers in the
// thread's mailbox (shared memory after the window in the memfd), wakes ish
// and waits for the answer. Faults (SIGSEGV...) and pokes (SIGUSR1) stop a
// thread the same way, so a stopped thread is always in a signal handler:
// loading registers is writing them in the handler's ucontext.
//
// The helper is a process of its own with nothing of ish in it: its code
// (the "hpstub" section below: no libc, no data, position independent) is
// copied into an ELF image in a memfd, linked far above the window, and
// executed from there. No root, no ptrace, no /dev/kvm.
//
// The window's protections are ish's (px_fm_*): each change is written in a
// table the helper shares (a byte a page) and its range queued; helper
// threads apply what is queued before they go back to guest code.
//
// Not done: pages outside the window (px_vm_map_page says no, and vm.c has
// the address space translated from then on); CPUID is the host's; a guest
// that jumps into the helper's code can make system calls of the host.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <elf.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include "platform/hostmem.h"

bool px_vm_verbose;
void (*px_about_to_block)(void);

// ---- what ish and a helper share: PX_HP_CTL_SIZE bytes after the window
#define HP_VCPUS 64
#define HP_RING_OFF 0x1000
#define HP_RING_N 4096              // ranges of pages whose protection changed
#define HP_TAB_OFF 0x10000          // a byte a page: PROT_READ | PROT_WRITE as the window has it
#define HP_TAB_SIZE 0x100000
#define HP_MB_OFF (HP_TAB_OFF + HP_TAB_SIZE)
#define HP_MB_SIZE 0x1000
#if HP_MB_OFF + HP_VCPUS * HP_MB_SIZE != PX_HP_CTL_SIZE
#error PX_HP_CTL_SIZE
#endif
#define HP_WIN_LEN 0x100000000ull

// the helper's own addresses
#define HP_BASE 0x600000000000ull   // its image; the code a page in
#define HP_CTL (HP_BASE + 0x10000000ull)
#define HP_STACKS (HP_BASE + 0x20000000ull)
#define HP_STACK_SIZE 0x20000ull    // a thread's: signal stack below, its own above

struct hp_ctl {
    volatile uint32_t ready;        // the helper: 1 running, else what failed
    volatile uint32_t hlock;        // helper threads applying the ring
    volatile uint32_t ilock;        // ish threads writing it
    volatile uint32_t resync;       // the ring overflowed, or a new helper: the whole table
    volatile uint32_t head, tail;   // the ring: ish adds at head, the helper takes from tail
    uint64_t min_addr;              // the window from here (vm.mmap_min_addr)
    uint64_t handler, restorer;     // in the helper
    uint64_t stub_lo, stub_hi;
    uint32_t nfilter;
    struct sock_filter filter[8];
    uint8_t gmap[16];               // px_vm_regs' gpr -> ucontext's gregs
    uint64_t tab_used[4];           // table pages that ever had a nonzero byte
    char name[16];
};
// a range in the ring: page | n << 32, read and written whole
enum { HP_RUNNING, HP_STOPPED };
enum { HP_NONE, HP_ANSWER, HP_GO };
struct hp_mb {
    struct px_vm_mailbox mb;        // gpr at a syscall, the answer, fx: fxsave when stopped
    volatile uint32_t st;           // HP_RUNNING: in guest code; HP_STOPPED: waits for cmd
    volatile uint32_t cmd;
    uint32_t kind, vector, error, is_write;
    uint64_t addr;
    struct px_vm_regs r;            // when stopped; to load, with regs_set
    uint64_t cur_fs, cur_gs;        // the thread's bases
    uint32_t regs_set, fx_set, fresh;
    uint32_t tid;
    uint32_t made;
};

// ======================================================================
// The helper's code. Everything it runs is in this section: no calls out of
// it, no data but its stack and the shared memory, no addresses taken
// (the compiler isn't asked to optimize it, so that it makes no jump tables
// or constants elsewhere, nor calls memcpy).
#ifdef __clang__
#define HP_STUB __attribute__((section("hpstub"), noinline, used, optnone, no_stack_protector, visibility("hidden")))
#else
#define HP_STUB __attribute__((section("hpstub"), noinline, used, optimize("O0"), no_stack_protector, visibility("hidden")))
#endif
extern char __start_hpstub[], __stop_hpstub[];
extern char px_hp_entry[], px_hp_restorer[];
long px_hp_syscall(long nr, long a, long b, long c, long d, long e, long f) __attribute__((visibility("hidden")));
long px_hp_clone(long flags, void *stack, long arg) __attribute__((visibility("hidden")));
void px_hp_copy(void *to, const void *from, size_t n) __attribute__((visibility("hidden")));
__asm__(
    ".pushsection hpstub,\"ax\",@progbits\n"
    ".globl px_hp_entry\n.hidden px_hp_entry\n"
    "px_hp_entry:\n"
    "    mov %rsp, %rdi\n"
    "    and $-16, %rsp\n"
    "    call px_hp_main\n"
    "    ud2\n"
    ".globl px_hp_restorer\n.hidden px_hp_restorer\n"
    "px_hp_restorer:\n"
    "    mov $15, %eax\n"           // rt_sigreturn
    "    syscall\n"
    "    ud2\n"
    ".globl px_hp_syscall\n.hidden px_hp_syscall\n"
    "px_hp_syscall:\n"
    "    mov %rdi, %rax\n"
    "    mov %rsi, %rdi\n"
    "    mov %rdx, %rsi\n"
    "    mov %rcx, %rdx\n"
    "    mov %r8, %r10\n"
    "    mov %r9, %r8\n"
    "    mov 8(%rsp), %r9\n"
    "    syscall\n"
    "    ret\n"
    // clone(flags, stack): the new thread calls px_hp_thread(arg) on stack
    ".globl px_hp_clone\n.hidden px_hp_clone\n"
    "px_hp_clone:\n"
    "    mov %rdx, %r9\n"
    "    mov $56, %eax\n"
    "    xor %edx, %edx\n"
    "    xor %r10d, %r10d\n"
    "    xor %r8d, %r8d\n"
    "    syscall\n"
    "    test %rax, %rax\n"
    "    jnz 1f\n"
    "    mov %r9, %rdi\n"
    "    call px_hp_thread\n"
    "    ud2\n"
    "1:  ret\n"
    ".globl px_hp_copy\n.hidden px_hp_copy\n"
    "px_hp_copy:\n"
    "    mov %rdx, %rcx\n"
    "    rep movsb\n"
    "    ret\n"
    ".popsection\n");

// the kernel's ucontext
struct hp_uc {
    uint64_t flags, link;
    uint64_t ss_sp;
    int32_t ss_flags, pad;
    uint64_t ss_size;
    uint64_t g[23];
    uint8_t *fpstate;
    uint64_t reserved[8];
    uint64_t sigmask;
};
enum { G_R8, G_R9, G_R10, G_R11, G_R12, G_R13, G_R14, G_R15, G_RDI, G_RSI, G_RBP, G_RBX, G_RDX, G_RAX, G_RCX,
       G_RSP, G_RIP, G_EFL, G_CSGSFS, G_ERR, G_TRAPNO, G_OLDMASK, G_CR2 };
struct hp_ksigaction {
    uint64_t handler, flags, restorer, mask;
};
#define HP_FLAGS 0xcd5ull   // CF PF AF ZF SF DF OF

#define hp_sys(nr, a, b, c, d, e, f) px_hp_syscall(nr, (long) (a), (long) (b), (long) (c), (long) (d), (long) (e), (long) (f))

HP_STUB void px_hp_futex_wait(volatile uint32_t *word, uint32_t was) {
    hp_sys(SYS_futex, word, FUTEX_WAIT, was, 0, 0, 0);
}
HP_STUB void px_hp_futex_wake(volatile uint32_t *word) {
    hp_sys(SYS_futex, word, FUTEX_WAKE, INT_MAX, 0, 0, 0);
}

// the table's protections for [page, page + n), in the helper's mapping:
// what is readable is executable too (ish keeps no such bit for the window)
HP_STUB void px_hp_apply(struct hp_ctl *c, uint64_t page, uint64_t n, int skip_none) {
    const uint8_t *tab = (const uint8_t *) c + HP_TAB_OFF;
    uint64_t end = page + n, low = c->min_addr >> 12;
    if (end > HP_WIN_LEN >> 12)
        end = HP_WIN_LEN >> 12;
    if (page < low)
        page = low;
    while (page < end) {
        uint8_t p = tab[page];
        uint64_t next = page + 1;
        while (next < end && tab[next] == p)
            next++;
        if (p != 0 || !skip_none)
            hp_sys(SYS_mprotect, page << 12, (next - page) << 12, p != 0 ? (p & 3) | PROT_EXEC : 0, 0, 0, 0);
        page = next;
    }
}

// before going back to guest code: what ish changed since
HP_STUB void px_hp_drain(struct hp_ctl *c) {
    if (__atomic_load_n(&c->head, __ATOMIC_SEQ_CST) == c->tail && !__atomic_load_n(&c->resync, __ATOMIC_SEQ_CST))
        return;
    while (__atomic_exchange_n(&c->hlock, 1, __ATOMIC_SEQ_CST) != 0)
        hp_sys(SYS_sched_yield, 0, 0, 0, 0, 0, 0);
    uint32_t head = __atomic_load_n(&c->head, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&c->resync, 0, __ATOMIC_SEQ_CST)) {
        // everything: nothing, then the table's pages that were ever used
        hp_sys(SYS_mprotect, c->min_addr, HP_WIN_LEN - c->min_addr, PROT_NONE, 0, 0, 0);
        for (uint64_t t = 0; t < HP_TAB_SIZE >> 12; t++)
            if ((c->tab_used[t / 64] >> (t % 64)) & 1)
                px_hp_apply(c, t << 12, 1 << 12, 1);
    } else {
        // taken before the table is read: ish doesn't queue a range again
        // that is the last one queued and not taken yet (px_hp_changed)
        const uint64_t *ring = (const uint64_t *) ((const char *) c + HP_RING_OFF);
        uint32_t tail = c->tail;
        __atomic_store_n(&c->tail, head, __ATOMIC_SEQ_CST);
        for (uint32_t i = tail; i != head; i++) {
            // (one load: ish may be widening the entry, see px_hp_changed)
            uint64_t r = __atomic_load_n(&ring[i % HP_RING_N], __ATOMIC_SEQ_CST);
            px_hp_apply(c, (uint32_t) r, (uint32_t) (r >> 32), 0);
        }
    }
    __atomic_store_n(&c->tail, head, __ATOMIC_SEQ_CST);
    __atomic_store_n(&c->hlock, 0, __ATOMIC_SEQ_CST);
}

// Every signal of a thread that runs guest code: it stops here, on its signal
// stack, until ish says how to go on.
HP_STUB void px_hp_handler(int sig, void *info, struct hp_uc *uc) {
    (void) info;
    volatile int here = 0;
    struct hp_ctl *c = (struct hp_ctl *) HP_CTL;
    uint64_t idx = ((uint64_t) &here - HP_STACKS) / HP_STACK_SIZE;
    struct hp_mb *mb = (struct hp_mb *) (HP_CTL + HP_MB_OFF + idx * HP_MB_SIZE);
    uint64_t *g = uc->g;

    for (int i = 0; i < 16; i++)
        mb->r.gpr[i] = g[c->gmap[i]];
    mb->r.rip = g[G_RIP];
    mb->r.rflags = g[G_EFL];
    mb->r.fs_base = mb->cur_fs;
    mb->r.gs_base = mb->cur_gs;
    px_hp_copy(mb->mb.fx, uc->fpstate, 512);
    mb->vector = 0;
    mb->error = (uint32_t) g[G_ERR];
    mb->addr = g[G_CR2];
    mb->is_write = 0;
    if (sig == SIGSYS) {
        // as the CPU leaves it: rcx the rip after it, r11 rflags
        mb->kind = PX_VM_SYSCALL;
        for (int i = 0; i < 16; i++)
            mb->mb.gpr[i] = mb->r.gpr[i];
        mb->mb.gpr[1] = g[G_RIP];
        mb->mb.gpr[11] = g[G_EFL];
    } else if (sig == SIGUSR1) {
        mb->kind = PX_VM_CANCELED;
    } else if ((sig == SIGSEGV || sig == SIGBUS) && g[G_TRAPNO] == 14 && g[G_CR2] < HP_WIN_LEN) {
        mb->kind = PX_VM_MEMORY;
        mb->is_write = (g[G_ERR] & 2) != 0;
    } else {
        mb->kind = PX_VM_EXCEPTION;
        mb->vector = sig == SIGILL ? 6 : sig == SIGBUS && g[G_TRAPNO] != 14 ? 13 : (uint32_t) g[G_TRAPNO];
    }

    __atomic_store_n(&mb->st, HP_STOPPED, __ATOMIC_SEQ_CST);
    px_hp_futex_wake(&mb->st);
    uint32_t cmd;
    while ((cmd = __atomic_exchange_n(&mb->cmd, HP_NONE, __ATOMIC_SEQ_CST)) == HP_NONE)
        px_hp_futex_wait(&mb->cmd, HP_NONE);

    if (cmd == HP_ANSWER) {
        g[G_RAX] = mb->mb.gpr[0];
    } else {
        if (mb->regs_set) {
            mb->regs_set = 0;
            for (int i = 0; i < 16; i++)
                g[c->gmap[i]] = mb->r.gpr[i];
            g[G_RIP] = mb->r.rip;
            g[G_EFL] = (g[G_EFL] & ~HP_FLAGS & ~0x100ull) | (mb->r.rflags & HP_FLAGS);
            if (mb->r.fs_base != mb->cur_fs) {
                hp_sys(SYS_arch_prctl, 0x1002 /* ARCH_SET_FS */, mb->r.fs_base, 0, 0, 0, 0);
                mb->cur_fs = mb->r.fs_base;
            }
            if (mb->r.gs_base != mb->cur_gs) {
                hp_sys(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, mb->r.gs_base, 0, 0, 0, 0);
                mb->cur_gs = mb->r.gs_base;
            }
        }
        bool xsave = (uc->flags & 1) != 0;   // UC_FP_XSTATE: an xsave header follows the fxsave area
        uint64_t *xstate_bv = (uint64_t *) (uc->fpstate + 512);
        if (mb->fresh) {
            // another thread's from now on: nothing of the last one's x87
            // and AVX state
            mb->fresh = 0;
            if (!mb->fx_set)
                px_hp_copy(mb->mb.fx, uc->fpstate, 512);
            mb->fx_set = 1;
            for (int i = 0; i < 24; i++)
                mb->mb.fx[i] = 0;
            mb->mb.fx[0] = 0x7f;
            mb->mb.fx[1] = 0x03;
            for (int i = 32; i < 160; i++)
                mb->mb.fx[i] = 0;
            if (xsave)
                *xstate_bv &= 3;
        }
        if (mb->fx_set) {
            // (the frame's last bytes are the kernel's: what follows it)
            mb->fx_set = 0;
            px_hp_copy(uc->fpstate, mb->mb.fx, 416);
            if (xsave)
                *xstate_bv |= 3;   // x87 and SSE are in the frame, even if they were as at reset
        }
    }
    px_hp_drain(c);
}

HP_STUB void px_hp_thread(long idx) {
    struct hp_mb *mb = (struct hp_mb *) (HP_CTL + HP_MB_OFF + (uint64_t) idx * HP_MB_SIZE);
    struct {
        uint64_t sp;
        int32_t flags, pad;
        uint64_t size;
    } ss;
    ss.sp = HP_STACKS + (uint64_t) idx * HP_STACK_SIZE;
    ss.flags = 0;
    ss.pad = 0;
    ss.size = HP_STACK_SIZE / 2;
    hp_sys(SYS_sigaltstack, &ss, 0, 0, 0, 0, 0);
    mb->cur_fs = mb->cur_gs = 0;
    mb->tid = (uint32_t) hp_sys(SYS_gettid, 0, 0, 0, 0, 0, 0);
    // stopped from now on: guest code is all it runs
    hp_sys(SYS_tgkill, hp_sys(SYS_getpid, 0, 0, 0, 0, 0, 0), mb->tid, SIGUSR1, 0, 0, 0);
    for (;;)
        hp_sys(SYS_exit, 1, 0, 0, 0, 0, 0);
}

HP_STUB void px_hp_fail(struct hp_ctl *c, uint32_t what) {
    if (c != NULL) {
        __atomic_store_n(&c->ready, what, __ATOMIC_SEQ_CST);
        px_hp_futex_wake(&c->ready);
    }
    for (;;)
        hp_sys(SYS_exit_group, what, 0, 0, 0, 0, 0);
}

HP_STUB long px_hp_number(const char *s) {
    long n = 0;
    while (*s >= '0' && *s <= '9')
        n = n * 10 + (*s++ - '0');
    return n;
}

// The helper: argv[1] the window's memfd, argv[2] the pipe ish's requests
// for threads come through (and its end: ish is gone).
HP_STUB void px_hp_main(long *sp) {
    char **argv = (char **) (sp + 1);
    if (sp[0] < 3)
        px_hp_fail(NULL, 2);
    long winfd = px_hp_number(argv[1]), cmdfd = px_hp_number(argv[2]);
    struct hp_ctl *c = (struct hp_ctl *) HP_CTL;
    if (hp_sys(SYS_mmap, c, PX_HP_CTL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, winfd,
               HP_WIN_LEN) != (long) HP_CTL)
        px_hp_fail(NULL, 3);
    if (hp_sys(SYS_mmap, c->min_addr, HP_WIN_LEN - c->min_addr, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE,
               winfd, c->min_addr) != (long) c->min_addr)
        px_hp_fail(c, 4);
    // ish's files, all but the pipe: a guest's pipe would never end with its
    // other end still open here
    if (hp_sys(SYS_close_range, 0, cmdfd - 1, 0, 0, 0, 0) != 0 && cmdfd > 0)
        for (long fd = 0; fd < cmdfd; fd++)
            hp_sys(SYS_close, fd, 0, 0, 0, 0, 0);
    if (hp_sys(SYS_close_range, cmdfd + 1, ~0u, 0, 0, 0, 0) != 0)
        for (long fd = cmdfd + 1; fd < 65536; fd++)
            hp_sys(SYS_close, fd, 0, 0, 0, 0, 0);
    hp_sys(SYS_prctl, 15 /* PR_SET_NAME */, c->name, 0, 0, 0, 0);
    uint64_t none = 0;
    hp_sys(SYS_rt_sigprocmask, SIG_SETMASK, &none, 0, 8, 0, 0);
    struct hp_ksigaction sa;
    sa.handler = c->handler;
    sa.flags = 4 /* SA_SIGINFO */ | 0x08000000 /* SA_ONSTACK */ | 0x04000000 /* SA_RESTORER */;
    sa.restorer = c->restorer;
    sa.mask = ~0ull;
    if (hp_sys(SYS_rt_sigaction, SIGSYS, &sa, 0, 8, 0, 0) != 0)
        px_hp_fail(c, 5);
    hp_sys(SYS_rt_sigaction, SIGSEGV, &sa, 0, 8, 0, 0);
    hp_sys(SYS_rt_sigaction, SIGBUS, &sa, 0, 8, 0, 0);
    hp_sys(SYS_rt_sigaction, SIGILL, &sa, 0, 8, 0, 0);
    hp_sys(SYS_rt_sigaction, SIGFPE, &sa, 0, 8, 0, 0);
    hp_sys(SYS_rt_sigaction, SIGTRAP, &sa, 0, 8, 0, 0);
    hp_sys(SYS_rt_sigaction, SIGUSR1, &sa, 0, 8, 0, 0);
    // every system call but this code's own comes back as SIGSYS
    struct {
        uint16_t len;
        const struct sock_filter *filter;
    } prog;
    prog.len = (uint16_t) c->nfilter;
    prog.filter = c->filter;
    hp_sys(SYS_prctl, 38 /* PR_SET_NO_NEW_PRIVS */, 1, 0, 0, 0, 0);
    if (hp_sys(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog, 0, 0, 0) != 0)
        px_hp_fail(c, 6);
    __atomic_store_n(&c->ready, 1, __ATOMIC_SEQ_CST);
    px_hp_futex_wake(&c->ready);

    for (;;) {
        uint8_t idx;
        long n = hp_sys(SYS_read, cmdfd, &idx, 1, 0, 0, 0);
        if (n == -EINTR)
            continue;
        if (n <= 0 || idx >= HP_VCPUS)
            for (;;)
                hp_sys(SYS_exit_group, 0, 0, 0, 0, 0, 0);
        uint64_t stack = HP_STACKS + idx * HP_STACK_SIZE;
        if (hp_sys(SYS_mmap, stack, HP_STACK_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != (long) stack)
            px_hp_fail(c, 7);
        px_hp_clone(0x100 /* CLONE_VM */ | 0x200 /* CLONE_FS */ | 0x400 /* CLONE_FILES */ |
                    0x800 /* CLONE_SIGHAND */ | 0x10000 /* CLONE_THREAD */ | 0x40000 /* CLONE_SYSVSEM */,
                    (void *) (stack + HP_STACK_SIZE - 64), idx);
    }
}

// ======================================================================
// ish's side
struct px_vm {
    void *window;
    struct hp_ctl *ctl;             // of window, NULL: no helper
    pid_t pid;
    int cmdfd;
    bool used[HP_VCPUS];
    pthread_mutex_t lock;           // used, making threads
    struct px_vm *next;
};
static struct px_vm *hp_vms;
static pthread_mutex_t hp_lock = PTHREAD_MUTEX_INITIALIZER;   // hp_vms, a vm's window and helper
static _Atomic uint64_t hp_spawned, hp_spawn_ns, hp_cancels;

static long hp_futex(volatile uint32_t *word, int op, uint32_t val, const struct timespec *timeout) {
    return syscall(SYS_futex, word, op, val, timeout, NULL, 0);
}

static uint64_t hp_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t) t.tv_sec * 1000000000ull + (uint64_t) t.tv_nsec;
}

bool px_vm_supported(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ISH_HOSTPROC");
        on = e != NULL && e[0] == '1';
    }
    return on;
}
bool px_vm_present(void) {
    return px_vm_supported();
}
void px_vm_prepare(bool check) {
    (void) check;
}
// (the guest sees the host's CPUID: it can't be changed without CPUID
// faulting, which few hosts have)
void px_vm_cpuid(uint32_t leaf, uint32_t eax, uint32_t ebx, uint32_t ecx, uint32_t edx) {
    (void) leaf; (void) eax; (void) ebx; (void) ecx; (void) edx;
}

// ---- the window's protections, for the helper (window.c, with each change)
void px_hp_changed(void *ctl, size_t page, size_t n, int prot) {
    struct hp_ctl *c = ctl;
    if (prot < 0) {
        // the window is empty again (kept for another address space)
        while (__atomic_exchange_n(&c->ilock, 1, __ATOMIC_ACQUIRE) != 0)
            sched_yield();
        for (size_t t = 0; t < HP_TAB_SIZE >> 12; t++)
            if ((c->tab_used[t / 64] >> (t % 64)) & 1)
                memset((uint8_t *) c + HP_TAB_OFF + (t << 12), 0, 1 << 12);
        memset(c->tab_used, 0, sizeof(c->tab_used));
        __atomic_store_n(&c->resync, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&c->ilock, 0, __ATOMIC_RELEASE);
        return;
    }
    if (n == 0 || page + n > HP_WIN_LEN >> 12)
        return;
    while (__atomic_exchange_n(&c->ilock, 1, __ATOMIC_ACQUIRE) != 0)
        sched_yield();
    memset((uint8_t *) c + HP_TAB_OFF + page, prot & 3, n);
    if (prot & 3)
        for (size_t t = page >> 12; t <= (page + n - 1) >> 12; t++)
            c->tab_used[t / 64] |= 1ull << (t % 64);
    uint64_t *ring = (uint64_t *) ((char *) c + HP_RING_OFF);
    uint32_t head = c->head, tail = __atomic_load_n(&c->tail, __ATOMIC_SEQ_CST);
    if (!c->resync) {
        if (head - tail >= HP_RING_N) {
            __atomic_store_n(&c->resync, 1, __ATOMIC_SEQ_CST);
            goto out;
        }
        if (head != tail) {
            // The last range queued, if the helper hasn't taken it yet and
            // this one touches it, is widened to both: the helper reads the
            // table for what it applies, so one range does for a mapping's
            // pages committed, filled and protected in turn. The helper takes
            // (tail) then loads the entry, this stores it then loads tail:
            // one of the two sees the other, and if the helper may have the
            // old entry, this one is queued as well.
            uint64_t last = ring[(head - 1) % HP_RING_N];
            uint64_t lo = (uint32_t) last, hi = lo + (uint32_t) (last >> 32);
            if (page <= hi && page + n >= lo) {
                uint64_t nlo = page < lo ? page : lo, nhi = page + n > hi ? page + n : hi;
                if (nlo != lo || nhi != hi)
                    __atomic_store_n(&ring[(head - 1) % HP_RING_N], nlo | ((nhi - nlo) << 32), __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&c->tail, __ATOMIC_SEQ_CST) == tail)
                    goto out;
            }
        }
        __atomic_store_n(&ring[head % HP_RING_N], (uint64_t) page | ((uint64_t) n << 32), __ATOMIC_SEQ_CST);
        __atomic_store_n(&c->head, head + 1, __ATOMIC_SEQ_CST);
    }
out:
    __atomic_store_n(&c->ilock, 0, __ATOMIC_RELEASE);
}

// ---- the helper's image: an ELF file with the stub's code, in a memfd
static int hp_image(void) {
    static int fd = -2;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (fd == -2) {
        size_t stub = (size_t) (__stop_hpstub - __start_hpstub);
        struct {
            Elf64_Ehdr eh;
            Elf64_Phdr ph[2];
        } h = {0};
        memcpy(h.eh.e_ident, ELFMAG, SELFMAG);
        h.eh.e_ident[EI_CLASS] = ELFCLASS64;
        h.eh.e_ident[EI_DATA] = ELFDATA2LSB;
        h.eh.e_ident[EI_VERSION] = EV_CURRENT;
        h.eh.e_type = ET_EXEC;
        h.eh.e_machine = EM_X86_64;
        h.eh.e_version = EV_CURRENT;
        h.eh.e_entry = HP_BASE + 0x1000 + (uint64_t) (px_hp_entry - __start_hpstub);
        h.eh.e_phoff = sizeof(Elf64_Ehdr);
        h.eh.e_ehsize = sizeof(Elf64_Ehdr);
        h.eh.e_phentsize = sizeof(Elf64_Phdr);
        h.eh.e_phnum = 2;
        h.ph[0].p_type = PT_LOAD;
        h.ph[0].p_flags = PF_R | PF_X;
        h.ph[0].p_vaddr = h.ph[0].p_paddr = HP_BASE;
        h.ph[0].p_filesz = h.ph[0].p_memsz = 0x1000 + stub;
        h.ph[0].p_align = 0x1000;
        h.ph[1].p_type = PT_GNU_STACK;
        h.ph[1].p_flags = PF_R | PF_W;
        h.ph[1].p_align = 16;
        fd = (int) syscall(SYS_memfd_create, "ish-hostproc", 1u /* MFD_CLOEXEC */ | 0x10u /* MFD_EXEC */);
        if (fd < 0)
            fd = (int) syscall(SYS_memfd_create, "ish-hostproc", 1u);
        if (fd >= 0 && (pwrite(fd, &h, sizeof(h), 0) != (ssize_t) sizeof(h) ||
                        pwrite(fd, __start_hpstub, stub, 0x1000) != (ssize_t) stub)) {
            close(fd);
            fd = -1;
        }
        if (fd < 0)
            fprintf(stderr, "ish: hostproc: no image for the helper: %s\n", strerror(errno));
    }
    pthread_mutex_unlock(&lock);
    return fd;
}

static uint64_t hp_min_addr(void) {
    static uint64_t min;
    if (min == 0) {
        unsigned long long v = 65536;
        FILE *f = fopen("/proc/sys/vm/mmap_min_addr", "r");
        if (f != NULL) {
            if (fscanf(f, "%llu", &v) != 1)
                v = 65536;
            fclose(f);
        }
        min = (v + 0xfff) & ~0xfffull;
        if (min < 0x1000)
            min = 0x1000;
    }
    return min;
}

static bool hp_dead(struct px_vm *vm) {
    int status;
    return vm->pid <= 0 || waitpid(vm->pid, &status, WNOHANG | __WALL) == vm->pid;
}

static void hp_kill(struct px_vm *vm) {
    if (vm->pid > 0) {
        int status;
        kill(vm->pid, SIGKILL);
        while (waitpid(vm->pid, &status, __WALL) < 0 && errno == EINTR)
            ;
        close(vm->cmdfd);
    }
    vm->pid = 0;
    vm->ctl = NULL;
    vm->window = NULL;
    memset(vm->used, 0, sizeof(vm->used));
}

// a helper for the window; false: none (its threads are translated)
static bool hp_spawn(struct px_vm *vm, void *window) {
    int winfd;
    struct hp_ctl *c = px_fm_ctl(window, &winfd);
    int image = hp_image();
    int p[2];
    if (c == NULL || image < 0 || pipe2(p, O_CLOEXEC) < 0)
        return false;
    uint64_t t0 = hp_now();
    size_t stub = (size_t) (__stop_hpstub - __start_hpstub);
    c->ready = 0;
    c->hlock = 0;
    c->min_addr = hp_min_addr();
    c->handler = HP_BASE + 0x1000 + (uint64_t) ((char *) px_hp_handler - __start_hpstub);
    c->restorer = HP_BASE + 0x1000 + (uint64_t) (px_hp_restorer - __start_hpstub);
    c->stub_lo = HP_BASE + 0x1000;
    c->stub_hi = c->stub_lo + stub;
    // allowed with the instruction pointer in the stub, a SIGSYS anywhere else
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t) (c->stub_lo >> 32), 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t) c->stub_lo, 0, 2),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t) c->stub_hi, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
    };
    memcpy(c->filter, filter, sizeof(filter));
    c->nfilter = sizeof(filter) / sizeof(filter[0]);
    static const uint8_t gmap[16] = {G_RAX, G_RCX, G_RDX, G_RBX, G_RSP, G_RBP, G_RSI, G_RDI,
                                     G_R8, G_R9, G_R10, G_R11, G_R12, G_R13, G_R14, G_R15};
    memcpy(c->gmap, gmap, sizeof(gmap));
    strcpy(c->name, "ish-hostproc");
    for (int i = 0; i < HP_VCPUS; i++) {
        struct hp_mb *mb = (struct hp_mb *) ((char *) c + HP_MB_OFF + i * HP_MB_SIZE);
        if (mb->made)
            memset(mb, 0, sizeof(*mb));
    }
    __atomic_store_n(&c->resync, 1, __ATOMIC_SEQ_CST);   // the table as it is now

    char a1[16], a2[16];
    snprintf(a1, sizeof(a1), "%d", winfd);
    snprintf(a2, sizeof(a2), "%d", p[0]);
    char *argv[] = {"ish-hostproc", a1, a2, NULL}, *envp[] = {NULL};
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pid_t pid = vfork();
    if (pid == 0) {
        // (its own table of files: the two it needs stay open in it)
        syscall(SYS_fcntl, winfd, F_SETFD, 0);
        syscall(SYS_fcntl, p[0], F_SETFD, 0);
        syscall(SYS_execveat, image, "", argv, envp, 0x1000 /* AT_EMPTY_PATH */);
        _exit(127);
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    close(p[0]);
    if (pid < 0) {
        close(p[1]);
        return false;
    }
    vm->pid = pid;
    vm->cmdfd = p[1];
    while (__atomic_load_n(&c->ready, __ATOMIC_SEQ_CST) == 0) {
        struct timespec ts = {0, 100000000};
        if (hp_futex(&c->ready, FUTEX_WAIT, 0, &ts) < 0 && errno == ETIMEDOUT && hp_dead(vm)) {
            vm->pid = 0;
            break;
        }
    }
    if (vm->pid == 0 || c->ready != 1) {
        fprintf(stderr, "ish: hostproc: the helper didn't start (%u): translating\n", c->ready);
        hp_kill(vm);
        return false;
    }
    vm->ctl = c;
    vm->window = window;
    hp_spawned++;
    hp_spawn_ns += hp_now() - t0;
    if (px_vm_verbose)
        fprintf(stderr, "[hostproc] helper %d for the window at %p\n", (int) pid, window);
    return true;
}

struct px_vm *px_vm_new(void) {
    if (!px_vm_supported())
        return NULL;
    struct px_vm *vm = calloc(1, sizeof(*vm));
    if (vm == NULL)
        return NULL;
    pthread_mutex_init(&vm->lock, NULL);
    pthread_mutex_lock(&hp_lock);
    if (hp_vms == NULL && getenv("ISH_XJIT_STATS") != NULL) {
        extern void vm_dump_stats(void);   // asbestos/guest-x86_64/vm.c
        atexit(vm_dump_stats);
    }
    vm->next = hp_vms;
    hp_vms = vm;
    pthread_mutex_unlock(&hp_lock);
    return vm;
}

void px_vm_attach(struct px_vm *vm, void *window) {
    pthread_mutex_lock(&hp_lock);
    if (vm->window != window || vm->ctl == NULL) {
        hp_kill(vm);
        hp_spawn(vm, window);
    }
    pthread_mutex_unlock(&hp_lock);
}

// Its address space is gone: so are its threads (stopped, each where it was;
// the next address space's start them again with registers of their own).
void px_vm_detach(struct px_vm *vm) {
    pthread_mutex_lock(&vm->lock);
    memset(vm->used, 0, sizeof(vm->used));
    pthread_mutex_unlock(&vm->lock);
}

void *px_vm_window(struct px_vm *vm) {
    return vm->window;
}

// the window goes away (window.c): its helper too
void px_vm_forget(void *window) {
    pthread_mutex_lock(&hp_lock);
    for (struct px_vm *vm = hp_vms; vm != NULL; vm = vm->next)
        if (vm->window == window)
            hp_kill(vm);
    pthread_mutex_unlock(&hp_lock);
}

static struct hp_mb *hp_mb(struct px_vm *vm, int vp) {
    return (struct hp_mb *) ((char *) vm->ctl + HP_MB_OFF + (size_t) vp * HP_MB_SIZE);
}

int px_vm_vcpu(struct px_vm *vm) {
    if (vm->ctl == NULL)
        return -1;
    pthread_mutex_lock(&vm->lock);
    int vp = -1;
    for (int i = 0; i < HP_VCPUS && vp < 0; i++)
        if (!vm->used[i])
            vp = i;
    if (vp >= 0) {
        struct hp_mb *mb = hp_mb(vm, vp);
        if (!mb->made) {
            uint8_t idx = (uint8_t) vp;
            mb->made = 1;
            if (write(vm->cmdfd, &idx, 1) != 1)
                vp = -1;
        }
        while (vp >= 0 && __atomic_load_n(&mb->st, __ATOMIC_SEQ_CST) != HP_STOPPED) {
            struct timespec ts = {0, 100000000};
            if (hp_futex(&mb->st, FUTEX_WAIT, HP_RUNNING, &ts) < 0 && errno == ETIMEDOUT && hp_dead(vm))
                vp = -1;
        }
        if (vp >= 0) {
            vm->used[vp] = true;
            mb->fresh = 1;
            mb->regs_set = mb->fx_set = 0;
        }
    }
    pthread_mutex_unlock(&vm->lock);
    return vp;
}

void px_vm_vcpu_release(struct px_vm *vm, int vp) {
    pthread_mutex_lock(&vm->lock);
    vm->used[vp] = false;
    pthread_mutex_unlock(&vm->lock);
}

struct px_vm_mailbox *px_vm_mailbox(struct px_vm *vm, int vp) {
    return &hp_mb(vm, vp)->mb;
}

int px_vm_wait(struct px_vm *vm, int vp, struct px_vm_exit *x, volatile bool *poked) {
    (void) poked;
    struct hp_mb *mb = hp_mb(vm, vp);
    while (__atomic_load_n(&mb->st, __ATOMIC_SEQ_CST) == HP_RUNNING) {
        struct timespec ts = {1, 0};
        if (hp_futex(&mb->st, FUTEX_WAIT, HP_RUNNING, &ts) < 0 && errno == ETIMEDOUT && hp_dead(vm)) {
            fprintf(stderr, "ish: hostproc: the helper %d died\n", (int) vm->pid);
            return -1;
        }
    }
    x->kind = (int) mb->kind;
    x->reason = 0;
    x->vector = mb->vector;
    x->error = mb->error;
    x->addr = mb->addr;
    x->is_write = mb->is_write != 0;
    return 0;
}

static void hp_resume(struct hp_mb *mb, uint32_t cmd) {
    __atomic_store_n(&mb->st, HP_RUNNING, __ATOMIC_SEQ_CST);
    __atomic_store_n(&mb->cmd, cmd, __ATOMIC_SEQ_CST);
    hp_futex(&mb->cmd, FUTEX_WAKE, 1, NULL);
}

void px_vm_answer(struct px_vm *vm, int vp, uint64_t rax) {
    struct hp_mb *mb = hp_mb(vm, vp);
    mb->mb.gpr[0] = rax;
    hp_resume(mb, HP_ANSWER);
}

// (it is stopped already: the mailbox's fxsave gets loaded when it goes on)
void px_vm_answer_full(struct px_vm *vm, int vp) {
    hp_mb(vm, vp)->fx_set = 1;
}

bool px_vm_get(struct px_vm *vm, int vp, struct px_vm_regs *r) {
    *r = hp_mb(vm, vp)->r;
    return true;
}

bool px_vm_set(struct px_vm *vm, int vp, const struct px_vm_regs *r) {
    struct hp_mb *mb = hp_mb(vm, vp);
    mb->r = *r;
    mb->regs_set = 1;
    return true;
}

bool px_vm_get_sse(struct px_vm *vm, int vp, void *xmm16, uint32_t *mxcsr) {
    struct hp_mb *mb = hp_mb(vm, vp);
    memcpy(xmm16, mb->mb.fx + 160, 256);
    memcpy(mxcsr, mb->mb.fx + 24, 4);
    return true;
}

bool px_vm_set_sse(struct px_vm *vm, int vp, const void *xmm16, uint32_t mxcsr) {
    struct hp_mb *mb = hp_mb(vm, vp);
    memcpy(mb->mb.fx + 160, xmm16, 256);
    memcpy(mb->mb.fx + 24, &mxcsr, 4);
    mb->fx_set = 1;
    return true;
}

void px_vm_go(struct px_vm *vm, int vp) {
    hp_resume(hp_mb(vm, vp), HP_GO);
}

// A thread in guest code stops (PX_VM_CANCELED). One that is stopped isn't
// signaled: whoever runs it again looks at the poke first (vm.c), and the
// barrier makes one of the two see the other.
void px_vm_cancel(struct px_vm *vm, int vp) {
    struct hp_mb *mb = hp_mb(vm, vp);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&mb->st, __ATOMIC_SEQ_CST) != HP_RUNNING || mb->tid == 0)
        return;
    hp_cancels++;
    syscall(SYS_tgkill, vm->pid, (pid_t) mb->tid, SIGUSR1);
}

uint64_t px_vm_stub_stops(void) { return 0; }
bool px_vm_stopped_waiting(struct px_vm *vm, int vp) { (void) vm; (void) vp; return false; }
void px_vm_counters(uint64_t *nested_faults, uint64_t *nested_us, uint64_t *intercepts, uint64_t *run_us) {
    // helpers made, and the time it took, where a hypervisor's counters go
    *nested_faults = hp_spawned;
    *nested_us = hp_spawn_ns / 1000;
    *intercepts = hp_cancels;
    *run_us = 0;
}
void px_vm_populate_stats(uint64_t *calls, uint64_t *bytes, uint64_t *us) { *calls = *bytes = *us = 0; }

// Pages outside the window aren't in the helper (they are ish's own memory,
// which it can't map): the address space is translated once it needs one.
bool px_vm_map_page(struct px_vm *vm, uint64_t va, void *host, void *base, size_t size, bool write, bool exec) {
    (void) vm; (void) va; (void) host; (void) base; (void) size; (void) write; (void) exec;
    return false;
}
bool px_vm_unmap_pages(struct px_vm *vm, uint64_t va, uint64_t len) { (void) vm; (void) va; (void) len; return false; }
void px_vm_shootdown(struct px_vm *vm) { (void) vm; }

// No thread of the address space runs guest code until hold is false: the
// caller has its mem->lock to write, which the threads' owners (vm.c) need to
// run them again, so stopping those that run is all there is to do.
void px_vm_hold(struct px_vm *vm, bool hold) {
    if (!hold || vm->ctl == NULL)
        return;
    for (int i = 0; i < HP_VCPUS; i++) {
        struct hp_mb *mb = hp_mb(vm, i);
        if (!mb->made)
            continue;
        while (__atomic_load_n(&mb->st, __ATOMIC_SEQ_CST) == HP_RUNNING && mb->tid != 0) {
            syscall(SYS_tgkill, vm->pid, (pid_t) mb->tid, SIGUSR1);
            struct timespec ts = {0, 10000000};
            if (hp_futex(&mb->st, FUTEX_WAIT, HP_RUNNING, &ts) < 0 && errno == ETIMEDOUT && hp_dead(vm))
                return;
        }
    }
}
void px_vm_forget_host(void *host, size_t len) { (void) host; (void) len; }
void px_vm_populate(void *addr, size_t len, bool write) { (void) addr; (void) len; (void) write; }
