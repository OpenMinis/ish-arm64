#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <fcntl.h>
#if defined(__APPLE__) || defined(__GLIBC__) || defined(_WIN32)
#include <execinfo.h>
#define HAVE_BACKTRACE 1
#endif
#include "util/signpost.h"
#include "kernel/pmu.h"
#include "kernel/diag.h"
#include <termios.h>
#include <unistd.h>
#include <pthread.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>   // [T-ish-cli-memory-governor] hw.memsize
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif
#include "kernel/calls.h"
#include "kernel/mm.h"    // [T-ish-cli-memory-governor] ish_set_memory_status
#include "kernel/task.h"
#include "emu/cpu.h"
#include "emu/tlb.h"
#include "asbestos/recover.h"
#include "fs/xnet.h"
#include "fs/netpolicy.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#undef ISH_INTERNAL
#include "xX_main_Xx.h"

// Thread-local JIT recovery state (defined in asbestos.c)
extern __thread volatile sig_atomic_t in_jit;
extern __thread volatile uint64_t jit_saved_pc;

// Diagnostic: JIT crash info (defined in calls.c)
extern __thread volatile uint64_t jit_last_host_fault;
extern __thread volatile uint64_t jit_last_x7;
extern __thread volatile uint64_t jit_last_x10;
extern __thread volatile int jit_crash_count;

#ifdef GUEST_ARM64
// Assembly trampoline: returns INT_JIT_CRASH via fiber_exit (defined in entry.S)
extern void jit_crash_trampoline(void);
#endif

// Field offsets needed by the JIT crash handler.
//
// These were previously hand-copied integer literals, and three of the four had
// drifted from the structs they describe (segfault_addr 832 vs 840,
// segfault_was_write 840 vs 848, jit_exit_sp 920 vs 936). The jit_exit_sp error
// is the damaging one: offset 920 lands on `fiber_frame.value[3]`, the crosspage
// scratch buffer, so recovery restored SP from leftover guest data (or 0) and
// `fiber_exit`'s first instruction — `ldr lr, [sp, #0x60]` — faulted. That is
// the `fiber_exit + 0` <- `handle_miss_… + 4` crash signature, including the
// literal `KERN_INVALID_ADDRESS at 0x60` seen when the buffer happened to be 0.
//
// Derive them from the actual types instead. main.c already includes both
// headers, so offsetof cannot drift; a struct-layout change now updates these
// automatically rather than silently corrupting recovery.
#include <stddef.h>
#include "asbestos/frame.h"
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
#endif
#ifdef GUEST_ARM64
#define CRASH_CPU_pc                offsetof(struct cpu_state, pc)
#define CRASH_CPU_segfault_addr     offsetof(struct cpu_state, segfault_addr)
#define CRASH_CPU_segfault_was_write offsetof(struct cpu_state, segfault_was_write)
#define CRASH_LOCAL_jit_exit_sp     offsetof(struct fiber_frame, jit_exit_sp)

// The gadgets reach the same fields through cpu-offsets.h, which meson
// generates from these structs. Tie the two views together so a future layout
// change can never leave the C recovery path and the assembly disagreeing --
// silent disagreement is exactly how the literals above went stale.
#include "cpu-offsets.h"
static_assert(CRASH_CPU_pc                 == CPU_pc,                 "cpu-offsets drift: pc");
static_assert(CRASH_CPU_segfault_addr      == CPU_segfault_addr,      "cpu-offsets drift: segfault_addr");
static_assert(CRASH_CPU_segfault_was_write == CPU_segfault_was_write, "cpu-offsets drift: segfault_was_write");
static_assert(CRASH_LOCAL_jit_exit_sp      == LOCAL_jit_exit_sp,      "cpu-offsets drift: jit_exit_sp");
#endif

#if defined(_WIN32) && defined(__aarch64__) && defined(GUEST_ARM64)
// A host access violation while running guest code (stale TLB after CoW and
// the like): what crash_handler() does on Apple, from a vectored handler --
// the block runs again from its start, or the guest gets SIGSEGV.
static bool guest_code_fault(struct px_fault *f) {
    if (!in_jit)
        return false;
#ifdef ISH_JIT
    jit_crash_sync_regs(f->pc, f->x, 0);
#endif
    uint64_t cpu_ptr = f->x[1];   // _cpu
    jit_last_host_fault = f->addr;
    jit_last_x7 = f->x[7];
    jit_last_x10 = f->x[10];
    jit_crash_count++;
    *(addr_t *) (cpu_ptr + CRASH_CPU_segfault_addr) = (f->x[7] - f->x[10]) & 0xffffffffffffULL;
    *(bool *) (cpu_ptr + CRASH_CPU_segfault_was_write) = f->is_write;
    *(uint64_t *) (cpu_ptr + CRASH_CPU_pc) = (uint64_t) jit_saved_pc;
    f->sp = *(uint64_t *) (cpu_ptr + CRASH_LOCAL_jit_exit_sp);
    f->pc = (uint64_t) jit_crash_trampoline;
    return true;
}
#endif

#if defined(__linux__) && defined(__aarch64__) && defined(GUEST_ARM64)
#include <ucontext.h>
// The fault's ESR, from the records the kernel puts after the registers
// (struct _aarch64_ctx: magic, size); -1 if it left none.
static int64_t linux_fault_esr(ucontext_t *uc) {
    const uint8_t *p = (const uint8_t *) &uc->uc_mcontext.__reserved;
    const uint8_t *end = p + sizeof(uc->uc_mcontext.__reserved);
    while (p + 8 <= end) {
        uint32_t magic, size;
        memcpy(&magic, p, 4);
        memcpy(&size, p + 4, 4);
        if (magic == 0 || size < 8 || p + size > end)
            break;
        if (magic == 0x45535201 && size >= 16) {   // ESR_MAGIC
            uint64_t esr;
            memcpy(&esr, p + 8, 8);
            return (int64_t) esr;
        }
        p += size;
    }
    return -1;
}
#endif

// [ish#42] Seconds the non-JIT crash report may take before the process exits
// anyway: the report must never be what keeps a crashed process alive.
#define CRASH_REPORT_TIMEOUT_S 3

static void crash_report_timeout(int sig) {
    (void) sig;
    static const char msg[] = "\n=== HOST CRASH: report timed out, exiting ===\n";
    write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(139);
}

static void crash_handler(int sig, siginfo_t *info, void *ctx) {
    if (sig == SIGSEGV || sig == SIGBUS)
        ish_diag_add(DIAG_HOST_FAULTS, 1);
#if defined(__aarch64__) && defined(GUEST_ARM64) && defined(ISH_JIT) && ISH_SBA
    if ((sig == SIGSEGV || sig == SIGBUS) && jit_fastmem_fault(ctx)) {
        ish_diag_add(DIAG_HOST_FAULTS_FM, 1);
        return;
    }
#endif
// The recovery and register dump read Darwin's mcontext layout.
#if defined(__aarch64__) && defined(GUEST_ARM64) && defined(__APPLE__)
    // If we're inside JIT code and got SIGSEGV/SIGBUS, recover by redirecting
    // execution to jit_crash_trampoline via ucontext PC manipulation.
    // This avoids the overhead of _setjmp on every block entry.
    if ((sig == SIGSEGV || sig == SIGBUS) && in_jit) {
        ucontext_t *uc = (ucontext_t *)ctx;
#ifdef ISH_JIT
        // Pinned guest registers live only in host registers inside native code.
        jit_crash_sync(uc);
#endif

        // _cpu is in x1 — pointer to cpu_state within fiber_frame
        uint64_t cpu_ptr = uc->uc_mcontext->__ss.__x[1];

        // Reconstruct guest segfault_addr from registers.
        // x7 = _addr (host pointer = data_minus_addr + guest_addr)
        // x10 may hold data_minus_addr from TLB lookup (but only on TLB HIT path)
        uint64_t x7 = uc->uc_mcontext->__ss.__x[7];
        uint64_t x10 = uc->uc_mcontext->__ss.__x[10];
        uint64_t guest_addr = (x7 - x10) & 0xffffffffffffULL;

        // Store diagnostic info for handle_interrupt to read
        jit_last_host_fault = (uint64_t)info->si_addr;
        jit_last_x7 = x7;
        jit_last_x10 = x10;
        jit_crash_count++;

        // Determine read/write from host ESR. Bit 6 (WnR): 0=read, 1=write.
        uint64_t esr = uc->uc_mcontext->__es.__esr;
        int was_write = (esr & 0x40) != 0;

        // Write crash info directly to cpu_state via _cpu pointer.
        // Each store must match the field's real width: segfault_was_write is a
        // `bool`, and the previous `*(int *)` store wrote 4 bytes over it and the
        // padding before `trapno`. The generated gadgets use `strb` for the same
        // field, so 1 byte is the correct width on both sides.
        *(addr_t *)(cpu_ptr + CRASH_CPU_segfault_addr) = guest_addr;
        *(bool *)(cpu_ptr + CRASH_CPU_segfault_was_write) = (bool)was_write;
        // Restore guest PC to block start for re-execution
        *(uint64_t *)(cpu_ptr + CRASH_CPU_pc) = (uint64_t)jit_saved_pc;

        // Restore SP to the value saved by fiber_enter, so fiber_exit
        // can correctly pop the callee-saved register frame.
        uint64_t exit_sp = *(uint64_t *)(cpu_ptr + CRASH_LOCAL_jit_exit_sp);
        uc->uc_mcontext->__ss.__sp = exit_sp;

        // Redirect execution to crash trampoline (returns INT_JIT_CRASH)
        uc->uc_mcontext->__ss.__pc = (uint64_t)jit_crash_trampoline;

        // Unblock signal so it can fire again on next crash
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        sigprocmask(SIG_UNBLOCK, &unblock, NULL);

        // Signal handler returns; execution resumes at jit_crash_trampoline
        return;
    }
#elif defined(__aarch64__) && defined(GUEST_ARM64) && defined(__linux__)
    // The same recovery from Linux's mcontext: the block runs again from its
    // start, or the guest gets SIGSEGV.
    if ((sig == SIGSEGV || sig == SIGBUS) && in_jit) {
        ucontext_t *uc = (ucontext_t *) ctx;
#ifdef ISH_JIT
        jit_crash_sync(uc);
#endif
        uint64_t cpu_ptr = uc->uc_mcontext.regs[1];   // _cpu
        uint64_t x7 = uc->uc_mcontext.regs[7];
        uint64_t x10 = uc->uc_mcontext.regs[10];
        jit_last_host_fault = (uint64_t) info->si_addr;
        jit_last_x7 = x7;
        jit_last_x10 = x10;
        jit_crash_count++;
        int64_t esr = linux_fault_esr(uc);
        *(addr_t *) (cpu_ptr + CRASH_CPU_segfault_addr) = (x7 - x10) & 0xffffffffffffULL;
        *(bool *) (cpu_ptr + CRASH_CPU_segfault_was_write) = esr >= 0 && (esr & 0x40) != 0;   // WnR
        *(uint64_t *) (cpu_ptr + CRASH_CPU_pc) = (uint64_t) jit_saved_pc;
        uc->uc_mcontext.sp = *(uint64_t *) (cpu_ptr + CRASH_LOCAL_jit_exit_sp);
        uc->uc_mcontext.pc = (uint64_t) jit_crash_trampoline;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        sigprocmask(SIG_UNBLOCK, &unblock, NULL);
        return;
    }
#endif

    // Non-JIT crash: dump state and exit.
    //
    // [ish#42] Arm a watchdog first. The report below symbolizes frames with
    // backtrace_symbols_fd -> dladdr, which is not async-signal-safe; with a
    // smashed stack (a 16 KB command line overrunning argv_copy put
    // 0x616161616161 in main's return address) dladdr spun inside dyld
    // forever and the crashed CLI never exited.
#if !defined(_WIN32)   // no SIGALRM there
    struct sigaction watchdog = {0};
    watchdog.sa_handler = crash_report_timeout;
    sigaction(SIGALRM, &watchdog, NULL);
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_UNBLOCK, &alrm, NULL);
    alarm(CRASH_REPORT_TIMEOUT_S);
#endif

    char buf[512];
    int len;
    len = snprintf(buf, sizeof(buf), "\n=== HOST CRASH: signal %d ===\nfault addr: %p\n", sig, info->si_addr);
    write(STDERR_FILENO, buf, len);
#if defined(__aarch64__) && defined(__APPLE__)
    ucontext_t *uc = (ucontext_t *)ctx;
    len = snprintf(buf, sizeof(buf),
        "pc:  0x%llx\nlr:  0x%llx\nsp:  0x%llx\n"
        "x0:  0x%llx\nx1:  0x%llx\nx2:  0x%llx\n"
        "x7:  0x%llx\nx28: 0x%llx\n",
        uc->uc_mcontext->__ss.__pc, uc->uc_mcontext->__ss.__lr,
        uc->uc_mcontext->__ss.__sp,
        uc->uc_mcontext->__ss.__x[0], uc->uc_mcontext->__ss.__x[1],
        uc->uc_mcontext->__ss.__x[2],
        uc->uc_mcontext->__ss.__x[7], uc->uc_mcontext->__ss.__x[28]);
    write(STDERR_FILENO, buf, len);
#elif defined(__aarch64__) && defined(__linux__)
    {
        // No backtrace() on musl: the registers and the mappings that hold
        // pc and lr are what there is to go on.
        ucontext_t *uc = (ucontext_t *)ctx;
        uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
        len = snprintf(buf, sizeof(buf),
            "pc:  0x%llx\nlr:  0x%llx\nsp:  0x%llx\nfp:  0x%llx\n"
            "x0:  0x%llx\nx1:  0x%llx\nx2:  0x%llx\nx3:  0x%llx\n",
            (unsigned long long) pc, (unsigned long long) lr,
            (unsigned long long) uc->uc_mcontext.sp, (unsigned long long) uc->uc_mcontext.regs[29],
            (unsigned long long) uc->uc_mcontext.regs[0], (unsigned long long) uc->uc_mcontext.regs[1],
            (unsigned long long) uc->uc_mcontext.regs[2], (unsigned long long) uc->uc_mcontext.regs[3]);
        write(STDERR_FILENO, buf, len);
        int maps = open("/proc/self/maps", O_RDONLY);
        if (maps >= 0) {
            static char mbuf[1 << 16];
            char line[256];
            size_t used = 0;
            ssize_t got;
            while ((got = read(maps, mbuf + used, sizeof(mbuf) - 1 - used)) > 0) {
                used += got;
                mbuf[used] = '\0';
                char *start = mbuf, *nl;
                while ((nl = strchr(start, '\n')) != NULL) {
                    *nl = '\0';
                    unsigned long lo, hi;
                    if (sscanf(start, "%lx-%lx", &lo, &hi) == 2 &&
                            ((pc >= lo && pc < hi) || (lr >= lo && lr < hi) ||
                             ((uint64_t) info->si_addr >= lo && (uint64_t) info->si_addr < hi))) {
                        len = snprintf(line, sizeof(line), "map: %s\n", start);
                        write(STDERR_FILENO, line, len);
                    }
                    start = nl + 1;
                }
                used = strlen(start);
                memmove(mbuf, start, used);
            }
            close(maps);
        }
    }
#endif
#if HAVE_BACKTRACE
    void *bt[20];
    int n = backtrace(bt, 20);
    // Symbolize frames up to the first one that cannot be a return address;
    // past a smashed frame the chain is garbage, so print the rest raw
    // instead of handing it to dladdr.
    int good = 0;
    while (good < n) {
        uintptr_t a = (uintptr_t) bt[good];
#ifdef __aarch64__
        if (a == 0 || (a & 3) != 0) // an arm64 return address is 4-byte aligned
            break;
#else
        if (a == 0)
            break;
#endif
        good++;
    }
    backtrace_symbols_fd(bt, good, STDERR_FILENO);
    for (int i = good; i < n; i++) {
        len = snprintf(buf, sizeof(buf), "%-3d ??? 0x%016lx (not a code address)\n", i, (unsigned long) (uintptr_t) bt[i]);
        write(STDERR_FILENO, buf, len);
    }
#endif
    _exit(139);
}

// [ish#42] Append "name=value" and its NUL to the NUL-separated list in
// envp[cap], keeping room for the list's final NUL; an entry that does not fit
// is left out. The previous `p += snprintf(...) + 1` advanced p by the length
// it WANTED to write, so a long host TERM pushed p past the buffer and the
// next `sizeof(envp) - p` wrapped around to a huge size.
static size_t envp_put(char *envp, size_t cap, size_t p, const char *name, const char *value) {
    size_t nlen = strlen(name), vlen = strlen(value);
    size_t need = nlen + 1 + vlen + 1;
    if (p + need + 1 > cap)
        return p;
    memcpy(envp + p, name, nlen);
    envp[p + nlen] = '=';
    memcpy(envp + p + nlen + 1, value, vlen + 1);
    return p + need;
}

static struct termios saved_termios;
static int saved_termios_valid;

void restore_termios(void) {
    if (saved_termios_valid)
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
}

#ifdef ISH_GADGET_PROFILE
extern uint64_t g_profile_buf[65536];
extern uint64_t g_profile_idx;
#include <dlfcn.h>

// atexit-installed dumper: bucket the ring-buffer entries by symbol address,
// look up each via dladdr, print top-20 with name + count + percentage.
// Also reports the most common consecutive (gadget_a, gadget_b) pairs.
static const char *resolve_sym(uint64_t addr) {
    Dl_info info;
    if (dladdr((void *)addr, &info) && info.dli_sname)
        return info.dli_sname;
    return "?";
}

void dump_gadget_profile(void) {
    uint64_t total_writes = g_profile_idx;
    uint64_t samples = total_writes < 65536 ? total_writes : 65536;
    if (samples == 0) {
        fprintf(stderr, "[gadget-prof] no samples collected\n");
        return;
    }

    typedef struct { uint64_t addr; uint64_t count; } slot_t;
    enum { MAX_DISTINCT = 4096 };
    slot_t *slots = calloc(MAX_DISTINCT, sizeof(slot_t));
    if (!slots) return;
    uint64_t distinct = 0;

    for (uint64_t i = 0; i < samples; i++) {
        uint64_t a = g_profile_buf[i];
        if (a == 0) continue;
        uint64_t j;
        for (j = 0; j < distinct; j++)
            if (slots[j].addr == a) { slots[j].count++; break; }
        if (j == distinct && distinct < MAX_DISTINCT) {
            slots[distinct].addr = a;
            slots[distinct].count = 1;
            distinct++;
        }
    }

    int n_top = distinct < 20 ? (int)distinct : 20;
    fprintf(stderr, "[gadget-prof] %llu total dispatches, %llu samples, %llu distinct gadgets\n",
            (unsigned long long)total_writes,
            (unsigned long long)samples,
            (unsigned long long)distinct);
    fprintf(stderr, "[gadget-prof] top %d singles:\n", n_top);
    for (int rank = 0; rank < n_top; rank++) {
        uint64_t best_count = 0;
        uint64_t best_idx = 0;
        for (uint64_t j = 0; j < distinct; j++) {
            if (slots[j].count > best_count) {
                best_count = slots[j].count;
                best_idx = j;
            }
        }
        if (best_count == 0) break;
        double pct = 100.0 * (double)best_count / (double)samples;
        fprintf(stderr, "[gadget-prof]  %2d. %-40s %8llu  %5.2f%%\n",
                rank + 1, resolve_sym(slots[best_idx].addr),
                (unsigned long long)best_count, pct);
        slots[best_idx].count = 0;
    }

    // Pair statistics: (a,b) consecutive-dispatch counts. Linear-probe hash table.
    typedef struct { uint64_t a, b, count; } pair_t;
    enum { PAIR_TBL = 16384 };
    pair_t *pairs = calloc(PAIR_TBL, sizeof(pair_t));
    if (!pairs) { free(slots); return; }
    uint64_t pair_distinct = 0;
    for (uint64_t i = 0; i + 1 < samples; i++) {
        uint64_t a = g_profile_buf[i], b = g_profile_buf[i + 1];
        if (a == 0 || b == 0) continue;
        uint64_t h = (a * 0x9e3779b97f4a7c15ULL) ^ ((b * 0xbf58476d1ce4e5b9ULL) >> 17);
        h &= (PAIR_TBL - 1);
        for (int probe = 0; probe < PAIR_TBL; probe++) {
            uint64_t k = (h + probe) & (PAIR_TBL - 1);
            if (pairs[k].count == 0) {
                pairs[k].a = a; pairs[k].b = b; pairs[k].count = 1;
                pair_distinct++;
                break;
            }
            if (pairs[k].a == a && pairs[k].b == b) {
                pairs[k].count++;
                break;
            }
        }
    }
    fprintf(stderr, "[gadget-prof] %llu distinct pairs; top 20:\n",
            (unsigned long long)pair_distinct);
    for (int rank = 0; rank < 20; rank++) {
        uint64_t best_count = 0;
        uint64_t best_idx = 0;
        for (uint64_t j = 0; j < PAIR_TBL; j++) {
            if (pairs[j].count > best_count) {
                best_count = pairs[j].count;
                best_idx = j;
            }
        }
        if (best_count == 0) break;
        double pct = 100.0 * (double)best_count / (double)samples;
        char ab[200];
        snprintf(ab, sizeof(ab), "%s + %s",
                 resolve_sym(pairs[best_idx].a),
                 resolve_sym(pairs[best_idx].b));
        fprintf(stderr, "[gadget-prof]  P%2d. %-72s %8llu  %5.2f%%\n",
                rank + 1, ab, (unsigned long long)best_count, pct);
        pairs[best_idx].count = 0;
    }
    free(pairs);
    free(slots);
}
#endif

extern void dump_pc_hist(void);
extern void dump_pc_trace(void);

static void microbench_signal_dump(int sig) {
    (void)sig;
    dump_pc_hist();
    dump_pc_trace();
#ifdef GUEST_ARM64
    // Walk all tasks, dump guest x21 if available (microbench counter reg).
    extern struct pid pids[];
    for (int i = 1; i < 8; i++) {
        struct task *t = pid_get_task(i);
        if (t && t->cpu.x21 != 0) {
            fprintf(stderr, "guest_pid=%d  x21=%llu\n", i, (unsigned long long)t->cpu.x21);
        }
    }
#endif
    _exit(0);
}

// Poller thread for ISH_POLL_ADDR (see main): logs value transitions of a
// guest u32 with wall-clock timestamps, without perturbing guest stores.
void *poll_fn(void *arg) {
    uint64_t addr = *(uint64_t *)arg;
    uint32_t last = 0xdeadbeef;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        uint32_t v = 0xdead0003;
        struct task *t = pid_get_task(1);
        if (t && t->mem) {
            extern uint32_t mem_watch_peek32_mem(struct mem *mem, uint64_t addr);
            v = mem_watch_peek32_mem(t->mem, addr);
        }
        if (v != last) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = (now.tv_sec - t0.tv_sec) + (now.tv_nsec - t0.tv_nsec) / 1e9;
            fprintf(stderr, "[poll] t=%.4fs [0x%llx] = 0x%x (was 0x%x)\n",
                    dt, (unsigned long long)addr, v, last);
            last = v;
        }
        usleep(1000);
    }
    return NULL;
}

// [T-ish-cli-memory-governor] Host memory feed for the CLI.
//
// Mirrors ISHKernel.m's ish_memory_governor_tick: report the process's physical
// footprint and the remaining allowance, and let the kernel's state machine own
// the BRAKE/OK decision. Two deliberate differences from iOS:
//
//   * there is no jetsam line on macOS, so the "limit" is host physical RAM
//     rather than footprint + os_proc_available_memory();
//   * a 250ms dispatch timer would drag libdispatch into a build that does not
//     otherwise need it, so this is a plain detached pthread on the same
//     cadence. The kernel's >2s staleness rule still fails closed if it dies.
#ifdef _WIN32
static uint64_t ish_cli_phys_footprint(void) {
    return px_process_footprint();
}

static uint64_t ish_cli_host_ram(void) {
    uint64_t total, avail;
    px_mem_info(&total, &avail);
    return total;
}
#elif defined(__APPLE__)
static uint64_t ish_cli_phys_footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    return (uint64_t) info.phys_footprint;
}

static uint64_t ish_cli_host_ram(void) {
    // hw.memsize is the machine's physical RAM; on a CLI host that is the only
    // honest ceiling available (no per-process allowance exists).
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &len, NULL, 0) != 0)
        return 0;
    return bytes;
}
#else
static uint64_t ish_cli_phys_footprint(void) {
    // resident pages, the closest Linux has to phys_footprint
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL)
        return 0;
    unsigned long long size = 0, resident = 0;
    int n = fscanf(f, "%llu %llu", &size, &resident);
    fclose(f);
    return n == 2 ? (uint64_t) resident * (uint64_t) sysconf(_SC_PAGESIZE) : 0;
}

static uint64_t ish_cli_host_ram(void) {
    struct sysinfo si;
    if (sysinfo(&si) != 0)
        return 0;
    return (uint64_t) si.totalram * si.mem_unit;
}

#endif
static void ish_cli_memory_governor_tick(void) {
    uint64_t ram = ish_cli_host_ram();
    uint64_t footprint = ish_cli_phys_footprint();
    if (ram == 0 || footprint == 0)
        return; // couldn't measure — staleness rule handles a dead feed
    // Leave a slice of RAM to the rest of the system rather than letting the
    // guest believe every byte is its own; the guest share matches the 0.8 the
    // iOS side uses for the same reason.
    uint64_t limit = (uint64_t)((double)ram * 0.8);
    uint64_t avail = limit > footprint ? limit - footprint : 0;
#ifdef _WIN32
    // the footprint is what is in RAM; what is mapped is committed already,
    // so also stop short of the system's commit limit
    uint64_t commit = px_commit_avail(), keep = 512ull << 20;
    uint64_t commit_room = commit > keep ? commit - keep : 0;
    if (commit_room < avail)
        avail = commit_room;
#endif
    ish_set_memory_status(limit, avail, false);
}

static void *ish_cli_memory_governor_thread(void *arg) {
    (void) arg;
    for (;;) {
        ish_cli_memory_governor_tick();
        usleep(250 * 1000);
    }
    return NULL;
}

static void ish_cli_memory_governor_start(void) {
    // Prime the feed BEFORE the guest boots. The first allocations happen
    // during exec of init, long before a 250ms tick would land, and until the
    // feed exists the kernel is still on the legacy ledger.
    ish_cli_memory_governor_tick();
    ish_mem_refresh_hook = ish_cli_memory_governor_tick;
    pthread_t t;
    if (pthread_create(&t, NULL, ish_cli_memory_governor_thread, NULL) == 0)
        pthread_detach(t);
}

static char test_hook_guest[4096];
static char test_hook_host[4096];

static bool test_hook_prefix_match(const char *path, const char *prefix, const char **tail) {
    size_t n = strlen(prefix);
    if (strncmp(path, prefix, n) != 0 || (path[n] != '/' && path[n] != '\0'))
        return false;
    *tail = path + n;
    return true;
}

static bool test_hook_translate(const char *guest_path, uint64_t fs_context,
                                char *out, size_t out_size) {
    (void) fs_context;
    const char *tail;
    if (!test_hook_prefix_match(guest_path, test_hook_guest, &tail))
        return false;
    // A hook answers for the whole path or not at all: one that does not fit
    // is given an over-long name, which no host call accepts (ENAMETOOLONG),
    // never a cut-off path. The app's hook (ISHKernel.m) does the same.
    if (snprintf(out, out_size, "%s%s", test_hook_host, tail) >= (int) out_size && out_size > NAME_MAX + 3) {
        out[0] = '/';
        memset(out + 1, 'x', NAME_MAX + 1);
        out[NAME_MAX + 2] = '\0';
    }
    return true;
}

static bool test_hook_reverse(const char *host_path, char *out, size_t out_size) {
    const char *tail;
    if (!test_hook_prefix_match(host_path, test_hook_host, &tail))
        return false;
    snprintf(out, out_size, "%s%s", test_hook_guest, tail);
    return true;
}

static void test_path_hook_install(const char *spec) {
    if (spec == NULL)
        return;
    const char *eq = strchr(spec, '=');
    if (eq == NULL || eq == spec || spec[0] != '/') {
        fprintf(stderr, "ISH_TEST_PATH_HOOK: expected /guest/prefix=/host/dir\n");
        return;
    }
    snprintf(test_hook_guest, sizeof(test_hook_guest), "%.*s", (int) (eq - spec), spec);
    // F_GETPATH reports the resolved path (/tmp -> /private/tmp), so the
    // reverse hook has to compare against the same spelling.
    if (realpath(eq + 1, test_hook_host) == NULL) {
        fprintf(stderr, "ISH_TEST_PATH_HOOK: cannot resolve %s\n", eq + 1);
        return;
    }
    fakefs_set_path_translate_hook(test_hook_translate);
    fakefs_set_path_reverse_hook(test_hook_reverse);
}

// ---- Delete guard and static bind mounts, for tests (fs/fake.h) ----
// [FEAT-261116-11]
//   ISH_TEST_BIND=/guest=/host[,/guest2=/host2...]  static bind mounts, the
//       way the app binds /var/minis/shared and the external folders
//   ISH_TEST_BIND_RO=...   the same, mounted read-only
//   ISH_TEST_GUARD=<verdict>   installs a guard hook:
//       allow | deny             answer at once
//       wait:<ms>:allow|deny     block first (polling for a kill), then answer
//       hang                     block until the task is killed (60 s cap, then deny)
//       badvalue                 answer with a value fakefs does not know
//   ISH_TEST_GUARD_SCOPE=<n>   FAKEFS_GUARD_SCOPE_* bits (default 3)
//   ISH_TEST_GUARD_ONLY=<str>  the verdict applies to host paths containing
//       <str>; every other path is allowed at once
//   ISH_TEST_GUARD_LOG=<file>  one line per call: op, guest, host, routed, tgid, ancestors
//   ISH_TEST_GUARD_REBIND=/guest=/host   while waiting, point that bind mount
//       at another host directory (the user changing mounts under a question)
//   ISH_TEST_GUARD_UNBIND=/guest         while waiting, remove that bind mount
//   ISH_TEST_GUARD_PLAIN=/guest/prefix   a plain-rootfs prefix guarded too
//   ISH_TEST_GUARD_RELINK=/host/link=/host/target   while waiting, re-point
//       that host symbolic link (the app switching the session a link shows)
static char test_guard_mode[64];
static char test_guard_only[1024];
static char test_guard_log[1024];
static char test_guard_rebind[2048];
static char test_guard_unbind[1024];
static char test_guard_relink[2048];
static pthread_mutex_t test_guard_log_lock = PTHREAD_MUTEX_INITIALIZER;
//   ISH_TEST_TRASH=<host dir>   every allowed removal is offered to a commit
//       hook that moves the file into <host dir> (named <n>) and appends
//       "<n>\t<op>\t<guest>\t<has stat>\t<mode, octal>\t<uid>\t<gid>" to
//       <host dir>/manifest
//   ISH_TEST_TRASH_MODE=move (default) | delete (answer "delete as usual")
//       | deny | lie (answer "removed" without moving anything)
//       | copy[:<ms>] (a trash on another volume: COPY the file to
//         <host dir>/<n> via "<n>.partial", taking <ms>, then answer "delete";
//         killed meanwhile -> the partial is removed, "interrupted")
//       | copyfail[:<ms>] (the copy fails after <ms>: partial removed, deny)
//   ISH_TEST_TRASH_RESTAT=/guest/path=<mode octal>:<uid>:<gid>  at start, set
//       that path's guest stat (fakefs_guest_stat_restore)
static char test_trash_dir[1024];
static char test_trash_mode[32];
static int test_trash_seq;

// A slow copy for the "another volume" modes. 0 = copied, -1 = failed,
// -2 = the task is being killed (nothing is left in either case but 0).
static int test_copy_slowly(const char *from, const char *dest, int ms, bool fail) {
    char partial[1200];
    snprintf(partial, sizeof(partial), "%s.partial", dest);
    FILE *in = fopen(from, "rb"), *out = fopen(partial, "wb");
    if (in == NULL || out == NULL) {
        if (in) fclose(in);
        if (out) { fclose(out); unlink(partial); }
        return -1;
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    for (int waited = 0; waited < ms; waited += 20) {
        if (fakefs_guard_should_abort()) {
            unlink(partial);
            return -2;
        }
        usleep(20000);
    }
    if (fail || rename(partial, dest) < 0) {
        unlink(partial);
        return -1;
    }
    return 0;
}

static int test_commit_hook(const struct fakefs_guard_request *req) {
    if (strcmp(test_trash_mode, "delete") == 0)
        return FAKEFS_COMMIT_DELETE;
    if (strncmp(test_trash_mode, "copy", 4) == 0) {
        bool fail = strncmp(test_trash_mode, "copyfail", 8) == 0;
        const char *colon = strchr(test_trash_mode, ':');
        int ms = colon != NULL ? atoi(colon + 1) : 0;
        if (req->op == FAKEFS_GUARD_OP_RMDIR || req->is_dir)
            return FAKEFS_COMMIT_DELETE;
        pthread_mutex_lock(&test_guard_log_lock);
        int n = ++test_trash_seq;
        pthread_mutex_unlock(&test_guard_log_lock);
        char dest[1100];
        snprintf(dest, sizeof(dest), "%s/%d", test_trash_dir, n);
        int r = test_copy_slowly(req->host_path, dest, ms, fail);
        if (r == -2)
            return FAKEFS_GUARD_INTERRUPTED;
        // Copied: the kernel deletes the original. Not copied: it stays.
        return r == 0 ? FAKEFS_COMMIT_DELETE : FAKEFS_GUARD_DENY;
    }
    if (strcmp(test_trash_mode, "deny") == 0)
        return FAKEFS_GUARD_DENY;
    if (strcmp(test_trash_mode, "lie") == 0)
        return FAKEFS_COMMIT_REMOVED;
    pthread_mutex_lock(&test_guard_log_lock);
    int n = ++test_trash_seq;
    char line[4096], manifest[1100], dest[1100];
    snprintf(manifest, sizeof(manifest), "%s/manifest", test_trash_dir);
    snprintf(dest, sizeof(dest), "%s/%d", test_trash_dir, n);
    int len = snprintf(line, sizeof(line), "%d\t%d\t%s\t%d\t%o\t%u\t%u\n", n, req->op, req->guest_path,
                       req->has_guest_stat ? 1 : 0, req->guest_mode, req->guest_uid, req->guest_gid);
    FILE *f = fopen(manifest, "a");
    if (f != NULL) {
        fwrite(line, 1, len, f);
        fclose(f);
    }
    pthread_mutex_unlock(&test_guard_log_lock);
    // A directory is only recorded; fakefs removes it itself.
    if (req->op == FAKEFS_GUARD_OP_RMDIR || req->is_dir)
        return FAKEFS_COMMIT_DELETE;
    if (rename(req->host_path, dest) < 0)
        return FAKEFS_COMMIT_DELETE;
    return FAKEFS_COMMIT_REMOVED;
}

static void test_bind_install(const char *spec, bool readonly) {
    if (spec == NULL)
        return;
    char buf[8192];
    snprintf(buf, sizeof(buf), "%s", spec);
    for (char *item = strtok(buf, ","); item != NULL; item = strtok(NULL, ",")) {
        char *eq = strchr(item, '=');
        if (eq == NULL || item[0] != '/') {
            fprintf(stderr, "ISH_TEST_BIND: expected /guest=/host, got %s\n", item);
            continue;
        }
        *eq = '\0';
        int err = fakefs_bind_mount(item, eq + 1, readonly);
        if (err < 0)
            fprintf(stderr, "ISH_TEST_BIND: %s -> %s failed (%d)\n", item, eq + 1, err);
    }
}

// Sleeps `ms` in short slices; false as soon as the task is to die.
static bool test_guard_sleep(long ms) {
    for (long waited = 0; waited < ms; waited += 20) {
        if (fakefs_guard_should_abort())
            return false;
        struct timespec ts = {0, 20 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return !fakefs_guard_should_abort();
}

static int test_guard_hook(const struct fakefs_guard_request *req) {
    if (test_guard_log[0] != '\0') {
        int anc[16];
        int n = fakefs_guard_ancestry(anc, 16);
        char line[4096];
        int len = snprintf(line, sizeof(line), "%d\t%s\t%s\t%d\t%d\t",
                           req->op, req->guest_path, req->host_path, req->routed ? 1 : 0, req->tgid);
        for (int i = 0; i < n && len < (int) sizeof(line) - 16; i++)
            len += snprintf(line + len, sizeof(line) - len, i ? ",%d" : "%d", anc[i]);
        len += snprintf(line + len, sizeof(line) - len, "\n");
        pthread_mutex_lock(&test_guard_log_lock);
        FILE *f = fopen(test_guard_log, "a");
        if (f != NULL) {
            fwrite(line, 1, len, f);
            fclose(f);
        }
        pthread_mutex_unlock(&test_guard_log_lock);
    }
    if (test_guard_only[0] != '\0' && strstr(req->host_path, test_guard_only) == NULL)
        return FAKEFS_GUARD_PROCEED;
    const char *mode = test_guard_mode;
    int trash = test_trash_dir[0] != '\0' ? FAKEFS_GUARD_TRASH : 0;
    if (strcmp(mode, "allow") == 0)
        return FAKEFS_GUARD_PROCEED | trash;
    if (strcmp(mode, "deny") == 0)
        return FAKEFS_GUARD_DENY;
    if (strcmp(mode, "badvalue") == 0)
        return 77;
    if (strcmp(mode, "hang") == 0)
        return test_guard_sleep(60000) ? FAKEFS_GUARD_DENY : FAKEFS_GUARD_INTERRUPTED;
    if (strncmp(mode, "wait:", 5) == 0) {
        long ms = strtol(mode + 5, NULL, 10);
        const char *verdict = strchr(mode + 5, ':');
        if (!test_guard_sleep(ms / 2))
            return FAKEFS_GUARD_INTERRUPTED;
        if (test_guard_rebind[0] != '\0') {
            char buf[2048];
            snprintf(buf, sizeof(buf), "%s", test_guard_rebind);
            char *eq = strchr(buf, '=');
            if (eq != NULL) {
                *eq = '\0';
                fakefs_bind_mount(buf, eq + 1, false);
            }
        }
        if (test_guard_unbind[0] != '\0')
            fakefs_bind_unmount(test_guard_unbind);
        if (test_guard_relink[0] != '\0') {
            char buf[2048];
            snprintf(buf, sizeof(buf), "%s", test_guard_relink);
            char *eq = strchr(buf, '=');
            if (eq != NULL) {
                *eq = '\0';
                unlink(buf);
                if (symlink(eq + 1, buf) < 0)
                    fprintf(stderr, "ISH_TEST_GUARD_RELINK: %s\n", strerror(errno));
            }
        }
        if (!test_guard_sleep(ms - ms / 2))
            return FAKEFS_GUARD_INTERRUPTED;
        if (verdict != NULL && strcmp(verdict, ":deny") == 0)
            return FAKEFS_GUARD_DENY;
        return FAKEFS_GUARD_PROCEED_WAITED | trash;
    }
    return FAKEFS_GUARD_DENY;
}

static void test_restat_install(void) {
    const char *v = getenv("ISH_TEST_TRASH_RESTAT");
    if (v == NULL)
        return;
    char buf[1200];
    snprintf(buf, sizeof(buf), "%s", v);
    char *eq = strchr(buf, '=');
    unsigned m = 0, u = 0, gid = 0;
    if (eq != NULL && sscanf(eq + 1, "%o:%u:%u", &m, &u, &gid) == 3) {
        *eq = '\0';
        int err = fakefs_guest_stat_restore(buf, m, u, gid);
        if (err < 0) fprintf(stderr, "ISH_TEST_TRASH_RESTAT: %d\n", err);
    }
}

static void test_guard_install(void) {
    const char *mode = getenv("ISH_TEST_GUARD");
    if (mode == NULL)
        return;
    snprintf(test_guard_mode, sizeof(test_guard_mode), "%s", mode);
    const char *v;
    if ((v = getenv("ISH_TEST_GUARD_ONLY")) != NULL) snprintf(test_guard_only, sizeof(test_guard_only), "%s", v);
    if ((v = getenv("ISH_TEST_GUARD_LOG")) != NULL) snprintf(test_guard_log, sizeof(test_guard_log), "%s", v);
    if ((v = getenv("ISH_TEST_GUARD_REBIND")) != NULL) snprintf(test_guard_rebind, sizeof(test_guard_rebind), "%s", v);
    if ((v = getenv("ISH_TEST_GUARD_UNBIND")) != NULL) snprintf(test_guard_unbind, sizeof(test_guard_unbind), "%s", v);
    if ((v = getenv("ISH_TEST_GUARD_RELINK")) != NULL) snprintf(test_guard_relink, sizeof(test_guard_relink), "%s", v);
    // ISH_TEST_GUARD_PLAIN=/guest/prefix: a plain-rootfs prefix that is guarded too.
    if ((v = getenv("ISH_TEST_GUARD_PLAIN")) != NULL) {
        static char plain[256];
        snprintf(plain, sizeof(plain), "%s", v);
        const char *list[1] = {plain};
        fakefs_set_guard_plain_prefixes(list, 1);
    }
    if ((v = getenv("ISH_TEST_TRASH")) != NULL) {
        snprintf(test_trash_dir, sizeof(test_trash_dir), "%s", v);
        if ((v = getenv("ISH_TEST_TRASH_MODE")) != NULL) snprintf(test_trash_mode, sizeof(test_trash_mode), "%s", v);
        fakefs_set_guard_commit_hook(test_commit_hook);
    }
    unsigned scope = FAKEFS_GUARD_SCOPE_BIND | FAKEFS_GUARD_SCOPE_ROUTED;
    if ((v = getenv("ISH_TEST_GUARD_SCOPE")) != NULL) scope = (unsigned) strtoul(v, NULL, 10);
    fakefs_set_guard_hook(test_guard_hook);
    fakefs_set_guard_scope(scope);
}
#ifdef _WIN32
void state_dump_init(void); // kernel/state_dump.c
#endif

#ifdef _WIN32
#include "kernel/serve.h"
#include "kernel/minis_guard.h"
#endif

int main(int argc, char *const argv[]) {
#ifdef _WIN32
    // --serve-proto: which ish.exe --serve protocol this one speaks.
    // --serve: one kernel for many commands, its control channel on stdin and
    // stdout (kernel/serve.c), which nothing else may then touch.
    char **args = malloc((argc + 1) * sizeof(*args));
    int nargs = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--serve-proto") == 0) {
            printf("serve-proto=1\n");
            return 0;
        }
        // --arch: what this ish.exe runs, without booting a kernel
        if (strcmp(argv[i], "--arch") == 0) {
            printf("guest_arch=%s host_arch=%s engine=%s\n", ish_guest_arch(), ish_host_arch(), ish_engine());
            return 0;
        }
        if (strcmp(argv[i], "--serve") == 0)
            ish_serve_mode = true;
        else
            args[nargs++] = argv[i];
    }
    args[nargs] = NULL;
    if (ish_serve_mode) {
        argc = nargs;
        argv = args;
        if (!px_serve_take_stdio()) {
            fprintf(stderr, "ish: --serve needs stdin and stdout\n");
            return 1;
        }
    }
    px_boot_mark("main");
    // The guest snapshot Minis asks for when a command looks stuck
    // (ISH_STATE_DIR; nothing at all without it).
    state_dump_init();
#endif
    ish_signpost_init();
#if defined(_WIN32) && defined(GUEST_X86_64)
    // VMs where the machine can: the VM gets made while ish starts
    // (asbestos/guest-x86_64/vm.c)
    extern void vm_prepare(void);
    vm_prepare();
#endif
    atexit(dump_pc_hist);
    { extern void dump_wx_stats(void); atexit(dump_wx_stats); }
    // Write watchpoint (diagnostic): ISH_WATCH_PAGE=<hex page addr> arms the
    // per-store page check in the write gadgets; ISH_WATCH_LO/HI narrow which
    // hits get recorded.
    {
        extern volatile addr_t g_watch_page_val;
        extern volatile addr_t g_watch_pages[2];
        extern volatile uint64_t g_watch_lo, g_watch_hi;
        const char *w = getenv("ISH_WATCH_PAGE");
        if (w) g_watch_page_val = g_watch_pages[0] = strtoull(w, NULL, 16) & ~0xfffULL;
        const char *w2 = getenv("ISH_WATCH_PAGE2");
        if (w2) g_watch_pages[1] = strtoull(w2, NULL, 16) & ~0xfffULL;
        const char *lo = getenv("ISH_WATCH_LO"), *hi = getenv("ISH_WATCH_HI");
        if (lo) g_watch_lo = strtoull(lo, NULL, 16);
        if (hi) g_watch_hi = strtoull(hi, NULL, 16);
        extern volatile uint64_t g_watch_lo2, g_watch_hi2;
        const char *lo2 = getenv("ISH_WATCH_LO2"), *hi2 = getenv("ISH_WATCH_HI2");
        if (lo2) g_watch_lo2 = strtoull(lo2, NULL, 16);
        if (hi2) g_watch_hi2 = strtoull(hi2, NULL, 16);
        extern volatile uint64_t g_watch_field;
        const char *fv = getenv("ISH_WATCH_FIELD");
        if (fv) g_watch_field = strtoull(fv, NULL, 16);
    }
    // Zero-perturbation host-side poller: ISH_POLL_ADDR=<hex> samples a guest
    // u32 in pid 1's address space every ~1ms and logs transitions. Unlike the
    // store watchpoint this doesn't slow guest stores at all, so it can't
    // scare a timing-sensitive race away.
    {
        const char *pa = getenv("ISH_POLL_ADDR");
        if (pa) {
            static uint64_t poll_addr;
            poll_addr = strtoull(pa, NULL, 16);
            pthread_t pt;
            void *poll_fn(void *arg);
            pthread_create(&pt, NULL, poll_fn, &poll_addr);
        }
    }

    // Transparent forwarding (fs/xnet.h), for tests and Minis for Windows,
    // which runs this program: the other apps configure it through the API.
    {
        const char *xc = getenv("ISH_XNET_CONFIG");
        if (xc != NULL && ish_xnet_follow_file(xc) < 0)
            fprintf(stderr, "ISH_XNET_CONFIG: cannot load %s\n", xc);
    }

    // Destination policy (fs/netpolicy.h), for tests: ISH_NETPOLICY_RULES=
    // <host file> of rules, one per line. The app pushes its table through
    // the API instead.
    {
        const char *np = getenv("ISH_NETPOLICY_RULES");
        if (np != NULL && ish_netpolicy_load_file(np) < 0)
            fprintf(stderr, "ISH_NETPOLICY_RULES: cannot load %s\n", np);
    }

    // Path-translate hook (fs/fake.h), for tests: ISH_TEST_PATH_HOOK=
    // <guest prefix>=<host dir> routes that guest subtree to the host dir
    // the way the app routes /var/minis/workspace per session, so fakefs's
    // hook-routed paths can be exercised from the CLI. Needs a -f rootfs.
    test_path_hook_install(getenv("ISH_TEST_PATH_HOOK"));

    // Microbench helper: on SIGTERM/SIGINT, dump stats then _exit. This
    // bypasses the normal halt_system path which doesn't trigger when
    // ish is killed externally during an infinite-loop guest workload.
    if (getenv("ISH_DUMP_ON_SIGTERM")) {
        struct sigaction sa = { .sa_handler = microbench_signal_dump };
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT,  &sa, NULL);
    }
#ifdef ISH_GADGET_PROFILE
    atexit(dump_gadget_profile);
#endif
    // Save host terminal settings so we can restore on exit
    if (isatty(STDIN_FILENO)) {
        if (tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
            saved_termios_valid = 1;
            atexit(restore_termios);
        }
    }

#ifndef _WIN32
    // printk writes to fd 666: stderr, or the file ISH_LOG_FILE names (as on
    // Windows), so a TUI on the terminal is not drawn over by kernel lines
    // such as NETDIAG.
    const char *log_file = getenv("ISH_LOG_FILE");
    int log_fd = log_file != NULL && *log_file != '\0' ?
        open(log_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644) : -1;
    dup2(log_fd >= 0 ? log_fd : STDERR_FILENO, 666);
    if (log_fd >= 0)
        close(log_fd);
#endif

    static char altstack[SIGSTKSZ];
    stack_t ss = {.ss_sp = altstack, .ss_size = SIGSTKSZ};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
#if ISH_MAC_OPT
    pmu_start();
#endif
#if defined(_WIN32) && defined(__aarch64__) && defined(GUEST_ARM64)
    px_fault_hook(guest_code_fault);
#endif
#ifndef _WIN32
    // Guest job control is emulated. A guest program that sets the terminal
    // mode with SIGTTOU blocked (node restoring stdin at exit) must not get
    // ish stopped when ish itself is not in the terminal's foreground group
    // (as under timeout(1)): with SIGTTOU ignored the host tcsetattr goes ahead.
    signal(SIGTTOU, SIG_IGN);
#endif
#ifdef _WIN32
    px_crash_init();
    px_prof_register();
    // A guest AF_UNIX socket with a path is a host one named
    // sock_tmp_prefix<pid>.<n>. "/tmp/ishsock" is C:\tmp, which Windows does
    // not have: every bind() failed and every connect() with it.
    {
        extern const char *sock_tmp_prefix;
        const char *tmp = getenv("TEMP");
        if (tmp == NULL)
            tmp = getenv("TMP");
        static char prefix[80];
        if (tmp != NULL && strlen(tmp) + sizeof("/ishsock") <= sizeof(prefix) - 24) {
            snprintf(prefix, sizeof(prefix), "%s/ishsock", tmp);
            sock_tmp_prefix = prefix;
        }
    }
#endif
    char envp[512] = {0};
    size_t p = 0;
    if (getenv("TERM"))
        p = envp_put(envp, sizeof(envp), p, "TERM", getenv("TERM"));
    p = envp_put(envp, sizeof(envp), p, "HOME", "/root");
    p = envp_put(envp, sizeof(envp), p, "PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    // [T-ish-cli-memory-governor] Put the CLI on the same memory governor the
    // iOS app uses, instead of leaving it on the legacy compile-time ledger.
    //
    // mm.h's contract: "Builds whose host never calls the setter (tests, Linux
    // CLI) never enter footprint mode and keep the legacy ledger cap
    // unchanged." That ceiling is ANON_MMAP_LIMIT_PAGES = 131072 pages, and the
    // ledger charges COMMITMENT — every page an mmap reserves, whether or not
    // it is ever touched. Node commits a multi-hundred-MB V8 cage at startup
    // while dirtying single-digit MB (measured on device: heapUsed 3.4 MB,
    // heapTotal 4.6 MB), so it books ~164k pages against a 131k ceiling and
    // dies with "Fatal process out of memory: NewArray" before running a line
    // of JS. Four node cases in the 266-package suite fail for exactly this
    // reason, and they fail on the CLI only — the app installs a real limit and
    // enters footprint mode, where admission is decided by measured physical
    // footprint rather than by modelled commitment.
    //
    // So feed the same two numbers here. On macOS there is no
    // os_proc_available_memory(); the equivalent honest pair is the host's
    // physical RAM as the ceiling and (ceiling - our own footprint) as the
    // headroom, which is what a CLI process actually has to play with.
    ish_cli_memory_governor_start();

    int err = xX_main_Xx(argc, argv, envp);
    if (err < 0) {
        fprintf(stderr, "xX_main_Xx: %s\n", strerror(-err));
        return err;
    }
    do_mount(&procfs, "proc", "/proc", "", 0);
    do_mount(&sysfs, "sysfs", "/sys", "", 0);
    do_mount(&devptsfs, "devpts", "/dev/pts", "mode=620,ptmxmode=666", 0);
    // Static bind mounts and the delete guard, for tests: both need the
    // fakefs root that xX_main_Xx just mounted.
    test_bind_install(getenv("ISH_TEST_BIND"), false);
    test_bind_install(getenv("ISH_TEST_BIND_RO"), true);
    test_guard_install();
    test_restat_install();
#ifdef _WIN32
    // Minis's own delete guard (kernel/minis_guard.c); a test guard wins.
    // Nothing is printed: ish.exe's stderr is the command's output.
    if (getenv("ISH_TEST_GUARD") == NULL)
        minis_guard_install();
    if (ish_serve_mode)
        serve_main();
#endif
    task_run_current();
}
