// A fault of the host's while guest code runs, given back to the guest. main.c
// does this in its own handler, but an app that has the kernel as a library has
// none, and would end with everything it runs.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // NSIG
#endif
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#if !defined(__APPLE__) && !defined(_WIN32)   // <signal.h> has it there
#include <ucontext.h>
#endif
#include "emu/cpu.h"
#include "asbestos/asbestos.h"
#include "asbestos/frame.h"
#include "asbestos/recover.h"
#include "kernel/calls.h"
#include "kernel/diag.h"
#include "kernel/sba.h"
#include "platform/host_context_aarch64.h"
#if defined(ISH_JIT) && defined(GUEST_ARM64)
#include "asbestos/guest-arm64/jit.h"
#endif

#if defined(__aarch64__) && defined(GUEST_ARM64) && defined(ENGINE_ASBESTOS) && !defined(_WIN32)
extern __thread volatile sig_atomic_t in_jit;
extern __thread volatile addr_t jit_saved_pc;
extern __thread void *volatile jit_frame;
extern __thread volatile uint64_t jit_last_host_fault, jit_last_x7, jit_last_x10;
extern __thread volatile int jit_crash_count;
extern void jit_crash_trampoline(void);
extern void jit_crash_trampoline_c(void);
extern void host_load32_at(void), host_same32_at(void), host_load32_lost(void);

bool cpu_recover_fault(siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    // An instruction is read (tlb_read_code, stream_verify)
    uintptr_t pc = host_ctx_aarch64_pc(uc);
    if (pc == (uintptr_t) host_load32_at || pc == (uintptr_t) host_same32_at) {
        host_ctx_aarch64_set_pc(uc, (uintptr_t) host_load32_lost);
        return true;
    }
#if defined(ISH_JIT) && ISH_SBA
    if (jit_fastmem_fault(uc)) {
        ish_diag_add(DIAG_HOST_FAULTS_FM, 1);
        return true;
    }
#endif
    struct fiber_frame *frame = jit_frame;
    if (!in_jit || frame == NULL)
        return false;
    void (*back)(void) = jit_crash_trampoline;
    if (frame->fault_stream != 0) {
        // In C that a gadget called, where x1 is anything. It holds nothing that has
        // to be given back when it touches guest memory, but only that faults like
        // this: a page that is gone, or is written to by a stale address.
        if (info->si_signo != SIGBUS)
            return false;
        host_ctx_aarch64_set_reg(uc, 1, (uintptr_t) &frame->cpu);
        back = jit_crash_trampoline_c;
    } else if (host_ctx_aarch64_reg(uc, 1) != (uintptr_t) &frame->cpu) {
        return false;
    }
#ifdef ISH_JIT
    else if (jit_is_native(pc)) {
        // Nothing but the start of the first block is known of the place. (An access
        // that native code makes by the TLB goes on in its gadget: jit_fastmem_fault.)
        jit_crash_sync(uc);
        host_ctx_aarch64_set_reg(uc, 28, 0);
        frame->cpu.pc = jit_saved_pc;
    }
#endif
    jit_last_host_fault = (uintptr_t) info->si_addr;
    jit_last_x7 = host_ctx_aarch64_reg(uc, 7);
    jit_last_x10 = host_ctx_aarch64_reg(uc, 10);
    jit_crash_count++;
    // A guess, which the TLB mends (asbestos.c, tlb_find_host_addr).
    frame->cpu.segfault_addr = (jit_last_x7 - jit_last_x10) & 0xffffffffffffull;
    frame->cpu.segfault_was_write = (host_ctx_aarch64_esr(uc) & 0x40) != 0;
    host_ctx_aarch64_set_sp(uc, frame->jit_exit_sp);
    host_ctx_aarch64_set_pc(uc, (uintptr_t) back);
    return true;
}
#elif !defined(ENGINE_DYNARMIC)   // dynarmic/engine.c
bool cpu_recover_fault(siginfo_t *UNUSED(info), void *UNUSED(context)) { return false; }
#endif

#if !defined(_WIN32) && !defined(PLATFORM_NT)
bool fault_go_on_at(void *context, void (*function)(void)) {
    ucontext_t *uc = context;
#if defined(__APPLE__) && defined(__aarch64__)
    uc->uc_mcontext->__ss.__pc = (uintptr_t) function;
#elif defined(__APPLE__) && defined(__x86_64__)
    uc->uc_mcontext->__ss.__rsp = ((uc->uc_mcontext->__ss.__rsp - 128) & ~(uint64_t) 15) - 8;
    uc->uc_mcontext->__ss.__rip = (uintptr_t) function;
#elif defined(__linux__) && defined(__aarch64__)
    uc->uc_mcontext.pc = (uintptr_t) function;
#elif defined(__linux__) && defined(__x86_64__)
    uc->uc_mcontext.gregs[REG_RSP] = ((uc->uc_mcontext.gregs[REG_RSP] - 128) & ~15ll) - 8;
    uc->uc_mcontext.gregs[REG_RIP] = (intptr_t) function;
#else
    (void) uc, (void) function;
    return false;
#endif
    return true;
}
#else
bool fault_go_on_at(void *context, void (*function)(void)) { (void) context, (void) function; return false; }
#endif

#ifndef _WIN32
static struct sigaction before[NSIG];

static void host_fault(int sig, siginfo_t *info, void *context) {
    int saved_errno = errno;
    ish_diag_add(DIAG_HOST_FAULTS, 1);
    bool ours = user_copy_fault(sig, info->si_addr, context) || cpu_recover_fault(info, context);
    errno = saved_errno;
    if (ours)
        return;
    // Not a guest's: whoever was here before (main.c, the app, a Java VM that
    // finds null pointers this way) knows what to do.
    if (before[sig].sa_flags & SA_SIGINFO)
        before[sig].sa_sigaction(sig, info, context);
    else if (before[sig].sa_handler != SIG_DFL && before[sig].sa_handler != SIG_IGN)
        before[sig].sa_handler(sig);
    else
        signal(sig, SIG_DFL);   // happens again, and ends the process
}

void cpu_catch_faults(int sig) {
    static atomic_flag done[NSIG];
    if (atomic_flag_test_and_set(&done[sig]))
        return;
    sigaction(sig, NULL, &before[sig]);
    struct sigaction action = {.sa_sigaction = host_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, NULL);
}
#else
void cpu_catch_faults(int UNUSED(sig)) {}   // main.c has a vectored handler
#endif
