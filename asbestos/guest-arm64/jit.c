// Native JIT for the ARM64 guest -- see jit.h. Built only with -Djit=true.

#if !defined(__aarch64__) || !(defined(__APPLE__) || defined(_WIN32) || defined(__linux__))
#error "the ARM64 JIT needs an arm64 host: Apple (MAP_JIT / dual mapping), Windows or Linux (dual mapping)"
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   // memfd_create, dladdr
#endif

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <fnmatch.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/ucontext.h>
#elif defined(__linux__)
// Linux: one memfd mapped twice, like iOS (platform/).
#include <dlfcn.h>
#include <fnmatch.h>
#include <ucontext.h>
#define TARGET_OS_OSX 0
#include "platform/platform.h"
#define sys_icache_invalidate platform_jit_flush
#else
// Windows: one pagefile section mapped twice (px_jit_map_dual), like iOS.
#define TARGET_OS_OSX 0
#define sys_icache_invalidate px_icache_flush
// '*' and '?' only: what AOT family patterns use
static int fnmatch(const char *p, const char *s, int flags) {
    (void) flags;
    for (; *p; p++, s++) {
        if (*p == '*') {
            for (const char *t = s;; t++) {
                if (fnmatch(p + 1, t, 0) == 0)
                    return 0;
                if (!*t)
                    return 1;
            }
        }
        if (!*s || (*p != '?' && *p != *s))
            return 1;
    }
    return *s ? 1 : 0;
}
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include "kernel/diag.h"
#include "util/macopt.h"
#include "asbestos/guest-arm64/reserved.h"
#include "asbestos/guest-arm64/jit.h"
#include "asbestos/guest-arm64/aot.h"
#include "asbestos/asbestos.h"
#include "emu/cpu.h"
#include "emu/arch/arm64/decode.h"
#include "emu/mmu.h"
#include "emu/tlb.h"
#include "kernel/fs.h"
#include "kernel/memory.h"
#include "kernel/sba.h"
#include "util/macopt.h"
#include "cpu-offsets.h"

extern void jit_fiber_ret(void) __asm("fiber_ret");
uint32_t guest_arm64_hwcap(void);   // crypto_helpers.c: what the host has (sdot/udot)
extern void jit_fiber_ret_chain(void) __asm("fiber_ret_chain");

// ---------------------------------------------------------------- options

static bool jit_on;       // ISH_JIT=0 turns the translator off
static bool link_off;     // ISH_JIT_LINK=0: no direct links between blocks
static bool loop_off;     // ISH_JIT_LOOP=0: no register promotion in self-loops
static bool simd_on;      // ISH_JIT_SIMD=0: leave SIMD/FP instructions to the gadgets
static bool pin_on;       // ISH_JIT_PIN=0: no guest registers pinned in host registers
static bool pic_on;       // ISH_JIT_PIC=1: position-independent code (see "PIC" below)
// gadget streams kept for later processes (jit_stream_get)
struct stream_entry;
#define STREAM_BUCKETS (1u << 16)
static struct stream_entry **stream_table;
static pthread_mutex_t stream_lock = PTHREAD_MUTEX_INITIALIZER;
static bool stream_on = true;         // ISH_JIT_STREAM=0 turns it off
#if defined(__APPLE__) && !TARGET_OS_OSX
static size_t stream_bytes, stream_cap = 32u << 20;    // a phone: 1 KB a block, node alone has 75k
#else
static size_t stream_bytes, stream_cap = 160u << 20;
#endif
static _Atomic uint64_t st_stream_hits, st_stream_kept, st_stream_stale;
struct stream_entry {
    struct stream_entry *next;
    int mod;
    uint64_t off;
    addr_t addr, end_addr;
    addr_t prof_pc, prof_target;
    unsigned nwords;           // of code[]
    unsigned patch;            // code[patch] holds the block's own address, 0: none
    unsigned jump_off[FIBER_LINKS]; // jump_ip[i] = &code[jump_off[i]], ~0u: none
    unsigned nunits;
    uint8_t gen_how;
    unsigned ncand;
    addr_t cand_pc[2], cand_target[2];
    struct jit_unit *units;    // nunits of them, after the words
    // the instruction words the block was made from, as runs of consecutive
    // addresses (one, or a few: a followed `b`), to check a hit against
    unsigned nruns;
    struct stream_run { addr_t pc; unsigned n; } *runs;
    uint32_t *gwords;
    // its translation in the registry, once known (the hit installs it at
    // once: no key, no hash); NULL until then, and again after a region reset
    struct reg_entry *reg;
    uintptr_t code[];
};
// The block just taken from or put into the streams, for jit_block() to tie
// its translation to; set by jit_stream_get()/jit_stream_put(), cleared by
// jit_block(). In the thread's scratch (jit_scratch.hit): the units a
// compile works on are there too, so a caller with them has it at hand.
struct stream_hit {
    struct stream_entry *last;
    struct fiber_block *last_blk;
    struct reg_entry *reg;
    struct jit_ctx *ctx;
};
static struct stream_hit *stream_hit_of(struct jit_units *U);
static struct stream_hit *stream_hit_here(void);
static void stream_bind(const struct fiber_block *b, struct reg_entry *r) {
    struct stream_hit *h = stream_hit_here();
    if (h && h->last && h->last_blk == b)
        __atomic_store_n(&h->last->reg, r, __ATOMIC_RELEASE);
}
#if ISH_JIT_OPT
static bool sba_jit;      // ISH_SBA=0 turns off: memory accesses try the shadow window first (kernel/sba.h)
#if ISH_JIT_OPT
static bool direct_on;    // ISH_JIT_DIRECT=0 turns off: backward conditional branches go straight to their target
// fastmem: the guest flags live in NZCV for as long as native code runs (the
// cold entry loads them, the exit stub stores them) instead of being stored
// after every instruction that sets them. Nothing else in native code may
// touch NZCV then: the checks of the dispatch and the TLB lookup compare
// with eor / sub and branch on the register (ISH_JIT_LIVE_FLAGS=0 turns it off).
static bool live_flags;
// a block goes on past a forward conditional branch (gen_cond_end()): its
// fall-through is translated in the same segment, no jump to the next block
static bool cont_on;
#endif
static bool fastmem;      // ISH_FASTMEM=0 turns off: the window's alias faults instead of the byte map checks
static _Atomic uint64_t st_poll_faults, st_poll_unset;
static bool prof_on;      // ISH_JIT_PROF=0: no edge profile, blocks go on at the fall-through only
static bool hoist_on;     // ISH_JIT_HOIST=0: window checks stay in the loop body
static bool fold_on;      // ISH_JIT_FOLD=0: no folded bases in loop blocks
static bool poll_on;      // ISH_JIT_POLL=0 turns off: back edges read the thread's poll page instead of counting (jit_poll_*)
#else
// Without ISH_OPT (iOS) there is no fastmem: native code always counts its
// back edges, and the poll-page paths below are never taken.
static const bool poll_on = false;
static _Atomic uint64_t st_poll_faults, st_poll_unset;   // stay 0; ISH_JIT_STATS prints them
#endif
// The edge profile is read outside ISH_OPT too; without it edge_tab stays NULL
// (only the ISH_OPT start-up allocates it), so those paths return at once.
#define EDGE_BITS 16
#define EDGE_N (1u << EDGE_BITS)
static struct { _Atomic uint64_t pc; _Atomic uint32_t taken, fall; } *edge_tab;
// Outside the ISH_OPT block above: gen.c calls it in every JIT build.
bool jit_cont_enabled(void) {
#if ISH_JIT_OPT
    return cont_on;
#else
    return false;
#endif
}
// ISH_JIT_HOT=<n>: translate a block when it runs the n-th time (1: at once).
// Windows waits: start-up code that runs a few times costs more to translate
// there (code faulted in through two views, a system call per icache flush).
// Linux too: 300 fork+exec of /bin/true take 357 ms instead of 530, with
// CoreMark unchanged (15.1k against 15.0k).
// iOS too: with 1 the 120 MB region filled in one round of shell tests, with
// 16 that round used about 60 MB (OpenMinis group report, iOS 27.3).
#if defined(_WIN32) || defined(__linux__) || (defined(__APPLE__) && !TARGET_OS_OSX)
static unsigned hot_after = 16;
#else
static unsigned hot_after = 1;
#endif
static bool aot_only;     // ISH_JIT_AOT_ONLY=1: install AOT translations, translate nothing
                          // (what a build without the JIT would run)

static bool env_off(const char *name) {
    const char *v = getenv(name);
    return v && (!strcmp(v, "0") || !strcmp(v, "off"));
}

// ---------------------------------------------------------------- stats

static _Atomic uint64_t st_blocks, st_segments, st_units, st_bytes, st_ticks;

// Timings summed over every block: jit_ticks() reads the counter without the
// barrier mach_absolute_time() has, which would wait for the cache misses of the
// lookup just before it (about as long as the lookup).
static inline uint64_t jit_ticks(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static double jit_ticks_ms(uint64_t ticks) {
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz ? (double) ticks * 1e3 / (double) hz : 0;
}
static _Atomic uint64_t st_unsupported_insns, st_fail_regs;
static _Atomic uint64_t st_block_ends, st_block_end_fail, st_links, st_loops, st_cont, st_inv, st_hoist, st_folded;
#if ISH_JIT_OPT
static _Atomic uint64_t st_cond_links;   // conditional branches linked straight to their target (link_cond())
#endif
static _Atomic uint64_t st_shared, st_aot, st_aot_moved, st_aot_busy, st_aot_fixed;
static _Atomic uint64_t st_deferred;   // blocks whose translation waited to get hot (jit_block_heat)
static _Atomic uint64_t st_find_ticks;   // jit_ticks() spent in aot_lookup()

// ---------------------------------------------------------------- code region
//
// One region, bump-allocated and never freed; branches between native code
// and to the exit stub stay within +-128MB. Every write goes through
// install_code() / patch_insn(), so the code is only ever written through
// `region + rw_delta`:
// - MAP_JIT (macOS): rw_delta = 0 and the thread toggles the region between
//   writable and executable (pthread_jit_write_protect_np).
// - Dual mapping (iOS, or ISH_JIT_DUALMAP=1 on macOS): a second, writable
//   view of the same pages; the executable view is never writable.

#define REGION_SIZE (120u << 20)
static uint8_t *region;   // executable view
static intptr_t rw_delta; // writable view - executable view
static bool dual_map;
static _Atomic size_t region_used;
static _Atomic bool region_full;   // an allocation failed: what came after runs as gadgets

#if defined(__APPLE__) && !TARGET_OS_OSX && !defined(ISH_JIT_NO_EMIT)
// ---------------------------------------------------------------- iOS 26+: a region the debugger prepares
//
// [FEAT-261213-04] On devices with TXM (A15 and later, iOS 26 and later) a
// debugger attached at launch is no longer enough: an executable mapping the
// app makes itself is killed the first time it runs. The executable view
// must be the original mapping and be prepared by the debugger, and only then
// may the writable alias be made. The handshake is the StikDebug "universal"
// protocol (StikJIT INTEGRATION.md): brk #0xf00d with x16 = 1 prepares
// x0/x1 (the address comes back in x0), x16 = 0 detaches. It must happen
// early in the launch (jit_prepare_debugger_region(), from the app), before
// the other runtimes start sending signals: every signal stops a traced
// process and the enabler's script gives up. map_dual() then takes this
// region instead of making one. The same order SwiptermKit uses
// (VMM/cpu/cpu_jit_memory.c); verified on an iPhone 17 Pro, iOS 27.3, by a
// patched 1.17 build (OpenMinis group, 2026-12-12).
#include <setjmp.h>
#include <signal.h>

#define JIT26_BRK 0xD43E01A0u   // brk #0xf00d
static uint8_t *prep_rx, *prep_rw;
static const char *prep_note = "not tried";

__attribute__((naked, noinline)) static void *jit26_prepare(__attribute__((unused)) void *address,
                                                          __attribute__((unused)) size_t length) {
    __asm__("mov x16, #1\n"
            "brk #0xf00d\n"
            "ret\n");
}

__attribute__((naked, noinline)) static void jit26_detach(void) {
    __asm__("mov x16, #0\n"
            "brk #0xf00d\n"
            "ret\n");
}

// No debugger took the trap (it detached already, or none was there): step
// over it with x0 = 0, which reads as "not prepared". Any other SIGTRAP is
// not ours: the default action again, and the trap repeats into it.
static void jit26_trap(int sig, siginfo_t *info, void *uc) {
    (void) info;
    arm_thread_state64_t *st = &((ucontext_t *) uc)->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t) arm_thread_state64_get_pc(*st);
    if (*(const uint32_t *) pc != JIT26_BRK) {
        struct sigaction dfl = {.sa_handler = SIG_DFL};
        sigaction(sig, &dfl, NULL);
        return;
    }
    st->__x[0] = 0;
    arm_thread_state64_set_pc_fptr(*st, (void *) (pc + 4));
}

static sigjmp_buf probe_jmp;
static void probe_fault(int sig) {
    siglongjmp(probe_jmp, sig);
}

// Write `mov w0, #0x5a17; ret` through the writable view and run it from the
// executable one. A spot check of the first and last page, not of every page.
static bool probe_page(uint8_t *rx, uint8_t *rw) {
    static const uint32_t stub[2] = {0x52800000u | (0x5A17u << 5), 0xD65F03C0u};
    memcpy(rw, stub, sizeof(stub));
    sys_icache_invalidate(rx, sizeof(stub));
    if (sigsetjmp(probe_jmp, 1))
        return false;
    return ((uint32_t (*)(void)) (void *) rx)() == 0x5A17;
}

static bool probe_region(uint8_t *rx, uint8_t *rw, size_t size) {
    static const int sigs[] = {SIGBUS, SIGSEGV, SIGILL, SIGTRAP};
    struct sigaction saved[4], act = {.sa_handler = probe_fault, .sa_flags = SA_NODEFER};
    for (int i = 0; i < 4; i++)
        sigaction(sigs[i], &act, &saved[i]);
    size_t last = size - 16384;
    bool ok = probe_page(rx, rw) && probe_page(rx + last, rw + last);
    for (int i = 0; i < 4; i++)
        sigaction(sigs[i], &saved[i], NULL);
    memset(rw, 0, 16);
    memset(rw + last, 0, 16);
    return ok;
}

// Call only with a debugger attached (CS_DEBUGGED and P_TRACED): a brk with
// nothing to take it is skipped by the handler, but a debugger that does not
// run a script for the protocol stops the app at it. Once, before the first
// guest block. Returns whether the region is ready; jit_prepare_note() says
// why not.
bool jit_prepare_debugger_region(void) {
    if (prep_rx)
        return true;
    mach_port_t task = mach_task_self();
    vm_address_t rx = 0, rw = 0;
    if (vm_allocate(task, &rx, REGION_SIZE, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        prep_note = "the code region could not be allocated";
        return false;
    }
    if (mprotect((void *) rx, REGION_SIZE, PROT_READ | PROT_EXEC) != 0) {
        prep_note = "the code region could not be made executable";
        vm_deallocate(task, rx, REGION_SIZE);
        return false;
    }
    struct sigaction saved, act = {.sa_sigaction = jit26_trap, .sa_flags = SA_SIGINFO};
    sigaction(SIGTRAP, &act, &saved);
    bool prepared = jit26_prepare((void *) rx, REGION_SIZE) == (void *) rx;
    bool aliased = false;
    if (prepared) {
        // The writable alias, before the detach (the protocol's order).
        vm_prot_t cur, max;
        aliased = vm_remap(task, &rw, REGION_SIZE, 0, VM_FLAGS_ANYWHERE, task, rx, false, &cur, &max,
                           VM_INHERIT_NONE) == KERN_SUCCESS
            && mprotect((void *) rw, REGION_SIZE, PROT_READ | PROT_WRITE) == 0;
    }
    jit26_detach();
    sigaction(SIGTRAP, &saved, NULL);
    if (!prepared || !aliased) {
        prep_note = !prepared ? "the JIT enabler did not prepare the code region (no script for the iOS 26 protocol)"
                              : "the writable view of the prepared region could not be made";
        if (rw)
            vm_deallocate(task, rw, REGION_SIZE);
        vm_deallocate(task, rx, REGION_SIZE);
        return false;
    }
    // Keep the pages resident, as the run verified on iOS 27.3 did.
    (void) mlock((void *) rw, REGION_SIZE);
    if (!probe_region((uint8_t *) rx, (uint8_t *) rw, REGION_SIZE)) {
        prep_note = "the prepared region did not run the test code";
        munlock((void *) rw, REGION_SIZE);
        vm_deallocate(task, rw, REGION_SIZE);
        vm_deallocate(task, rx, REGION_SIZE);
        return false;
    }
    prep_rx = (uint8_t *) rx;
    prep_rw = (uint8_t *) rw;
    prep_note = "prepared by the debugger";
    return true;
}

const char *jit_prepare_note(void) {
    return prep_note;
}
#endif

#ifndef ISH_JIT_NO_EMIT   // AOT-only builds never map executable memory
static bool map_dual(void) {
#ifdef _WIN32
    void *rw;
    void *rx = px_jit_map_dual(REGION_SIZE, &rw);
    if (rx == NULL)
        return false;
    region = rx;
    rw_delta = (intptr_t) rw - (intptr_t) rx;
    dual_map = true;
    return true;
#elif defined(__linux__)
    // Two views of one memory: written through one, run from the other (no page
    // is ever writable and executable, which some kernels refuse).
    void *rw, *rx;
    if (platform_jit_alloc(REGION_SIZE, &rw, &rx) < 0)
        return false;
    region = rx;
    rw_delta = (intptr_t) rw - (intptr_t) rx;
    dual_map = true;
    return true;
#else
#if !TARGET_OS_OSX
    if (prep_rx) {   // iOS 26+: the debugger prepared it at launch
        region = prep_rx;
        rw_delta = prep_rw - prep_rx;
        dual_map = true;
        return true;
    }
#endif
    void *rw = mmap(NULL, REGION_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rw == MAP_FAILED)
        return false;
    vm_address_t rx = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &rx, REGION_SIZE, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t) rw, false, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        munmap(rw, REGION_SIZE);
        return false;
    }
    if (mprotect((void *) rx, REGION_SIZE, PROT_READ | PROT_EXEC) != 0) {
        munmap((void *) rx, REGION_SIZE);
        munmap(rw, REGION_SIZE);
        return false;
    }
    region = (uint8_t *) rx;
    rw_delta = (intptr_t) rw - (intptr_t) rx;
    dual_map = true;
    return true;
#endif
}

// May this process run code it wrote? [FEAT-261207-02]
//
// On iOS an executable mapping can be created and then kill the whole app
// (SIGKILL, uncatchable) the first time it runs, when the kernel does not
// allow unsigned code. So the region is only mapped when that is known to be
// allowed, and the AOT images / gadgets run otherwise:
// - ISH_JIT_EMIT=1 - the app's go-ahead (its setting, and its OS-version
//   policy for the debugger route);
// - and either the `dynamic-codesigning` entitlement (TrollStore), or a
//   debugger attached before the first block (CS_DEBUGGED: SideStore,
//   StikDebug or Xcode on a development-signed build).
// macOS (MAP_JIT under the hardened runtime, or no hardened runtime) is
// unchanged.
static const char *emit_note = "not tried";

#if defined(__APPLE__) && !TARGET_OS_OSX
int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define JIT_CS_OPS_STATUS 0
#define JIT_CS_OPS_ENTITLEMENTS_BLOB 7
#define JIT_CS_OPS_DER_ENTITLEMENTS_BLOB 15
#define JIT_CS_DEBUGGED 0x10000000u

// The entitlement as a true boolean in the XML or DER blob the kernel holds.
static bool has_true_entitlement(unsigned int op, const char *name) {
    uint32_t head[2] = {0, 0};   // blob magic, total length (big-endian)
    csops(getpid(), op, head, sizeof(head));   // ERANGE, header filled
    uint32_t len = __builtin_bswap32(head[1]);
    if (len <= sizeof(head) || len > (1u << 20))
        return false;
    uint8_t *blob = malloc(len);
    if (!blob)
        return false;
    bool yes = false;
    if (csops(getpid(), op, blob, len) == 0) {
        size_t nlen = strlen(name);
        for (uint8_t *p = blob + 8; p + nlen <= blob + len && !yes; p++) {
            p = memmem(p, (size_t) (blob + len - p), name, nlen);
            if (!p)
                break;
            const uint8_t *after = p + nlen, *end = blob + len;
            if (op == JIT_CS_OPS_DER_ENTITLEMENTS_BLOB) {
                // UTF8String key, then BOOLEAN TRUE: 01 01 ff
                yes = end - after >= 3 && after[0] == 0x01 && after[1] == 0x01 && after[2] != 0;
            } else {
                // </key> then <true/> after any whitespace
                static const char key_end[] = "</key>";
                if (end - after < (ptrdiff_t) sizeof(key_end) - 1 || memcmp(after, key_end, sizeof(key_end) - 1))
                    continue;
                after += sizeof(key_end) - 1;
                while (after < end && (*after == ' ' || *after == '\n' || *after == '\t' || *after == '\r'))
                    after++;
                yes = end - after >= 7 && !memcmp(after, "<true/>", 7);
            }
        }
    }
    free(blob);
    return yes;
}
#endif

static bool jit_exec_permitted(void) {
#if TARGET_OS_OSX
    emit_note = "macOS";
    return true;
#elif defined(_WIN32)
    emit_note = "Windows";
    return true;
#elif defined(__linux__)
    emit_note = "Linux";
    return true;
#else
    const char *go = getenv("ISH_JIT_EMIT");
    if (!go || strcmp(go, "1")) {
        emit_note = "not requested by the app (ISH_JIT_EMIT)";
        return false;
    }
    if (prep_rx) {
        emit_note = "debugger attached, code region prepared at launch (iOS 26 protocol)";
        return true;
    }
    if (has_true_entitlement(JIT_CS_OPS_DER_ENTITLEMENTS_BLOB, "dynamic-codesigning")
        || has_true_entitlement(JIT_CS_OPS_ENTITLEMENTS_BLOB, "dynamic-codesigning")) {
        emit_note = "dynamic-codesigning entitlement";
        return true;
    }
    uint32_t flags = 0;
    if (csops(getpid(), JIT_CS_OPS_STATUS, &flags, sizeof(flags)) == 0 && (flags & JIT_CS_DEBUGGED)) {
        emit_note = "debugger attached (CS_DEBUGGED)";
        return true;
    }
    emit_note = "not permitted: no dynamic-codesigning and no debugger attached at launch";
    return false;
#endif
}

static bool map_jit(void) {
#if TARGET_OS_OSX
    // MAP_JIT memory is placed by the kernel (hints are ignored).
    void *p = mmap(NULL, REGION_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED)
        return false;
    region = p;
    return true;
#else
    return false;
#endif
}
#endif

#ifdef _WIN32
// The section is only reserved: commit it 1 MB at a time ahead of region_used.
#define REGION_COMMIT_STEP (1u << 20)
static size_t region_committed;
static pthread_mutex_t region_commit_lock = PTHREAD_MUTEX_INITIALIZER;
static bool region_commit(size_t end) {
    if (__atomic_load_n(&region_committed, __ATOMIC_ACQUIRE) >= end)
        return true;
    pthread_mutex_lock(&region_commit_lock);
    bool ok = true;
    while (ok && region_committed < end) {
        size_t step = REGION_SIZE - region_committed < REGION_COMMIT_STEP ? REGION_SIZE - region_committed : REGION_COMMIT_STEP;
        ok = px_jit_commit_dual(region + region_committed, region + region_committed + rw_delta, step);
        if (ok)
            __atomic_store_n(&region_committed, region_committed + step, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&region_commit_lock);
    return ok;
}
#endif

// Failed reservations must not consume space: what is smaller still fits, and
// region_used stays inside of the region, up to where jit_report() writes it.
#define REGION_NONE SIZE_MAX
static size_t region_reserve(size_t bytes, size_t limit) {
    if (bytes > limit)
        return REGION_NONE;
    size_t aligned = (bytes + 15) & ~(size_t) 15;
    size_t off = atomic_load_explicit(&region_used, memory_order_relaxed);
    for (;;) {
        if (off > limit || aligned > limit - off)
            return REGION_NONE;
        if (atomic_compare_exchange_weak(&region_used, &off, off + aligned))
            return off;
    }
}

#if ISH_JIT_FLUSH
static size_t region_start;           // what the stubs take, kept by a flush
static _Atomic bool flush_wanted;       // full: start over once no guest code runs
static _Atomic unsigned region_flushes;

static size_t region_limit = REGION_SIZE;   // ISH_JIT_REGION_MB: less, to test flushes

static uint8_t *region_alloc(size_t bytes) {
    size_t off = region_reserve(bytes, region_limit);
    if (off == REGION_NONE) {
        region_full = true;
        // A recording keeps pointers to what it recorded: no flush then.
        if (region_start && !getenv("ISH_JIT_RECORD"))
            flush_wanted = true;
        return NULL;
    }
    return region + off;
}

bool jit_flush_pending(void) {
    return atomic_load_explicit(&flush_wanted, memory_order_acquire);
}
#else
static uint8_t *region_alloc(size_t bytes) {
    size_t off = region_reserve(bytes, REGION_SIZE);
    if (off == REGION_NONE) {
        region_full = true;
        return NULL;
    }
#ifdef _WIN32
    if (!region_commit(off + bytes)) {
        region_full = true;   // out of commit (a job's memory limit): what comes after runs as gadgets
        return NULL;
    }
#endif
    return region + off;
}
#endif

// ISH_JIT_HOT=1 (the Mac default) translates a block the first time it runs:
// translating is cheap enough here that start-up code pays for itself, and
// waiting costs short-lived processes 10-15%. But a process that keeps being
// fed new code -- a compiler or a bundler, where every input file is a fresh
// set of blocks -- translates far more than it ever re-runs: it fills the code
// region, has it started over, and translates everything again. So once the
// region is a quarter full the threshold goes up and a block has to have run a
// few times. A process that never gets there is unaffected.
#define HOT_GROWN 16
#define HOT_GROW_AT 4          // raise the threshold once 1/HOT_GROW_AT of the region is used
static bool hot_grow = true;   // off when ISH_JIT_HOT says what to use

static unsigned hot_now(void) {
    if (!hot_grow || hot_after >= HOT_GROWN)
        return hot_after;
#if ISH_JIT_FLUSH
    size_t limit = region_limit;
#else
    size_t limit = REGION_SIZE;
#endif
    if (atomic_load_explicit(&region_used, memory_order_relaxed) > limit / HOT_GROW_AT)
        return HOT_GROWN;
    return hot_after;
}

// MAP_JIT W^X is per thread and only this thread's fiber runs its native
// code, so a thread stays writable across the compiles and links of one
// run-loop pass and turns executable again in jit_exec_ready(), right before
// fiber_enter.
#if TARGET_OS_OSX
static __thread bool jit_writable;
#endif

static void jit_write_begin(void) {
#if TARGET_OS_OSX
    if (dual_map || jit_writable)
        return;
    pthread_jit_write_protect_np(0);
    jit_writable = true;
#endif
}

void jit_exec_ready(void) {
#if TARGET_OS_OSX
    if (!jit_writable)
        return;
    pthread_jit_write_protect_np(1);
    jit_writable = false;
#endif
}

static void install_code(uint8_t *dst, const uint32_t *src, size_t n) {
    jit_write_begin();
    memcpy(dst + rw_delta, src, n * 4);
    sys_icache_invalidate(dst, n * 4);
    atomic_fetch_add_explicit(&st_bytes, n * 4, memory_order_relaxed);
}

// Unlinks also happen while the thread is running guest code (a guest store
// into a code page invalidates its blocks from inside a gadget's C call), so
// a patch leaves the thread's W^X state as it found it.
// native_entry relative to the code: the hot entry, or in PIC code the
// cross-module entry just before it.
static uintptr_t entry_off(void);

static void patch_insn(uint32_t *site, uint32_t insn) {
#if TARGET_OS_OSX
    bool was_writable = jit_writable;
#endif
    jit_write_begin();
    __atomic_store_n((uint32_t *) ((uint8_t *) site + rw_delta), insn, __ATOMIC_RELEASE);
    sys_icache_invalidate(site, 4);
#if TARGET_OS_OSX
    if (!was_writable)
        jit_exec_ready();
#endif
}

// ---------------------------------------------------------------- encoders

static inline int64_t sext(uint64_t v, int bits) { return (int64_t) (v << (64 - bits)) >> (64 - bits); }
static inline bool fits(int64_t v, int bits) { return v >= -(1LL << (bits - 1)) && v < (1LL << (bits - 1)); }

#define ENC_B(off) (0x14000000u | ((uint32_t) ((off) >> 2) & 0x3ffffff))
#define NOP 0xD503201Fu

#if ISH_JIT_OPT
static void jit_segment_installed(struct fiber_block *b, const struct jit_units *U, unsigned first,
                                  unsigned end, const uint8_t *code, unsigned words, const uint8_t *roles);
#else
static void jit_segment_installed(struct fiber_block *b, const struct jit_units *U, unsigned first,
                                  unsigned end, const uint8_t *code, unsigned words);
#endif

// ================================================================ native

#define G_SP 32
// The hottest guest registers live in fixed host registers across all native
// code (ISH_JIT_PIN=0 turns this off). Native code is entered "cold" from the
// gadget world (a prologue loads them) or "hot" from other native code (they
// are already in place: entry + 4*n_pinned); every exit to gadgets or the run
// loop stores them back first. Other guest registers are loaded on first use
// into the lazy pool and written through. x8-x12 are scratch, x28 = stream
// pointer at exits, x1 = cpu, x2 = tlb, x18 platform, x29/x30/sp untouched.
static int8_t pin_guest[] = {0, G_SP, 1, 2, 19, 3, 4, 21, 20, 22, 23, 30, 29, 24, 6, 5};
static const int8_t pin_host[]  = {19, 20, 21, 22, 23, 24, 25, 26, 27, 3, 4, 5, 6, 7, 13, 14};
static const uint8_t lazy_pool[] = {16, 17, 0};
#define H_CYC 15   // pinned mode: cpu->cycle lives in w15 between cold entry and exit
// Only the low 10 bits of the count mean anything (the run loop and the
// gadgets look at the timer and poke each time they wrap to 0). ISH_OPT keeps
// them at the top of w15, so a count is an add and a cbz and leaves the flags
// alone: it can sit in front of a conditional branch (emit_block_end()).
#if ISH_JIT_OPT
#define CYC_SHIFT 22
#else
#define CYC_SHIFT 0
#endif
#define SBA_REG 30 // shadow window base (kernel/sba.h) while native code runs
static const uint8_t pool_nopin[] = {0, 3, 4, 5, 6, 7, 13, 14, 15, 16, 17, 19, 20, 21, 22, 23, 24, 25, 26, 27};
static int n_pinned;               // 0 when pinning is off
static int prologue_words;          // cold-entry prologue length (hot entry offset)
static bool align_on;               // ISH_JIT_ALIGN=1: a nop in the prologue puts the hot entry on 16 bytes
// Shared stubs in the code region, reached with a plain `b` (an AOT image has
// its own copies, from the recording's header): what every block end would
// otherwise carry inline although it rarely runs (make_stubs()).
enum {
    STUB_EXIT,      // store the pinned registers; br x8
    STUB_GENERIC,   // x9 = &code[0] of a chained successor not linked to: enter it
    STUB_POKE,      // x9 = the same, the cycle count wrapped: through the run loop
    STUB_UNCH,      // x9 = an unchained slot, w10 = idx << LINK_BITS | jump_ip slot (LINK_NONE: none)
    NSTUBS
};
static uintptr_t stubs[NSTUBS];
static struct rec_seg *stub_rec[NSTUBS];
#define exit_stub stubs[STUB_EXIT]
static unsigned exit_stub_words;
static int8_t pin_of[33];          // guest -> host register, -1 if not pinned

static void pin_init(bool on) {
    n_pinned = on ? (int) sizeof(pin_guest) : 0;
    // load_pinned(); PIC adds x9 = &code[0] before it and the link entry
    // (x29 = x9 - code) as its last word
    // x9 = &code[0] (2 words), load_pinned(), cross-module entry (1 word)
#if ISH_JIT_OPT
    prologue_words = n_pinned + (n_pinned ? (poll_on ? 1 : 2) : 0) + (live_flags ? 2 : 0) + (sba_jit ? 1 : 0) + (pic_on ? 3 : 0);
    // Default on for the Mac build only: prologue_words is part of jit_abi(), so the
    // iOS layout (AOT images) stays as it is unless ISH_JIT_ALIGN=1 asks.
    align_on = ISH_MAC_OPT ? !env_off("ISH_JIT_ALIGN") : (getenv("ISH_JIT_ALIGN") && !env_off("ISH_JIT_ALIGN"));
    if (align_on)
        prologue_words += (4 - prologue_words % 4) % 4;   // segments start 16-aligned: so does the hot entry then
#else
    prologue_words = n_pinned + (n_pinned ? 1 : 0) + (pic_on ? 3 : 0);
#endif
    // ISH_JIT_PINSWAP=1 (experiment): x26 and x27 take the two last places (x6, x5).
    // V8's root and cage-base registers and Python's hot callee-saved ones were
    // the top lazy-register traffic; this measures what pinning them is worth.
    if (getenv("ISH_JIT_PINSWAP") && !env_off("ISH_JIT_PINSWAP")) {
        pin_guest[sizeof(pin_guest) - 2] = 26;
        pin_guest[sizeof(pin_guest) - 1] = 27;
    }
    memset(pin_of, -1, sizeof(pin_of));
    for (int i = 0; i < n_pinned; i++)
        pin_of[pin_guest[i]] = pin_host[i];
}
enum { T_P = 8, T_A = 9, T_I = 10, T_E = 11, T_Q = 12 };

enum { REL_SYM, REL_EXIT };

// A recorded segment (ISH_JIT_RECORD): the code as emitted, before links are
// patched in, and what an exporter needs to place it elsewhere.
struct rec_seg {
    unsigned nwords, nrel;
    uint32_t *words;
    struct rel *rel;
    int link_at[FIBER_LINKS];   // direct-link branch per jump_ip slot, -1 none
    bool loop;             // self-loop block: promoted registers in [loop_head, body_end)
    int loop_head, body_end;
    uint8_t npromo;
    int8_t promo_g[8], donor_g[8], promo_h[8];
};

struct em {
    struct fiber_block *b; // block being translated
    unsigned idx;          // PIC: the translation's index in its module context
    uint64_t base;         // PIC: guest address the module's constants are relative to
    uint32_t buf[8192];
    unsigned n;
#if ISH_JIT_OPT
    // What each word is for (ISH_JIT_MAP writes it out for profiles): ROLE_*
    uint8_t role[8192];
    uint8_t cur_role;
#endif
    int8_t host[33];
    uint8_t npool;
    int8_t owner[32];      // host register -> guest register (lazy pool), -1 free
    uint32_t locked;       // host registers used by the instruction being emitted
    uint8_t victim;        // round-robin eviction cursor
    // bailout / exit sites: branch at buf[at] must go to the stub for stream position spos
    struct { unsigned at; unsigned spos; uint8_t kind, stub; uintptr_t abs; } fix[1024];
    unsigned nfix;
#if ISH_JIT_OPT
    // Shadow window accesses (tlb_lookup()): the TLB lookup each falls back
    // to, emitted after the body (finish_native()) and branching back.
    // own: the slow path does the access itself (acc, on x9) and goes back
    // past the folded one; chk: the register the checks looked at; flags:
    // NZCV held the guest flags there, which the slow path's compare clobbers
    struct { unsigned at[3], back, spos; uint8_t nat, bytes; bool write, own, flags; int8_t chk; uint32_t acc, addr, addr2; } oop[512];
    // fastmem: guest registers (bit g) a check found below SBA_SPAN, not written since
    uint64_t chk;
    unsigned noop;
    // fastmem: each access and where its slow path starts (fm_shadow)
    struct { unsigned acc, slow; } fm[512];
    unsigned nfm;
    // each lookup in the TLB, and its unit: a fault of the access after it goes on in
    // that one's gadget (fm_record())
    struct { unsigned at, spos; } look[512];
    unsigned nlook;
#endif
    bool fail;
    bool hflags;   // host NZCV currently equals the guest flags
    int link_at[FIBER_LINKS];   // buffer index of the patchable direct-link nop per jump_ip slot
    // conditional branches the block went on past (gen_cond_end()): their
    // taken edges, chained after the body (emit_mid_edges())
    // A conditional branch the block went on past: the taken edge is chained
    // after the body (emit_mid_edges()). direct: a backward branch with the
    // checks before it (d_unch, d_undo as in emit_block_end()); self: to this
    // block's own loop head; promoted: emitted with the loop's registers promoted
    struct { unsigned at, d_unch, d_undo; int8_t link; bool fwd, direct, self, promoted; } mid[4];
    unsigned nmid;
    // Polls (poll_on): the `ldr wzr, [x15]` at acc faults into the code at slow
    struct { unsigned acc, slow; } poll[64];
    unsigned npoll;
    bool promoted;         // the code being emitted runs with the promoted registers in place
    bool seg_start;        // this segment begins at the block's first unit (loop_head is the block's start)
    unsigned promo_end;    // code position of the first unit after the promoted region
    // Relocations of the segment being emitted (PIC): host symbols
    // materialized with movz/movk, and the branch to the exit stub.
    struct rel { unsigned at; uint8_t kind; uintptr_t val; } rel[512];
    unsigned nrel;
    bool record;           // keep a copy of every installed segment (ISH_JIT_RECORD)
    struct rec_seg *last_rec;
    // segments of the current block installed so far (translation registry)
    unsigned ninst;
    struct { unsigned pos; uint8_t *code; struct rec_seg *rec; } inst[256];
    bool chain_fwd;        // the block-end edge being emitted goes to a higher address
    int8_t pin[33];        // guest -> host for this segment: pin_of plus loop promotions
    uint16_t uses[33];     // hreg() requests per guest register (loop planning)
    // Self-loop block: guest registers the loop body uses but that are not
    // pinned borrow the host registers of pinned ones it does not use. The hot
    // entry swaps them in (store donor, load promoted); the back edge branches
    // to loop_head with them still in place; every exit swaps them back.
    bool loop;
    uint8_t npromo;
    int8_t promo_g[8], donor_g[8], promo_h[8];
    // promo_g[i] < 0: a fold -- promo_h[i] = x30 + guest register fold_base[i]
    // (a base the loop body never writes): its accesses need no address add.
    int8_t fold_base[8];
    int8_t fold_of[33];    // guest base -> its fold's host register, -1 none
    uint64_t foldok;       // fold_of[] entries still valid (the base unwritten since the loop head)
    int loop_head, body_end;
    // The host's V_D still is guest vector register vlast if nothing was
    // emitted since vlast_at: the next instruction reads it there, and not from
    // memory, where it was stored a moment ago (vload(), vresult()).
    unsigned vlast_at;
    int8_t vlast;
};

static void put(struct em *e, uint32_t x) {
    if (e->n >= sizeof(e->buf) / 4) { e->fail = true; return; }
#if ISH_JIT_OPT
    e->role[e->n] = e->cur_role;
#endif
    e->buf[e->n++] = x;
}

// Word roles, for attributing profile samples (see cm_segment()).
enum {
    ROLE_GUEST = 'g',     // the guest instructions themselves
    ROLE_TLB = 't',       // inline TLB lookup of a load / store
    ROLE_SBA = 's',       // shadow window check before it (kernel/sba.h)
    ROLE_REG = 'r',       // loads and write-backs of unpinned guest registers
    ROLE_ENTRY = 'p',     // cold-entry prologue
    ROLE_END = 'd',       // block end: chaining to a direct successor, cycle count
    ROLE_RET = 'R',       // block end: ret through the return cache
    ROLE_IND = 'I',       // block end: br / blr through the block cache
    ROLE_SLOW = 'x',      // bail-out stubs back to the gadgets
};
static inline uint8_t set_role(struct em *e, uint8_t r) {
#if ISH_JIT_OPT
    uint8_t old = e->cur_role;
    e->cur_role = r;
    return old;
#else
    (void) e; (void) r;   // not kept on iOS (util/macopt.h)
    return 0;
#endif
}

static unsigned greg_off(int g) {
    return g == G_SP ? offsetof(struct cpu_state, sp) : offsetof(struct cpu_state, regs) + 8 * g;
}

// host register holding guest register g (0..30 or G_SP), loading it on first
// use. Lazy registers are written through, so when the pool is full a mapping
// not used by the current instruction can simply be dropped.
static int hreg(struct em *e, int g) {
    if (e->uses[g] < 0xffff) e->uses[g]++;
    if (e->pin[g] >= 0)
        return e->pin[g];
    if (e->host[g] >= 0) {
        e->locked |= 1u << e->host[g];
        return e->host[g];
    }
    const uint8_t *pool = n_pinned ? lazy_pool : pool_nopin;
    unsigned npool = n_pinned ? sizeof(lazy_pool) : sizeof(pool_nopin);
    int h = -1;
    if (e->npool < npool) {
        h = pool[e->npool++];
    } else {
        for (unsigned tries = 0; tries < npool; tries++) {
            int cand = pool[e->victim++ % npool];
            if (!(e->locked & (1u << cand))) { h = cand; break; }
        }
        if (h < 0) {
            e->fail = true;
            atomic_fetch_add_explicit(&st_fail_regs, 1, memory_order_relaxed);
            return 0;
        }
        if (e->owner[h] >= 0)
            e->host[e->owner[h]] = -1;
    }
    e->host[g] = (int8_t) h;
    e->owner[h] = (int8_t) g;
    e->locked |= 1u << h;
    uint8_t r = set_role(e, ROLE_REG);
    put(e, 0xF9400000u | ((greg_off(g) / 8) << 10) | (1u << 5) | (uint32_t) h);  // ldr xh, [x1, #off]
    set_role(e, r);
    return h;
}

static void writeback(struct em *e, int g) {
    if (e->pin[g] >= 0)
        return;   // pinned: stored at exits
    uint8_t r = set_role(e, ROLE_REG);
    put(e, 0xF9000000u | ((greg_off(g) / 8) << 10) | (1u << 5) | (uint32_t) e->host[g]);  // str xh, [x1, #off]
    set_role(e, r);
}

static void load_pinned(struct em *e) {
    for (int i = 0; i < n_pinned; i++)
        put(e, 0xF9400000u | ((greg_off(pin_guest[i]) / 8) << 10) | (1u << 5) | (uint32_t) pin_host[i]);
    if (n_pinned && poll_on) {
        put(e, 0xF9400000u | ((CPU_poll_page / 8) << 10) | (1u << 5) | H_CYC);   // ldr x15, [x1, #poll_page]
    } else if (n_pinned) {
        put(e, 0xB9400000u | ((CPU_cycle / 4) << 10) | (1u << 5) | H_CYC);   // ldr w15, [x1, #cycle]
#if ISH_JIT_OPT
        put(e, 0x530A25EFu);                                                 // lsl w15, w15, #22
#endif
    }
#if ISH_JIT_OPT
    if (live_flags) {
        put(e, 0xB9400000u | ((offsetof(struct cpu_state, nzcv) / 4) << 10) | (1u << 5) | T_Q);   // ldr w12, [x1, #nzcv]
        put(e, 0xD51B4200u | T_Q);                                                                // msr nzcv, x12
    }
    if (sba_jit) {
        // x30 = the shadow window (kernel/sba.h) for as long as native code runs
        int off = (int) (fastmem ? offsetof(struct tlb, sba_xbase) : offsetof(struct tlb, sba_base)) -
                  (int) offsetof(struct tlb, entries);
        put(e, 0xF8400000u | ((uint32_t) (off & 0x1ff) << 12) | (2u << 5) | SBA_REG);   // ldur x30, [x2, #sba_base or sba_xbase]
    }
#endif
}

// loop block: promoted registers <-> canonical pinned state
static void emit_promote(struct em *e) {
    for (unsigned i = 0; i < e->npromo; i++) {
        put(e, 0xF9000000u | ((greg_off(e->donor_g[i]) / 8) << 10) | (1u << 5) | (uint32_t) e->promo_h[i]);
        if (e->promo_g[i] >= 0)
            put(e, 0xF9400000u | ((greg_off(e->promo_g[i]) / 8) << 10) | (1u << 5) | (uint32_t) e->promo_h[i]);
        else   // fold: x30 + the base (pinned, or promoted above)
            put(e, 0x8B000000u | (uint32_t) e->pin[e->fold_base[i]] << 16 | (SBA_REG << 5) | (uint32_t) e->promo_h[i]);
    }
}

// Count a cycle; returns the branch to patch to where the wrap goes (timer / poke).
#define POLL_AT 0x80000000u   // emit_count() handle of a poll: patch_here() sets where its fault goes
static unsigned emit_count(struct em *e) {
    if (poll_on) {
        // x15 = the thread's poll page: readable until a poke (jit_poll_disarm())
        if (e->npoll == sizeof(e->poll) / sizeof(e->poll[0])) { e->fail = true; return ~0u; }
        e->poll[e->npoll].acc = e->n;
        e->poll[e->npoll].slow = ~0u;
        put(e, 0xB94001FFu);                                           // ldr wzr, [x15]
        return POLL_AT | e->npoll++;
    }
#if ISH_JIT_OPT
    put(e, 0x115001EFu);                                           // add w15, w15, #1 << 22
    unsigned at = e->n; put(e, 0x3400000Fu);                       // cbz w15, wrapped
#else
    put(e, 0x110005EFu);                                           // add w15, w15, #1
    put(e, 0x720025FFu);                                           // tst w15, #0x3ff
    unsigned at = e->n; put(e, 0x54000000u);                       // b.eq wrapped
#endif
    return at;
}

static void emit_canon(struct em *e) {
    for (unsigned i = 0; i < e->npromo; i++) {
        if (e->promo_g[i] >= 0)
            put(e, 0xF9000000u | ((greg_off(e->promo_g[i]) / 8) << 10) | (1u << 5) | (uint32_t) e->promo_h[i]);
        put(e, 0xF9400000u | ((greg_off(e->donor_g[i]) / 8) << 10) | (1u << 5) | (uint32_t) e->promo_h[i]);
    }
}

static void mov_imm64(struct em *e, int rd, uint64_t v);

static uintptr_t entry_off(void) {
    return 4 * (uintptr_t) (prologue_words - (pic_on ? 1 : 0));
}

// Every host address baked into native code (blocks, code-stream slots, the
// code region, gadgets and fiber_ret) is emitted here, never as a plain
// immediate: this is the relocation point for exporting translations.
static void add_rel(struct em *e, uint8_t kind, uintptr_t val) {
    if (e->nrel == sizeof(e->rel) / sizeof(e->rel[0])) { e->fail = true; return; }
    e->rel[e->nrel].at = e->n;
    e->rel[e->nrel].kind = kind;
    e->rel[e->nrel].val = val;
    e->nrel++;
}

static void mov_host_ptr(struct em *e, int rd, const void *p) {
    uint64_t v = (uint64_t) (uintptr_t) p;
    if (!pic_on) {
        mov_imm64(e, rd, v);
        return;
    }
    // Always movz + 3 movk, so an exporter can put adrp/add in their place.
    add_rel(e, REL_SYM, (uintptr_t) p);
    put(e, 0xD2800000u | (uint32_t) (v & 0xffff) << 5 | (uint32_t) rd);
    for (int hw = 1; hw < 4; hw++)
        put(e, 0xF2800000u | (uint32_t) hw << 21 | (uint32_t) ((v >> (16 * hw)) & 0xffff) << 5 | (uint32_t) rd);
}

// ---- PIC (ISH_JIT_PIC=1)
//
// Native code that another process can run as is (AOT, or a translation
// reused by the registry below): nothing in it depends on where the guest
// module is mapped or where its fiber_blocks live, and nothing is patched
// after it is installed except direct links, whose target is also recorded as
// data next to the branch.
// - x29 holds the module context of this address space: the guest address the
//   module's constants are relative to, and per translation (ctx->slot[idx])
//   the fiber_block currently holding it and the guest address its constants
//   are relative to. It stays the same while
//   control moves between blocks of one module; a block pointer is loaded
//   from the context only where needed, so block transitions carry no chain
//   of dependent loads.
// - Every block has a cold entry (from the gadgets; prologue: x9 = &code[0],
//   load the pinned registers, then the cross-module entry
//   x29 = block->jit_ctx) and a hot entry right after it. native_entry is the
//   cross-module entry; code switching blocks with x9 = &code[0] enters there,
//   or at the hot entry when the successor's context is already in x29.
// - Guest addresses are the slot's base plus a constant: a module is mapped
//   at a page-aligned base, so pc, adr and adrp values differ from it by the
//   same amount in every process. The base is per translation so that an AOT
//   translation also serves a block whose bytes moved in another version of
//   the module: identical bytes keep every pc-relative distance, so the code
//   is right with base + the distance the block moved (aot_find_moved()).
// - Direct links need a check that the successor still runs the code the
//   branch goes to; jit_chain_ok() does it when the slot is chained, so the
//   branch itself is unconditional.
// What is left are link-time symbols (gadgets, fiber_ret, fiber_ret_chain,
// the exit stub and the code region), all emitted through mov_host_ptr() or
// the exit-stub branch.

#define FP 29
#define LINKS_RESET(e) do { for (int li_ = 0; li_ < FIBER_LINKS; li_++) (e)->link_at[li_] = -1; } while (0)
#define LINK_UNSET 1u   // literal of an unlinked direct link
static unsigned code_off(unsigned k) { return FIBER_BLOCK_code + 8 * k; }

// Per translation: what its code loads on the way (above x29, small offsets
// for the first indices)...
struct jit_slot {
    struct fiber_block *blk;    // the block holding the translation
    uint64_t base;              // guest address its constants are relative to
#if ISH_JIT_OPT
    uintptr_t mir[FIBER_LINKS]; // the block's jump_ip slots as they are (chained: the
                                // successor's &code[0]; else bit 63), kept in step by
                                // slot_set(), jit_link(), jit_unlink(), jit_chain_refused()
                                // and jit_block_free(): one load for a block end's check
#endif
};
// ... and what it rarely needs, below x29 (far[idx] at x29 - CTX_FAR * (idx + 1)).
struct jit_far {
    uint64_t dbase;             // what base is for the targets of its adr / adrp
    uintptr_t alt[FIBER_LINKS]; // per jump_ip slot: &code[0] of a successor the direct link
                                // cannot go to (jit_chain_refused()), 0 if none
    uint64_t pad;               // to 64 bytes (the unchained stub shifts the index)
};
struct jit_ctx {
    uint64_t base;              // the module mapping's (for the C side)
    struct jit_slot slot[];
};
#define CTX_BLK 8               // offsetof(struct jit_ctx, slot)
#define CTX_SLOT ((int) sizeof(struct jit_slot))   // 16; 64 with the mirrors
#define CTX_FAR ((int) sizeof(struct jit_far))     // 64
static_assert(CTX_SLOT == 16 || CTX_SLOT == 64, "CTX_SLOT is baked into the unchained stub");
static_assert(CTX_FAR == 64, "CTX_FAR is baked into the unchained stub");
#define LINK_BITS 3             // STUB_UNCH's w10: idx << LINK_BITS | link; LINK_NONE: no slot
#define LINK_NONE ((1u << LINK_BITS) - 1)
static_assert(FIBER_LINKS < LINK_NONE, "");
// fields native code and the gadgets read off `code` with a 9-bit offset
static_assert(FIBER_BLOCK_code - FIBER_BLOCK_addr <= 256, "addr is read off code with a 9-bit offset");
static_assert(FIBER_BLOCK_code - offsetof(struct fiber_block, native_entry) <= 256, "native_entry is read off code with a 9-bit offset");
static_assert(FIBER_BLOCK_code - offsetof(struct fiber_block, jit_ctx) <= 256, "jit_ctx is read off code with a 9-bit offset");
static_assert(FIBER_BLOCK_code - offsetof(struct fiber_block, is_jetsam) <= 256, "is_jetsam is read off code with a 9-bit offset");
// AOT images have the offsets of these two baked in as well, and jit_abi() does
// not hash them: moving either one (anything but together with native_entry,
// which it does hash) leaves the images in use and writing into whatever field
// took the place. Add them to jit_abi() when JIT_CODE_VERSION next changes.
static_assert(offsetof(struct fiber_block, native_entry) - offsetof(struct fiber_block, jit_heat) == 6, "AOT images count in jit_heat at this offset");
static_assert(offsetof(struct fiber_block, native_entry) - offsetof(struct fiber_block, is_jetsam) == 8, "AOT images read is_jetsam at this offset");

static inline struct jit_far *ctx_far(struct jit_ctx *ctx, unsigned idx) {
    return (struct jit_far *) ((char *) ctx - CTX_FAR * ((size_t) idx + 1));
}
#define CTX_MAX (1u << 19)      // translations per module (reserved address space)

// xd = xn +/- magnitude (any size; large values go through `scratch`)
static void add_imm(struct em *e, int rd, int rn, int64_t d, int scratch) {
    uint64_t m = d < 0 ? (uint64_t) -d : (uint64_t) d;
    uint32_t op = d < 0 ? 0xD1000000u : 0x91000000u;   // sub / add (immediate)
    if (m >= (1u << 24)) {
        mov_imm64(e, scratch, (uint64_t) d);
        put(e, 0x8B000000u | ((uint32_t) scratch << 16) | ((uint32_t) rn << 5) | (uint32_t) rd);   // add xd, xn, xs
        return;
    }
    if (m >> 12) {
        put(e, op | (1u << 22) | (uint32_t) (m >> 12) << 10 | ((uint32_t) rn << 5) | (uint32_t) rd);
        rn = rd;
    }
    if ((m & 0xfff) || rn != rd)
        put(e, op | (uint32_t) (m & 0xfff) << 10 | ((uint32_t) rn << 5) | (uint32_t) rd);
}

// xd = [x29 - off] (off a multiple of 8, < 2^24): a field of ctx_far()
static void ldr_far(struct em *e, int rd, unsigned off) {
    if (off <= 256) {
        put(e, 0xF8400000u | ((uint32_t) (-(int) off) & 0x1ff) << 12 | (FP << 5) | (uint32_t) rd);   // ldur xd, [x29, #-off]
        return;
    }
    unsigned r = (off + 4095) & ~4095u;
    if (r >> 24) {
        // [T-ish-far-large-index] past sub's 12-bit page count: a module's
        // translations from index 2^18 on (far tables of 64 bytes each). The
        // page count spilled into the opcode and the load read the wrong
        // word, so an adr/adrp target lost its base (recording chromium,
        // whose own code is far over 2^18 blocks, crashed with SIGSEGV).
        put(e, 0xD2800000u | (off & 0xffffu) << 5 | (uint32_t) rd);                              // movz xd, #off & 0xffff
        put(e, 0xF2A00000u | ((off >> 16) & 0xffffu) << 5 | (uint32_t) rd);                      // movk xd, #off >> 16, lsl #16
        put(e, 0xCB000000u | ((uint32_t) rd << 16) | (FP << 5) | (uint32_t) rd);                  // sub xd, x29, xd
        put(e, 0xF9400000u | ((uint32_t) rd << 5) | (uint32_t) rd);                               // ldr xd, [xd]
        return;
    }
    put(e, 0xD1400000u | (r >> 12) << 10 | (FP << 5) | (uint32_t) rd);                          // sub xd, x29, #r, lsl #12
    put(e, 0xF9400000u | ((r - off) / 8) << 10 | ((uint32_t) rd << 5) | (uint32_t) rd);          // ldr xd, [xd, #r - off]
}
static unsigned far_off(unsigned idx, unsigned field) { return CTX_FAR * (idx + 1) - field; }

// xd = [xn + off] (off a multiple of 8, < 2^24)
static void ldr_off(struct em *e, int rd, int rn, unsigned off) {
    if (off >> 24) {
        mov_imm64(e, rd, off);
        put(e, 0x8B000000u | ((uint32_t) rd << 16) | ((uint32_t) rn << 5) | (uint32_t) rd);   // add xd, xn, xd
        put(e, 0xF9400000u | ((uint32_t) rd << 5) | (uint32_t) rd);                            // ldr xd, [xd]
        return;
    }
    if (off >> 15) {
        put(e, 0x91400000u | (off >> 12) << 10 | ((uint32_t) rn << 5) | (uint32_t) rd);   // add xd, xn, #off>>12, lsl #12
        rn = rd;
        off &= 0xfff;
    }
    put(e, 0xF9400000u | (off / 8) << 10 | ((uint32_t) rn << 5) | (uint32_t) rd);      // ldr xd, [xn, #off]
}

// PIC: xd = the block (ctx->slot[idx].blk)
static void ldr_ctx_block(struct em *e, int rd) {
    ldr_off(e, rd, FP, CTX_BLK + CTX_SLOT * e->idx);
}
#if ISH_JIT_OPT
// PIC: xd = the block's jump_ip[link] slot, from its mirror in the context
static void ldr_mir(struct em *e, int rd, int link) {
    ldr_off(e, rd, FP, CTX_BLK + CTX_SLOT * e->idx + (unsigned) offsetof(struct jit_slot, mir) + 8u * (unsigned) link);
}
#endif

// xd = (uintptr_t) b + off
static void mov_block_addr(struct em *e, int rd, unsigned off) {
    if (pic_on) {
        ldr_ctx_block(e, rd);
        add_imm(e, rd, rd, off, rd);
    } else {
        mov_imm64(e, rd, (uint64_t) (uintptr_t) e->b + off);
    }
}

// xd = *(uint64_t *) ((char *) b + off)
static void ldr_block(struct em *e, int rd, unsigned off) {
    if (pic_on) {
        ldr_ctx_block(e, rd);
        ldr_off(e, rd, rd, off);
        return;
    }
    mov_block_addr(e, rd, off);
    put(e, 0xF9400000u | ((uint32_t) rd << 5) | (uint32_t) rd);             // ldr xd, [xd]
}

// xd = guest address v
static void mov_guest(struct em *e, int rd, uint64_t v, int scratch) {
    if (!pic_on) {
        mov_imm64(e, rd, v);
        return;
    }
    ldr_off(e, rd, FP, CTX_BLK + CTX_SLOT * e->idx + 8);                    // ldr xd, [slot.base]
    add_imm(e, rd, rd, (int64_t) (v - e->base), scratch);
}

// xd = guest address v, the target of an adr / adrp. Relative to the slot's
// dbase: in another version of the module the data a block refers to may
// have moved by another distance than the block (aot_find_moved()).
static void mov_guest_ref(struct em *e, int rd, uint64_t v, int scratch) {
    if (!pic_on) {
        mov_imm64(e, rd, v);
        return;
    }
    ldr_far(e, rd, far_off(e->idx, offsetof(struct jit_far, dbase)));      // xd = far.dbase
    add_imm(e, rd, rd, (int64_t) (v - e->base), scratch);
}

// PIC: continue in another block's native code. x9 = its &code[0], x8 = its
// native_entry (cross-module entry). Within the module x29 stays as it is and
// the hot entry is used, so nothing after the branch waits for a load.
// ISH_JIT_XENTRY=1: dispatch through the cross-module entry (br x8) without
// the inline context check. Three words less per indirect branch, but every
// block then starts with a load of x29 that its far constants and slot check
// wait for: Python ran 5-15% more cycles on 2% fewer instructions (ps40).
static bool xentry_on = false;
// Window accesses with an unsigned offset above 4095 (ldr x, [xn, #0x5800]:
// V8's isolate roots, big runtime structs): the base x11 = x30 + offset takes
// two adds instead of one, which still beats the TLB walk (16 words) the
// access went to when the offset did not fit an imm12. ISH_JIT_BIGIMM=0 turns
// it off (A/B).
static bool bigimm_on = true;
static void enter_native(struct em *e) {
    if (xentry_on) {
        // The cross-module entry's own `ldur x29` costs one word where the
        // check costs four, and runs ahead of the body: a block that needs x29
        // early (a slot or a far constant) waits for the load, the rest do not.
        put(e, 0xD61F0100u);                                                     // br x8
        return;
    }
    int co = (int) offsetof(struct fiber_block, jit_ctx) - FIBER_BLOCK_code;
    put(e, 0xF8400000u | ((uint32_t) (co & 0x1ff) << 12) | (9u << 5) | 10);  // ldur x10, [x9, #jit_ctx-code]
    put(e, 0xCA1D014Au);                                                     // eor x10, x10, x29
    put(e, 0xB500004Au);                                                     // cbnz x10, 1f
    put(e, 0x91001108u);                                                     // add x8, x8, #4 (hot entry)
    put(e, 0xD61F0100u);                                                     // 1: br x8
}

// Same, with xb = the block itself (x9 = &code[0] is only made on the
// cross-module path, which needs it): one word less on the hit path.
static void patch_here(struct em *e, unsigned at);
static void enter_native_blk(struct em *e, int xb) {
    if (xentry_on) {
        put(e, 0x91000000u | (FIBER_BLOCK_code << 10) | ((uint32_t) xb << 5) | 9);   // add x9, xb, #code
        put(e, 0xD61F0100u);                                                          // br x8
        return;
    }
    put(e, 0xF9400000u | ((offsetof(struct fiber_block, jit_ctx) / 8) << 10) | ((uint32_t) xb << 5) | 10);   // ldr x10, [xb, #jit_ctx]
    put(e, 0xCA1D014Au);                                                     // eor x10, x10, x29
    unsigned cross = e->n; put(e, 0xB500000Au);                              // cbnz x10, cross
    put(e, 0x91001108u);                                                     // add x8, x8, #4 (hot entry)
    put(e, 0xD61F0100u);                                                     // br x8
    patch_here(e, cross);
    put(e, 0x91000000u | (FIBER_BLOCK_code << 10) | ((uint32_t) xb << 5) | 9);   // add x9, xb, #code
    put(e, 0xD61F0100u);                                                     // br x8
}

// Shared exit stub: store the pinned guest registers, then br x8.
static void make_exit_stub(void) {
    uint32_t stub[40];
    unsigned n = 0;
    for (int i = 0; i < n_pinned; i++)
        stub[n++] = 0xF9000000u | ((greg_off(pin_guest[i]) / 8) << 10) | (1u << 5) | (uint32_t) pin_host[i];
    if (n_pinned && !poll_on) {
#if ISH_JIT_OPT
        stub[n++] = 0x53167DEFu;   // lsr w15, w15, #22
#endif
        stub[n++] = 0xB9000000u | ((CPU_cycle / 4) << 10) | (1u << 5) | H_CYC;   // str w15, [x1, #cycle]
    }
#if ISH_JIT_OPT
    if (live_flags) {
        stub[n++] = 0xD53B4200u | T_Q;                                                            // mrs x12, nzcv
        stub[n++] = 0xB9000000u | ((offsetof(struct cpu_state, nzcv) / 4) << 10) | (1u << 5) | T_Q;   // str w12, [x1, #nzcv]
    }
#endif
    stub[n++] = 0xD61F0100u;   // br x8
    uint8_t *dst = region_alloc(n * 4);
    install_code(dst, stub, n);
    exit_stub = (uintptr_t) dst;
    exit_stub_words = n;
}

// Leave native code for `target` (gadget, fiber_ret, ...): x8 = target, then
// the shared exit stub stores the pinned registers and branches to x8.
static void emit_to_stub(struct em *e, int id) {
    if (e->nfix == 1024) { e->fail = true; return; }
    e->fix[e->nfix].at = e->n; e->fix[e->nfix].spos = 0; e->fix[e->nfix].kind = 4;
    e->fix[e->nfix].stub = (uint8_t) id; e->fix[e->nfix].abs = stubs[id];
    e->nfix++;
    put(e, 0x14000000u);                                           // b stub (patched)
}

static void emit_exit_x8(struct em *e) {
    emit_to_stub(e, STUB_EXIT);
}

static void set_last_block(struct em *e, struct fiber_block *b) {
    if (pic_on)
        ldr_ctx_block(e, 8);
    else
        mov_imm64(e, 8, (uint64_t) (uintptr_t) b);
    put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);        // str x8, [x1, #last_block]
}

static void set_pc_const(struct em *e, uint64_t pc) {
    mov_guest(e, 11, pc, 12);
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
}

static void emit_exit(struct em *e, uintptr_t target) {
    mov_host_ptr(e, 8, (const void *) target);
    emit_exit_x8(e);
}

static void load_flags(struct em *e) {
    e->hflags = true;
#if ISH_JIT_OPT
    if (live_flags) return;   // NZCV has them
#endif
    put(e, 0xB9400000u | ((offsetof(struct cpu_state, nzcv) / 4) << 10) | (1u << 5) | T_P);  // ldr w8, [x1, #nzcv]
    put(e, 0xD51B4200u | T_P);                                                               // msr nzcv, x8
}

static void store_flags(struct em *e) {
#if ISH_JIT_OPT
    if (live_flags) return;   // NZCV keeps them
#endif
    put(e, 0xD53B4200u | T_P);                                                               // mrs x8, nzcv
    put(e, 0xB9000000u | ((offsetof(struct cpu_state, nzcv) / 4) << 10) | (1u << 5) | T_P);  // str w8, [x1, #nzcv]
}

static void mov_imm64(struct em *e, int rd, uint64_t v) {
    put(e, 0xD2800000u | (uint32_t) (v & 0xffff) << 5 | (uint32_t) rd);
    for (int hw = 1; hw < 4; hw++)
        if ((v >> (16 * hw)) & 0xffff)
            put(e, 0xF2800000u | (uint32_t) hw << 21 | (uint32_t) ((v >> (16 * hw)) & 0xffff) << 5 | (uint32_t) rd);
}

// Branch (kind 0 = b, 1 = b.ne, 2 = b.hi) to the stub that resumes the gadget
// stream at position spos.
static void branch_stub(struct em *e, unsigned spos, int kind) {
    if (e->nfix == 1024) { e->fail = true; return; }
    e->fix[e->nfix].at = e->n;
    e->fix[e->nfix].spos = spos;
    e->fix[e->nfix].kind = (uint8_t) kind;
    e->nfix++;
    put(e, 0);
}

// Field kinds for register remapping.
enum { F_NONE, F_ZR, F_SP };

// Remap the rd/rn/rm/ra fields of an instruction. rd_write: rd is written.
// rd_read: rd is also read (movk, bfm). Returns the host encoding.
static uint32_t remap(struct em *e, uint32_t x, int kd, int kn, int km, int ka, bool rd_read, int *wrote) {
    static const int shift[4] = {0, 5, 16, 10};
    const int kinds[4] = {kd, kn, km, ka};
    *wrote = -1;
    uint32_t out = x;
    for (int f = 3; f >= 0; f--) {   // sources first, destination last
        if (kinds[f] == F_NONE)
            continue;
        int r = (x >> shift[f]) & 31;
        int g;
        if (r == 31) {
            if (kinds[f] == F_ZR)
                continue;   // xzr stays xzr
            g = G_SP;
        } else {
            g = r;
        }
        if (f != 0 || rd_read)
            (void) hreg(e, g);
        int h = hreg(e, g);
        out = (out & ~(31u << shift[f])) | ((uint32_t) h << shift[f]);
        if (f == 0)
            *wrote = g;
    }
    return out;
}

// Inline TLB lookup for guest address in T_A (bytes = access size); leaves
// the host address in T_A. Branches to the unit's stub on a miss or crossing.
#if ISH_JIT_OPT
static void patch_here(struct em *e, unsigned at);
static void emit_mid_edges(struct em *e, struct fiber_block *b);
static void direct_to(struct em *e, unsigned at, int link, bool self);
#define TLB_LOOKUP_INLINE tlb_lookup_inline
#else
#define TLB_LOOKUP_INLINE tlb_lookup
#endif

// Inline TLB lookup for guest address in T_A (bytes = access size); leaves
// the host address in T_A. Branches to the unit's stub on a miss or crossing.
static void TLB_LOOKUP_INLINE(struct em *e, unsigned bytes, bool write, unsigned spos) {
#if ISH_JIT_OPT
    if (!live_flags)
#endif
    e->hflags = false;   // the checks below use cmp
    uint8_t role = set_role(e, ROLE_TLB);
    put(e, 0x9240BC00u | (T_A << 5) | T_A);                    // and x9, x9, #0xffffffffffff
    put(e, 0xD34C6000u | (T_A << 5) | T_I);                    // ubfx x10, x9, #12, #13
    put(e, 0xCA400000u | (T_A << 16) | (25u << 10) | (T_I << 5) | T_I);  // eor x10, x10, x9, lsr #25
    put(e, 0x12003000u | (T_I << 5) | T_I);                    // and w10, w10, #0x1fff
    put(e, 0x8B000000u | (T_I << 16) | (5u << 10) | (2u << 5) | T_I);    // add x10, x2, x10, lsl #5
    unsigned pg = write ? offsetof(struct tlb_entry, page_if_writable) : offsetof(struct tlb_entry, page);
    put(e, 0xF9400000u | ((pg / 8) << 10) | (T_I << 5) | T_E); // ldr x11, [x10, #page]
    // One check for "this page" and "does not cross it": x9 - page <=
    // 0x1000 - bytes. An empty entry's page (TLB_PAGE_EMPTY) is above every
    // 48-bit address, so it never passes.
    // tlb->stale (TLB_STALE once another thread changed the mappings) ORed
    // into the address: a stale TLB fails this check for every page.
    int stale_off = (int) offsetof(struct tlb, stale) - (int) offsetof(struct tlb, entries);
    put(e, 0xF8400000u | ((uint32_t) (stale_off & 0x1ff) << 12) | (2u << 5) | T_Q);   // ldur x12, [x2, #stale]
    put(e, 0xAA000000u | (T_Q << 16) | (T_A << 5) | T_Q);      // orr x12, x9, x12
    put(e, 0xCB000000u | (T_E << 16) | (T_Q << 5) | T_P);      // sub x8, x12, x11
#if ISH_JIT_OPT
    if (live_flags) {
        // the same, without flags: 0 <= x8 and x8 + bytes - 1 <= 0xfff (both
        // operands are below 2^63, so a negative difference keeps bit 63; an
        // empty entry's page has it set)
        if (bytes > 1) {
            put(e, 0x91000000u | ((bytes - 1) << 10) | (T_P << 5) | T_Q);   // add x12, x8, #(bytes-1)
            put(e, 0xAA000000u | (T_Q << 16) | (T_P << 5) | T_P);           // orr x8, x8, x12
        }
        // 0xD34C…: immr 12. (0xD36C… was lsr #44, which took any page within
        // 16 TB above the entry's for a hit: Go's heap above the window read
        // and wrote the wrong pages.)
        put(e, 0xD34CFC00u | (T_P << 5) | T_P);                             // lsr x8, x8, #12
        branch_stub(e, spos, 3);                                            // cbnz x8, stub
    } else
#endif
    {
        put(e, 0xF100001Fu | ((0x1000 - bytes) << 10) | (T_P << 5));   // cmp x8, #(0x1000-bytes)
        branch_stub(e, spos, 2);                                   // b.hi stub
    }
    put(e, 0xF9400000u | ((offsetof(struct tlb_entry, data_minus_addr) / 8) << 10) | (T_I << 5) | T_E);  // ldr x11, [x10, #dma]
    put(e, 0x8B000000u | (T_A << 16) | (T_E << 5) | T_A);      // add x9, x11, x9
    set_role(e, role);
#if ISH_JIT_OPT
    if (e->nlook < sizeof(e->look) / sizeof(e->look[0])) {
        e->look[e->nlook].at = e->n;
        e->look[e->nlook++].spos = spos;
    }
#endif
}

#if ISH_JIT_OPT
// Guest address in T_A -> host address in T_A.
// With the shadow window (kernel/sba.h): below SBA_SPAN, a page the map
// allows, accessed without crossing into the next one, is at x30 + address,
// which is all the address waits for; the map byte is at x30 - map + page and the
// checks are predicted branches. Anything else takes the TLB lookup, out of
// line (finish_native()), which comes back here.
// The window checks of guest address register ra (no flags touched); returns
// the slow path's oop entry.
// g: the guest register ra holds (-1: a computed address). fastmem checks a
// guest register, not the address: the alias has SBA_GUARD on both sides, so
// an access at a bounded distance from a register the check passed faults
// into the TLB path if it leaves the window (jit_fastmem_fault()). e->chk
// holds the registers a loop block's hoisted check (emit_segment()) has
// passed, whose accesses need no check: that check fails into the gadgets.
// A check here cannot be remembered the same way: when it fails, the slow
// path does the access through the TLB and comes back to the stream, so a
// later access on the same register, skipped as "checked", would reach
// x30 + register beyond the guards (a Go heap at 2^38 did: a host fault, the
// block restarted from its start, the stack corrupted). A write to the
// register forgets a hoisted check (emit_insn()).
static unsigned window_check(struct em *e, int ra, int g, unsigned bytes, bool write, unsigned spos) {
    uint8_t role = set_role(e, ROLE_SBA);
    unsigned k = e->noop++, nat = 0;
    e->oop[k].addr = e->oop[k].addr2 = 0;
    if (fastmem) {
        if (g >= 0 && (e->chk >> g & 1))
            goto done;
        // Below SBA_SPAN, the alias's own protection does the rest: a page
        // the guest may not access this way faults (jit_fastmem_fault()).
        put(e, 0xD363FC0Au | (uint32_t) ra << 5);              // lsr x10, xa, #35
        e->oop[k].at[nat++] = e->n; put(e, 0xB500000Au);       // cbnz x10, slow (not in the window)
        goto done;
    }
    put(e, 0xD340FC0Au | (uint32_t) ra << 5 | 12u << 16);  // lsr x10, xa, #12
    put(e, 0xD140014Au | (uint32_t) (SBA_MAP_ENTRIES >> 12) << 10);   // sub x10, x10, #entries, lsl #12 (page - map size)
    e->oop[k].at[nat++] = e->n; put(e, 0xB6F8000Au);        // tbz x10, #63, slow (not below it: not in the window)
    put(e, 0x386A6BCAu);                                    // ldrb w10, [x30, x10]
    e->oop[k].at[nat++] = e->n; put(e, 0x3600000Au | (write ? 1u << 19 : 0));   // tbz w10, #(SBA_R or SBA_W), slow
    if (bytes > 1) {
        // the last byte in the next page: bit 12 differs (bytes <= 16)
        put(e, 0x91000008u | (bytes - 1) << 10 | (uint32_t) ra << 5);   // add x8, xa, #(bytes - 1)
        put(e, 0xCA000108u | (uint32_t) ra << 16);          // eor x8, x8, xa
        e->oop[k].at[nat++] = e->n; put(e, 0x37600008u);    // tbnz x8, #12, slow (crosses into the next page)
    }
done:
    e->oop[k].nat = nat;
    e->oop[k].spos = spos;
    e->oop[k].bytes = (uint8_t) bytes;
    e->oop[k].write = write;
    e->oop[k].own = false;
    e->oop[k].flags = e->hflags;
    e->oop[k].chk = (int8_t) ra;
    set_role(e, role);
    return k;
}

static void tlb_lookup(struct em *e, unsigned bytes, bool write, unsigned spos) {
    // fastmem: the alias only for the accesses emit_ldst_window() places
    if (!sba_jit || fastmem || e->noop == sizeof(e->oop) / sizeof(e->oop[0])) {
        tlb_lookup_inline(e, bytes, write, spos);
        return;
    }
    unsigned k = window_check(e, T_A, -1, bytes, write, spos);
    uint8_t role = set_role(e, ROLE_SBA);
    put(e, 0x8B0903C9u);                                    // add x9, x30, x9
    set_role(e, role);
    e->oop[k].back = e->n;
}

// The TLB lookups the window accesses fall back to (tlb_lookup()).
static void emit_window_slow_paths(struct em *e) {
    e->nfm = 0;
    for (unsigned k = 0; k < e->noop && !e->fail; k++) {
        if (fastmem && e->oop[k].own) {
            e->fm[e->nfm].acc = e->oop[k].back - 1;
            e->fm[e->nfm++].slow = e->n;
        }
        for (unsigned i = 0; i < e->oop[k].nat; i++)
            patch_here(e, e->oop[k].at[i]);
        if (e->oop[k].addr) {
            put(e, e->oop[k].addr);                                        // x9 = the address (the check looked at the base)
            if (e->oop[k].addr2)
                put(e, e->oop[k].addr2);                                   // its low 12 bits (an offset above 4095)
        }
        else if (e->oop[k].chk != T_A)
            put(e, 0xAA0003E0u | (uint32_t) e->oop[k].chk << 16 | T_A);   // mov x9, xa
        tlb_lookup_inline(e, e->oop[k].bytes, e->oop[k].write, e->oop[k].spos);
        // The checks leave the flags alone, so the code after the access may
        // still read them from NZCV; cpu_state has them (store_flags()).
        if (e->oop[k].flags)
            load_flags(e);   // live_flags: nothing to do, the lookup left NZCV alone
        if (e->oop[k].own)
            put(e, e->oop[k].acc);                                          // the access, on x9
        put(e, ENC_B(4 * ((int64_t) e->oop[k].back - (int64_t) e->n)));   // b back
    }
    e->noop = 0;
}
#endif

// Load/store translation. Returns false if the form is unsupported.
// ---- SIMD & FP: guest V registers live in cpu->fp; an instruction loads the
// ones it reads into host registers, runs the same operation there and stores
// the destination back. Nothing lives in the host's vector registers between
// guest instructions (the gadgets keep no state there either, and
// fiber_enter() is a call: v0-v7 and v16-v31 are caller-saved), so v16..v23
// are the usual operands and v7 stands in where the encoding has only 4 bits
// for Vm (an element of a halfword vector: v0..v15).
static unsigned fp_off(int v) { return (unsigned) offsetof(struct cpu_state, fp) + 16u * (unsigned) v; }
enum { V_N = 16, V_M = 17, V_D = 18, V_T = 19, V_ML = 7 };   // table registers: v19..v22

static void vload(struct em *e, int h, int v) {
    if (e->n != 0 && e->vlast_at == e->n && (int) e->n != e->loop_head) {
        if (h != V_D || v == e->vlast) {
            if (v != e->vlast)
                put(e, 0x3DC00000u | ((fp_off(v) / 16) << 10) | (1u << 5) | (uint32_t) h);  // ldr qh, [x1, #fp[v]]
            else if (h != V_D)
                put(e, 0x4EA01C00u | ((uint32_t) V_D << 16) | ((uint32_t) V_D << 5) | (uint32_t) h);   // mov vh.16b, v18.16b
            e->vlast_at = e->n;   // V_D is as it was
            return;
        }
    }
    put(e, 0x3DC00000u | ((fp_off(v) / 16) << 10) | (1u << 5) | (uint32_t) h);  // ldr qh, [x1, #fp[v]]
}
static void vstore(struct em *e, int h, int v) {
    put(e, 0x3D800000u | ((fp_off(v) / 16) << 10) | (1u << 5) | (uint32_t) h);  // str qh, [x1, #fp[v]]
}
// The end of an instruction whose result is in V_D. Not for a load: its slow
// path comes back behind the store, with another V_D.
static void vresult(struct em *e, int rd) {
    vstore(e, V_D, rd);
    e->vlast = (int8_t) rd;
    e->vlast_at = e->n;
}

// Vd = op(Vn[, Vm]) on the host registers. base: the encoding with Rd, Rn and
// (hm >= 0: a three-register form) bits 19:16 cleared; hm: the host register
// the Vm field names, -1 if the form has none (its bits 20:16 stay in base);
// rd_in: the instruction reads Vd too (accumulates, inserts, narrows into
// the upper half).
static void simd_op(struct em *e, uint32_t base, int rd, int rn, int rm, int hm, bool rd_in) {
    // A register named twice is loaded once: the host instruction aliases
    // its operands the way the guest's did.
    int hn = rd_in && rd == rn ? V_D : V_N;
    if (hn == V_N) vload(e, V_N, rn);
    if (hm == V_M && rm == rn) hm = hn;
    else if (hm == V_M && rd_in && rm == rd) hm = V_D;
    else if (hm >= 0) vload(e, hm, rm);
    if (rd_in) vload(e, V_D, rd);   // last: V_D may still have one of the others
    put(e, base | (hm >= 0 ? (uint32_t) hm << 16 : 0) | ((uint32_t) hn << 5) | V_D);
    vresult(e, rd);
}

// Element sizes an integer vector instruction exists in (bit 1 << size)
enum { SZ_B = 1, SZ_H = 2, SZ_S = 4, SZ_D = 8, SZ_HS = 6, SZ_BHS = 7, SZ_BHSD = 15 };

// Vector data processing without memory access or flags. Returns false for
// anything not handled (the gadget runs it). Only encodings the gadgets run
// natively are taken: reserved ones, and those the host may lack or gen.c
// treats as undefined, are left alone, so the two ways agree (ISH_JIT_SIMD=0
// tells them apart). Like the gadgets, the code runs under the host's FPCR
// and leaves the guest's FPSR alone.
static bool emit_simd(struct em *e, uint32_t x) {
    int rd = x & 31, rn = (x >> 5) & 31, rm = (x >> 16) & 31;
    uint32_t base = x & ~0x001F03FFu;   // opcode with rd/rn/rm cleared
    unsigned Q = (x >> 30) & 1, U = (x >> 29) & 1, size = (x >> 22) & 3, imm5 = (x >> 16) & 31;
    if ((x & 0xBFE0FC00u) == 0x0E000C00u) {                                   // dup (general)
        if ((x & 0x000F0000u) == 0 || (((x >> 16) & 0xF) == 8 && !Q)) return false;
        int hn = rn == 31 ? 31 : hreg(e, rn);
        put(e, (x & ~0x3FFu) | ((uint32_t) hn << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0xBFE0FC00u) == 0x0E000400u || (x & 0xFFE0FC00u) == 0x5E000400u) {   // dup (element): vector, scalar
        if ((imm5 & 15) == 0 || ((imm5 & 15) == 8 && !Q)) return false;      // .1d: reserved
        simd_op(e, x & ~0x3FFu, rd, rn, 0, -1, false);
        return true;
    }
    if ((x & 0xBFE0FC00u) == 0x0E003C00u || (x & 0xBFE0FC00u) == 0x0E002C00u) {   // umov / mov, smov (to general)
        bool s = !(x & 0x1000);   // smov: B/H to Wd or Xd, S to Xd; umov: B/H/S to Wd, D to Xd
        if (s ? !(imm5 & 3) && !((imm5 & 4) && Q) : (imm5 & 15) == 0 || (((imm5 & 15) == 8) != Q)) return false;
        if (rd == 31) return true;
        vload(e, V_N, rn);
        int hd = hreg(e, rd);
        put(e, (x & ~0x3FFu) | (V_N << 5) | (uint32_t) hd);
        writeback(e, rd);
        return true;
    }
    if ((x & 0xFFE0FC00u) == 0x4E001C00u) {                                   // ins (general)
        if ((imm5 & 15) == 0) return false;
        vload(e, V_D, rd);
        int hn = rn == 31 ? 31 : hreg(e, rn);
        put(e, (x & ~0x3FFu) | ((uint32_t) hn << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0xFFE08400u) == 0x6E000400u) {                                   // ins (element)
        if ((imm5 & 15) == 0) return false;
        simd_op(e, x & ~0x3FFu, rd, rn, 0, -1, true);
        return true;
    }
    uint32_t fm = x & 0xFFFFFC00u;
    if (fm == 0x9E670000u || fm == 0x1E270000u) {                              // fmov d, x / s, w
        int hn = rn == 31 ? 31 : hreg(e, rn);
        put(e, fm | ((uint32_t) hn << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if (fm == 0x9E660000u || fm == 0x1E260000u) {                              // fmov x, d / w, s
        vload(e, V_N, rn);
        if (rd == 31) return true;
        int hd = hreg(e, rd);
        put(e, fm | (V_N << 5) | (uint32_t) hd);
        writeback(e, rd);
        return true;
    }
    bool rd_in = false;
    int hm = -1;   // host register for Vm; -1: a two-register form (bits 20:16 are kept)
    bool scalar = (x & 0xDE000000u) == 0x5E000000u;   // 01x1111x: the scalar classes
    if (!scalar && (x & 0x9FF80400u) == 0x0F000400u) {                        // modified immediate (movi/mvni/orr/bic/fmov)
        if (x & 0x800u) return false;                                          // fmov of halves: not every host has them
        unsigned cmode = (x >> 12) & 15;
        rd_in = (cmode & 1) && cmode < 12;                                     // orr / bic
        if (rd_in) vload(e, V_D, rd);
        put(e, (x & ~0x1Fu) | V_D);
        vresult(e, rd);
        return true;
    } else if (!scalar && (x & 0x9F200400u) == 0x0E200400u) {                 // three same
        unsigned op = (x >> 11) & 31;
        if (op < 0x18) {                                                       // integer: [U][op] = sizes
            static const uint8_t ok[2][24] = {
                {SZ_BHS, SZ_BHSD, SZ_BHS, SZ_BHSD, SZ_BHS, SZ_BHSD, SZ_BHSD, SZ_BHSD,    // shadd sqadd srhadd and/bic/orr/orn shsub sqsub cmgt cmge
                 SZ_BHSD, SZ_BHSD, SZ_BHSD, SZ_BHSD, SZ_BHS, SZ_BHS, SZ_BHS, SZ_BHS,     // sshl sqshl srshl sqrshl smax smin sabd saba
                 SZ_BHSD, SZ_BHSD, SZ_BHS, SZ_BHS, SZ_BHS, SZ_BHS, SZ_HS, SZ_BHSD},     // add cmtst mla mul smaxp sminp sqdmulh addp
                {SZ_BHS, SZ_BHSD, SZ_BHS, SZ_BHSD, SZ_BHS, SZ_BHSD, SZ_BHSD, SZ_BHSD,    // uhadd uqadd urhadd eor/bsl/bit/bif uhsub uqsub cmhi cmhs
                 SZ_BHSD, SZ_BHSD, SZ_BHSD, SZ_BHSD, SZ_BHS, SZ_BHS, SZ_BHS, SZ_BHS,     // ushl uqshl urshl uqrshl umax umin uabd uaba
                 SZ_BHSD, SZ_BHSD, SZ_BHS, SZ_B, SZ_BHS, SZ_BHS, SZ_HS, 0},             // sub cmeq mls pmul umaxp uminp sqrdmulh -
            };
            if (!(ok[U][op] >> size & 1)) return false;
            if (size == 3 && !Q && op != 0x03) return false;                  // .1d: reserved (the logic ops' size is the operation)
            rd_in = (op == 0x03 && U && size) || op == 0x0F || op == 0x12;   // bsl bit bif, saba uaba, mla mls
        } else {                                                               // floating point: size = a:sz, [U][op - 0x18] = bit a
            static const uint8_t ok[2][8] = {
                {3, 3, 3, 1, 1, 0, 3, 3},   // fmaxnm/fminnm fmla/fmls fadd/fsub fmulx fcmeq - fmax/fmin frecps/frsqrts
                {3, 0, 3, 1, 3, 3, 3, 1},   // fmaxnmp/fminnmp - faddp/fabd fmul fcmge/fcmgt facge/facgt fmaxp/fminp fdiv
            };
            if (!(ok[U][op - 0x18] >> (size >> 1) & 1)) return false;
            if ((size & 1) && !Q) return false;                                // .1d: reserved
            rd_in = !U && op == 0x19;                                          // fmla fmls
        }
        hm = V_M;
    } else if (!scalar && (x & 0x9FE0FC00u) == 0x0E809400u) {                 // sdot / udot (vector)
        if (!(guest_arm64_hwcap() & 1u << 20)) return false;
        rd_in = true;
        hm = V_M;
    } else if (!scalar && (x & 0x9F200C00u) == 0x0E200000u) {                 // three different (widening, narrowing)
        unsigned op = (x >> 12) & 15;
        if (op == 0xE) {                                                       // pmull / pmull2
            if (size == 3 && !(guest_arm64_hwcap() >> 4 & 1)) return false;    // that of 64 bits is optional
            if (U || (size != 0 && size != 3)) return false;
        } else if (size == 3 || op == 0xF) {
            return false;
        } else if (op == 0x9 || op == 0xB || op == 0xD) {                      // sqdmlal sqdmlsl sqdmull
            if (U || size == 0) return false;
        }
        rd_in = ((op == 0x4 || op == 0x6) && Q) || op == 0x5 || (op >= 0x8 && op <= 0xB);   // addhn2 subhn2, sabal, smlal sqdmlal smlsl sqdmlsl
        hm = V_M;
    } else if ((x & (scalar ? 0xDF000400u : 0x9F000400u)) == (scalar ? 0x5F000000u : 0x0F000000u)) {   // vector / scalar x indexed element
        unsigned op = (x >> 12) & 15;
        if ((!U && (op == 0x1 || op == 0x5 || op == 0x9)) || (U && op == 0x9)) {   // fmla fmls fmul, fmulx
            if (size < 2) return false;                                        // half precision: not in the gadgets
        } else if (op == 0xE) {                                                // sdot / udot
            if (scalar || size != 2 || !(guest_arm64_hwcap() & 1u << 20)) return false;
        } else {
            // vector: mla (U=1 0) mls (U=1 4) mul (U=0 8) smlal/umlal (2) smlsl/umlsl (6) smull/umull (A),
            // sqdmlal (3) sqdmlsl (7) sqdmull (B) sqdmulh (C) sqrdmulh (D): the saturating ones also scalar
            static const uint8_t ok[2][16] = {
                {0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 1, 1, 1, 1, 0, 0},
                {1, 0, 1, 0, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0},
            };
            if (!ok[U][op] || size == 0 || size == 3) return false;
            if (scalar && (U || op == 0x8 || op == 0x2 || op == 0x6 || op == 0xA)) return false;
        }
        if (size == 3 && ((x & 0x00200000u) || !Q)) return false;              // .d: the index is H alone, 2d only
        rd_in = op <= 0x7 || op == 0xE;                                        // mla fmla smlal sqdmlal mls fmls smlsl sqdmlsl, dot
        if (size == 1) {                                                       // Rm has 4 bits: M is part of the index
            base |= x & 0x00100000u;
            rm &= 15;
            hm = V_ML;
        } else {
            hm = V_M;
        }
    } else if (!scalar && (x & 0x9F3E0C00u) == 0x0E200800u) {                 // two-register misc
        unsigned op = (x >> 12) & 31;
        if (op < 0x16 && !(op >= 0x0C && op <= 0x0F)) {                       // integer: [U][op] = sizes
            static const uint8_t ok[2][22] = {
                {SZ_BHS, SZ_B, SZ_BHS, SZ_BHSD, SZ_BHS, SZ_B, SZ_BHS, SZ_BHSD,       // rev64 rev16 saddlp suqadd cls cnt sadalp sqabs
                 SZ_BHSD, SZ_BHSD, SZ_BHSD, SZ_BHSD, 0, 0, 0, 0,                   // cmgt0 cmeq0 cmlt0 abs
                 0, 0, SZ_BHS, 0, SZ_BHS, 0},                                      // xtn - sqxtn
                {SZ_B | SZ_H, 0, SZ_BHS, SZ_BHSD, SZ_BHS, SZ_B | SZ_H, SZ_BHS, SZ_BHSD,   // rev32 - uaddlp usqadd clz not/rbit uadalp sqneg
                 SZ_BHSD, SZ_BHSD, 0, SZ_BHSD, 0, 0, 0, 0,                         // cmge0 cmle0 - neg
                 0, 0, SZ_BHS, SZ_BHS, SZ_BHS, 0},                                 // sqxtun shll uqxtn
            };
            if (!(ok[U][op] >> size & 1)) return false;
            if (size == 3 && !Q) return false;
            rd_in = op == 0x03 || op == 0x06 || ((op == 0x12 || op == 0x14) && Q);   // suqadd usqadd, sadalp uadalp, xtn2 sqxtun2 sqxtn2 uqxtn2
        } else if (op == 0x16 || op == 0x17) {                                 // fcvtn fcvtxn / fcvtl: size = 0:sz
            if ((size & 2) || (op == 0x17 && U) || (op == 0x16 && U && !(size & 1))) return false;
            rd_in = op == 0x16 && Q;                                           // fcvtn2 fcvtxn2
        } else {                                                               // floating point: size = a:sz, [U][a] = ops
            static const uint32_t ok[2][2] = {
                {0x3F000000u,    // frintn frintm fcvtns fcvtms fcvtas scvtf
                 0x3F00F000u},   // fcmgt0 fcmeq0 fcmlt0 fabs frintp frintz fcvtps fcvtzs urecpe frecpe
                {0x3F000000u,    // frinta frintx fcvtnu fcvtmu fcvtau ucvtf
                 0xBE00B000u},   // fcmge0 fcmle0 fneg frinti fcvtpu fcvtzu ursqrte frsqrte fsqrt
            };
            if (!(ok[U][size >> 1] >> op & 1)) return false;
            if ((size & 1) && (!Q || (op == 0x1C && (size & 2)))) return false;   // .1d: reserved; urecpe ursqrte: words only
        }
    } else if (!scalar && (x & 0x9F3E0C00u) == 0x0E300800u) {                 // across lanes
        unsigned op = (x >> 12) & 31;
        if (op == 0x03 || op == 0x0A || op == 0x1A || (op == 0x1B && !U)) {   // saddlv uaddlv smaxv umaxv sminv uminv addv
            if (size == 3 || (size == 2 && !Q)) return false;
        } else if (!(U && Q && !(size & 1) && (op == 0x0C || op == 0x0F))) {  // fmaxnmv fminnmv fmaxv fminv .4s
            return false;
        }
    } else if (!scalar && (x & 0x9F800400u) == 0x0F000400u) {                 // shift by immediate (immh != 0: not modified immediate)
        unsigned op = (x >> 11) & 31, immh = (x >> 19) & 15;
        unsigned esize = immh & 8 ? 3 : immh & 4 ? 2 : immh & 2 ? 1 : 0;
        switch (op) {
        case 0x00: case 0x02: case 0x04: case 0x06: case 0x0A: case 0x0E:     // sshr/ushr ssra/usra srshr/urshr srsra/ursra shl/sli sqshl/uqshl
            if (esize == 3 && !Q) return false;
            break;
        case 0x08: case 0x0C:                                                  // sri, sqshlu
            if (!U || (esize == 3 && !Q)) return false;
            break;
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x14:                 // shrn/sqshrun rshrn/sqrshrun sqshrn/uqshrn sqrshrn/uqrshrn sshll/ushll
            if (esize == 3) return false;
            break;
        case 0x1C: case 0x1F:                                                  // scvtf/ucvtf, fcvtzs/fcvtzu (fixed point)
            if (esize < 2 || (esize == 3 && !Q)) return false;
            break;
        default:
            return false;
        }
        rd_in = op == 0x02 || op == 0x06 || op == 0x08 || (op == 0x0A && U) || (op >= 0x10 && op <= 0x13 && Q);
    } else if ((x & 0xBF208C00u) == 0x0E000800u) {                            // zip / uzp / trn
        unsigned op = (x >> 12) & 7;
        if (op == 0 || op == 4 || (size == 3 && !Q)) return false;
        hm = V_M;
    } else if ((x & 0xBFE08400u) == 0x2E000000u) {                            // ext
        if (!Q && (x & 0x4000u)) return false;
        hm = V_M;
    } else if ((x & 0xBFE08C00u) == 0x0E000000u) {                            // tbl / tbx
        unsigned len = ((x >> 13) & 3) + 1;
        for (unsigned i = 0; i < len; i++)
            vload(e, V_T + (int) i, (rn + (int) i) & 31);
        vload(e, V_M, rm);
        if (x & 0x1000u) vload(e, V_D, rd);   // tbx keeps out-of-range lanes
        put(e, base | ((uint32_t) V_M << 16) | ((uint32_t) V_T << 5) | V_D);
        vresult(e, rd);
        return true;
    } else if (scalar && (x & 0xDF200400u) == 0x5E200400u) {                  // scalar three same
        unsigned op = (x >> 11) & 31;
        if (op < 0x18) {                                                       // integer: sizes
            static const uint8_t ok[24] = {
                [0x01] = SZ_BHSD, [0x05] = SZ_BHSD, [0x06] = SZ_D, [0x07] = SZ_D,      // sqadd/uqadd sqsub/uqsub cmgt/cmhi cmge/cmhs
                [0x08] = SZ_D, [0x09] = SZ_BHSD, [0x0A] = SZ_D, [0x0B] = SZ_BHSD,      // sshl/ushl sqshl/uqshl srshl/urshl sqrshl/uqrshl
                [0x10] = SZ_D, [0x11] = SZ_D, [0x16] = SZ_HS,                          // add/sub cmtst/cmeq sqdmulh/sqrdmulh
            };
            if (!(ok[op] >> size & 1)) return false;
        } else {                                                               // floating point: [U][op - 0x18] = bit a
            static const uint8_t ok[2][8] = {
                {0, 0, 0, 1, 1, 0, 0, 3},   // fmulx fcmeq frecps/frsqrts
                {0, 0, 2, 0, 3, 3, 0, 0},   // fabd fcmge/fcmgt facge/facgt
            };
            if (!(ok[U][op - 0x18] >> (size >> 1) & 1)) return false;
        }
        hm = V_M;
    } else if (scalar && (x & 0xDF200C00u) == 0x5E200000u) {                  // scalar three different: sqdmlal sqdmlsl sqdmull
        unsigned op = (x >> 12) & 15;
        if (U || (op != 0x9 && op != 0xB && op != 0xD) || (size != 1 && size != 2)) return false;
        rd_in = op != 0xD;
        hm = V_M;
    } else if (scalar && (x & 0xDF3E0C00u) == 0x5E300800u) {                  // scalar pairwise
        unsigned op = (x >> 12) & 31;
        if (!U ? op != 0x1B || size != 3                                       // addp d
               : op == 0x0D ? (size & 2) != 0                                  // faddp
               : op != 0x0C && op != 0x0F)                                     // fmaxnmp/fminnmp fmaxp/fminp
            return false;
    } else if (scalar && (x & 0xDF3E0C00u) == 0x5E200800u) {                  // scalar two-register misc
        unsigned op = (x >> 12) & 31;
        if (op <= 0x14 && !(op >= 0x0C && op <= 0x0F)) {                      // integer: [U][op] = sizes
            static const uint8_t ok[2][21] = {
                {[0x03] = SZ_BHSD, [0x07] = SZ_BHSD, [0x08] = SZ_D, [0x09] = SZ_D, [0x0A] = SZ_D, [0x0B] = SZ_D, [0x14] = SZ_BHS},   // suqadd sqabs cmgt0 cmeq0 cmlt0 abs sqxtn
                {[0x03] = SZ_BHSD, [0x07] = SZ_BHSD, [0x08] = SZ_D, [0x09] = SZ_D, [0x0B] = SZ_D, [0x12] = SZ_BHS, [0x14] = SZ_BHS},   // usqadd sqneg cmge0 cmle0 neg sqxtun uqxtn
            };
            if (!(ok[U][op] >> size & 1)) return false;
            rd_in = op == 0x03;
        } else if (op == 0x16) {                                               // fcvtxn s, d
            if (!U || size != 1) return false;
        } else {                                                               // floating point: [U][a] = ops
            static const uint32_t ok[2][2] = {
                {0x3C000000u, 0xAC007000u},   // fcvtns fcvtms fcvtas scvtf; fcmgt0 fcmeq0 fcmlt0 fcvtps fcvtzs frecpe frecpx
                {0x3C000000u, 0x2C003000u},   // fcvtnu fcvtmu fcvtau ucvtf; fcmge0 fcmle0 fcvtpu fcvtzu frsqrte
            };
            if (!(ok[U][size >> 1] >> op & 1)) return false;
        }
    } else if (scalar && (x & 0xDF800400u) == 0x5F000400u && (x & 0x00780000u)) {   // scalar shift by immediate
        unsigned op = (x >> 11) & 31, immh = (x >> 19) & 15;
        unsigned esize = immh & 8 ? 3 : immh & 4 ? 2 : immh & 2 ? 1 : 0;
        switch (op) {
        case 0x00: case 0x02: case 0x04: case 0x06: case 0x0A:                 // sshr/ushr ssra/usra srshr/urshr srsra/ursra shl/sli: d
            if (esize != 3) return false;
            break;
        case 0x08:                                                             // sri d
            if (!U || esize != 3) return false;
            break;
        case 0x0C:                                                             // sqshlu
            if (!U) return false;
            break;
        case 0x0E:                                                             // sqshl uqshl
            break;
        case 0x10: case 0x11:                                                  // sqshrun sqrshrun
            if (!U || esize == 3) return false;
            break;
        case 0x12: case 0x13:                                                  // sqshrn/uqshrn sqrshrn/uqrshrn
            if (esize == 3) return false;
            break;
        case 0x1C: case 0x1F:                                                  // scvtf/ucvtf fcvtzs/fcvtzu (fixed point)
            if (esize < 2) return false;
            break;
        default:
            return false;
        }
        rd_in = op == 0x02 || op == 0x06 || op == 0x08 || (op == 0x0A && U);
    } else if ((x & 0xFFFFCC00u) == 0x4E284800u) {                            // aese aesd aesmc aesimc
        if (!(guest_arm64_hwcap() >> 3 & 1)) return false;
        rd_in = !(x & 0x2000u);
    } else if ((x & 0xFFFFCC00u) == 0x5E280800u) {                            // sha1h sha1su1 sha256su0
        unsigned op = (x >> 12) & 3;
        if (op == 3 || !(guest_arm64_hwcap() >> (op == 2 ? 6 : 5) & 1)) return false;
        rd_in = op != 0;
    } else if ((x & 0xFFE08C00u) == 0x5E000000u) {                            // sha1c sha1p sha1m sha1su0 sha256h sha256h2 sha256su1
        unsigned op = (x >> 12) & 7;
        if (op == 7 || !(guest_arm64_hwcap() >> (op >= 4 ? 6 : 5) & 1)) return false;
        rd_in = true;
        hm = V_M;
    } else {
        return false;
    }
    simd_op(e, hm >= 0 ? base : x & ~0x3FFu, rd, rn, rm, hm, rd_in);
    return true;
}

// Scalar floating point (single and double): data processing with 1, 2 and 3
// sources, fmov immediate, compares, conditional select / compare, and the
// conversions to and from general registers. Like the gadgets, it runs under
// the host's FPCR and doesn't update the guest FPSR. Returns false for anything
// not handled.
static bool emit_fp_scalar(struct em *e, uint32_t x) {
    int rd = x & 31, rn = (x >> 5) & 31, rm = (x >> 16) & 31;
    uint32_t base = x & ~0x001F03FFu, fm = x & 0xFFFFFC00u;
    if (fm == 0x1EE24000u || fm == 0x1EE2C000u || fm == 0x1E23C000u || fm == 0x1E63C000u) {   // fcvt s/d, h; fcvt h, s/d
        vload(e, V_N, rn);
        put(e, (x & ~0x3FFu) | ((uint32_t) V_N << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if (fm == 0x9EAE0000u) {                                                  // fmov xd, vn.d[1]
        if (rd == 31) return true;
        vload(e, V_N, rn);
        int hd = hreg(e, rd);
        put(e, fm | ((uint32_t) V_N << 5) | (uint32_t) hd);
        writeback(e, rd);
        return true;
    }
    if (fm == 0x9EAF0000u) {                                                  // fmov vd.d[1], xn
        int hn = rn == 31 ? 31 : hreg(e, rn);
        vload(e, V_D, rd);
        put(e, fm | ((uint32_t) hn << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x >> 22 & 3) > 1) return false;                                      // half precision
    if ((x & 0x7F200000u) == 0x1E000000u) {                                   // fixed-point conversions to / from integer
        unsigned rmode = (x >> 19) & 3, op = (x >> 16) & 7, scale = (x >> 10) & 0x3f;
        if (!(x >> 31) && scale < 32) return false;                           // reserved
        if (rmode == 0 && (op == 2 || op == 3)) {                             // scvtf ucvtf: Vd <- Xn, #fbits
            int hn = rn == 31 ? 31 : hreg(e, rn);
            put(e, (x & ~0x3FFu) | ((uint32_t) hn << 5) | V_D);
            vresult(e, rd);
            return true;
        }
        if (rmode == 3 && op <= 1) {                                          // fcvtzs fcvtzu: Xd <- Vn, #fbits
            if (rd == 31) return true;
            vload(e, V_N, rn);
            int hd = hreg(e, rd);
            put(e, (x & ~0x3FFu) | ((uint32_t) V_N << 5) | (uint32_t) hd);
            writeback(e, rd);
            return true;
        }
        return false;
    }
    if ((x & 0xFF000000u) == 0x1F000000u) {                                   // fmadd fmsub fnmadd fnmsub
        int ra = (x >> 10) & 31;
        vload(e, V_N, rn); vload(e, V_M, rm); vload(e, V_T, ra);
        put(e, (x & ~0x001F7FFFu) | ((uint32_t) V_M << 16) | ((uint32_t) V_T << 10) | ((uint32_t) V_N << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0x7F20FC00u) == 0x1E200000u) {                                   // conversions to / from integer
        unsigned rmode = (x >> 19) & 3, op = (x >> 16) & 7;
        if (rmode == 0 && (op == 2 || op == 3)) {                             // scvtf ucvtf: Vd <- Xn/Wn
            int hn = rn == 31 ? 31 : hreg(e, rn);
            put(e, (x & ~0x3FFu) | ((uint32_t) hn << 5) | V_D);
            vresult(e, rd);
            return true;
        }
        if (op <= 1 || (rmode == 0 && (op == 4 || op == 5))) {               // fcvt{n,p,m,z,a}{s,u}: Xd/Wd <- Vn
            vload(e, V_N, rn);
            if (rd == 31) return true;
            int hd = hreg(e, rd);
            put(e, (x & ~0x3FFu) | ((uint32_t) V_N << 5) | (uint32_t) hd);
            writeback(e, rd);
            return true;
        }
    }
    if ((x & 0xFF200000u) != 0x1E200000u) return false;
    if ((x & 0x7C00u) == 0x4000u && (x & 0x001F8000u) <= 0x00078000u) {   // 1 source: fmov fabs fneg fsqrt fcvt frint*
        unsigned op = (x >> 15) & 0x3f;
        if (op == 6 || op == 7 || op == 13 || op > 15) return false;         // bfcvt, fcvt to half, unallocated
        vload(e, V_N, rn);
        put(e, (x & ~0x3FFu) | ((uint32_t) V_N << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0xC00u) == 0x800u) {                                            // 2 source
        if (((x >> 12) & 15) > 8) return false;
        vload(e, V_N, rn); vload(e, V_M, rm);
        put(e, base | ((uint32_t) V_M << 16) | ((uint32_t) V_N << 5) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0x1FE0u) == 0x1000u) {                                           // fmov immediate
        put(e, (x & ~0x1Fu) | V_D);
        vresult(e, rd);
        return true;
    }
    if ((x & 0xFC07u) == 0x2000u) {                                           // fcmp fcmpe (register or #0.0)
        bool zero = x & 8;                                                     // #0.0: Rm must stay 0
        vload(e, V_N, rn);
        if (!zero) vload(e, V_M, rm);
        put(e, (x & ~0x001F03E0u) | (zero ? 0 : (uint32_t) V_M << 16) | ((uint32_t) V_N << 5));
        store_flags(e);
        e->hflags = true;
        return true;
    }
    if ((x & 0xC00u) == 0xC00u || (x & 0xC00u) == 0x400u) {                  // fcsel / fccmp fccmpe
        bool sel = (x & 0xC00u) == 0xC00u;
        if (!e->hflags) load_flags(e);
        vload(e, V_N, rn); vload(e, V_M, rm);
        if (sel) {
            put(e, base | ((uint32_t) V_M << 16) | ((uint32_t) V_N << 5) | V_D);
            vresult(e, rd);
        } else {
            put(e, (x & ~0x001F03E0u) | ((uint32_t) V_M << 16) | ((uint32_t) V_N << 5));
            store_flags(e);
            e->hflags = true;
        }
        return true;
    }
    return false;
}

// base (+ offset) -> x9 for a load/store; returns the host register of the base
static int ldst_addr(struct em *e, int gn, int64_t imm, bool post) {
    int hn = hreg(e, gn);
    if (post) put(e, 0xAA0003E0u | ((uint32_t) hn << 16) | T_A);                 // mov x9, xn
    else if (imm > 4095) { mov_imm64(e, T_A, (uint64_t) imm); put(e, 0x8B000000u | ((uint32_t) hn << 16) | (T_A << 5) | T_A); }
    else if (imm >= 0) put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | T_A);
    else put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | T_A);
    return hn;
}

static void ldst_wb(struct em *e, int gn, int hn, int64_t imm) {
    if (imm >= 0) put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
    else put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
    writeback(e, gn);
}

// SIMD & FP loads and stores (b/h/s/d/q, single and pair)
static bool emit_ldst_fp(struct em *e, uint32_t x, unsigned spos) {
    if ((x & 0x3A000000u) == 0x28000000u) {                                   // pair
        unsigned opc = x >> 30, L = (x >> 22) & 1, idx = (x >> 23) & 3;
        if (opc == 3 || idx == 0) return false;                               // no-allocate pair: rare
        unsigned scale = 2 + opc;
        int64_t imm = sext((x >> 15) & 0x7f, 7) << scale;
        int rt = x & 31, rt2 = (x >> 10) & 31, rn = (x >> 5) & 31;
        if (imm < -4095 || imm > 4095) return false;
        int gn = rn == 31 ? G_SP : rn;
        int hn = ldst_addr(e, gn, imm, idx == 1);
        tlb_lookup(e, 2u << scale, !L, spos);
        if (!L) { vload(e, V_N, rt); vload(e, V_M, rt2); }
        put(e, (x & 0xC0400000u) | 0x2D000000u | ((uint32_t) V_M << 10) | (T_A << 5) | V_N);   // ldp/stp vN, vM, [x9]
        if (L) { vstore(e, V_N, rt); vstore(e, V_M, rt2); }
        if (idx == 1 || idx == 3) ldst_wb(e, gn, hn, imm);
        return true;
    }
    unsigned size = x >> 30, opc = (x >> 22) & 3;
    int rt = x & 31, rn = (x >> 5) & 31;
    bool q = opc >= 2;
    if (q && size) return false;
    unsigned scale = q ? 4 : size;
    int64_t imm;
    int wbmode = 0;
    if ((x & 0x3B000000u) == 0x39000000u) {                                   // unsigned offset
        imm = (int64_t) ((x >> 10) & 0xfff) << scale;
    } else if ((x & 0x3B200000u) == 0x38000000u) {                            // imm9 forms
        unsigned k = (x >> 10) & 3;
        if (k == 2) return false;
        imm = sext((x >> 12) & 0x1ff, 9);
        wbmode = k == 1 ? 1 : k == 3 ? 2 : 0;
    } else if ((x & 0x3B200C00u) == 0x38200800u) {                            // register offset
        unsigned option = (x >> 13) & 7, S = (x >> 12) & 1;
        if (!(option & 2)) return false;
        int rm = (x >> 16) & 31;
        int gn = rn == 31 ? G_SP : rn;
        int hn = hreg(e, gn), hm = rm == 31 ? 31 : hreg(e, rm);
        put(e, 0x8B200000u | ((uint32_t) hm << 16) | (option << 13) | ((S ? scale : 0) << 10) | ((uint32_t) hn << 5) | T_A);
        bool load = opc & 1;
        tlb_lookup(e, 1u << scale, !load, spos);
        if (!load) vload(e, V_N, rt);
        put(e, (x & 0xC0C00000u) | 0x3D000000u | (T_A << 5) | V_N);          // ldr/str vN, [x9]
        if (load) vstore(e, V_N, rt);
        return true;
    } else {
        return false;
    }
    bool load = opc & 1;
    int gn = rn == 31 ? G_SP : rn;
    int hn = ldst_addr(e, gn, imm, wbmode == 1);
    tlb_lookup(e, 1u << scale, !load, spos);
    if (!load) vload(e, V_N, rt);
    put(e, (x & 0xC0C00000u) | 0x3D000000u | (T_A << 5) | V_N);              // ldr/str vN, [x9]
    if (load) vstore(e, V_N, rt);   // the host load zeroed the rest of the register
    if (wbmode) ldst_wb(e, gn, hn, imm);
    return true;
}

#if ISH_JIT_OPT
// x9 = xn + imm (|imm| < 4096)
static uint32_t add_x9_insn(int hn, int64_t imm) {
    if (imm >= 0) return 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | T_A;   // add x9, xn, #imm
    return 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | T_A;                // sub x9, xn, #-imm
}
static void add_x9(struct em *e, int hn, int64_t imm) {
    put(e, add_x9_insn(hn, imm));
}

// Shadow window loads and stores with the window base folded into the host
// access (sba_jit): the checks look at the guest address - the base register
// itself when nothing is added to it - while the access adds x30 in its own
// addressing mode, [x30, xn] or [x11, xn] with x11 = x30 + offset, which does
// not wait for the base. The address then takes no more steps to the load
// than on the guest (it took two adds before), which is what loops chasing
// pointers wait for. The slow path does the access on the TLB's host address
// and comes back past it. Forms it does not take go to emit_ldst()'s own.
static bool is_acq_rel(uint32_t x);
static bool emit_ldst_window(struct em *e, uint32_t x, unsigned spos) {
    if (!sba_jit || e->noop == sizeof(e->oop) / sizeof(e->oop[0]))
        return false;
    bool fp = x & (1u << 26);
    if (fp && !simd_on)
        return false;
    if (is_acq_rel(x)) {                                                      // ldar / stlr t, [xn]
        unsigned size = x >> 30;
        bool load = (x >> 22) & 1;
        int rt = x & 31, rn = (x >> 5) & 31;
        int gn = rn == 31 ? G_SP : rn;
        int hn = hreg(e, gn);
        int ht = rt == 31 ? 31 : hreg(e, rt);
        unsigned k = window_check(e, hn, gn, 1u << size, !load, spos);
        put(e, 0x8B0003CBu | (uint32_t) hn << 16);                             // add x11, x30, xn
        put(e, (x & 0xFFFFFC00u) | (T_E << 5) | (uint32_t) ht);                // ldar/stlr t, [x11]
        e->oop[k].own = true;
        e->oop[k].acc = (x & 0xFFFFFC00u) | (T_A << 5) | (uint32_t) ht;        // ldar/stlr t, [x9]
        e->oop[k].back = e->n;
        if (load && rt != 31) writeback(e, rt);
        return true;
    }
    if ((x & 0x3A000000u) == 0x28000000u) {                                   // pair
        unsigned opc = x >> 30, L = (x >> 22) & 1, idx = (x >> 23) & 3;
        int rt = x & 31, rt2 = (x >> 10) & 31, rn = (x >> 5) & 31;
        unsigned scale;
        if (fp) {
            if (opc == 3 || idx == 0) return false;
            scale = 2 + opc;
        } else {
            if (opc == 3 || (opc == 1 && !L) || idx == 0) return false;
            scale = opc == 2 ? 3 : 2;
            if ((idx == 1 || idx == 3) && ((rn == rt && rt != 31) || (rn == rt2 && rt2 != 31))) return false;
            if (L && rt == rt2) return false;
        }
        int64_t imm = sext((x >> 15) & 0x7f, 7) << scale;
        if (imm < -4095 || imm > 4095) return false;
        int gn = rn == 31 ? G_SP : rn;
        int hn = hreg(e, gn);
        int ht = 0, ht2 = 0;
        if (fp) {
            if (!L) { vload(e, V_N, rt); vload(e, V_M, rt2); }
            ht = V_N; ht2 = V_M;
        } else {
            ht = rt == 31 ? 31 : hreg(e, rt);
            ht2 = rt2 == 31 ? 31 : hreg(e, rt2);
        }
        int64_t at = idx == 1 ? 0 : imm;   // post-index: the access is at xn
        int ra = hn, g = gn;
        if (at && !fastmem) { add_x9(e, hn, at); ra = T_A; g = -1; }
        unsigned k = window_check(e, ra, g, 2u << scale, !L, spos);
        if (at && fastmem) e->oop[k].addr = add_x9_insn(hn, at);
        uint32_t base = (x & 0xC0400000u) | (fp ? 0x2D000000u : 0x29000000u) | ((uint32_t) ht2 << 10) | (uint32_t) ht;
        int hf = (fastmem && (e->foldok >> gn & 1)) ? e->fold_of[gn] : -1;   // loop fold: x30 + xn
        if (hf >= 0) {
            put(e, base | ((uint32_t) (at >> scale) & 0x7f) << 15 | ((uint32_t) hf << 5));   // ldp/stp t, t2, [fold, #at]
            atomic_fetch_add_explicit(&st_folded, 1, memory_order_relaxed);
        } else {
            put(e, 0x8B0003CBu | (uint32_t) hn << 16);                                 // add x11, x30, xn
            put(e, base | ((uint32_t) (at >> scale) & 0x7f) << 15 | (T_E << 5));       // ldp/stp t, t2, [x11, #at]
        }
        e->oop[k].own = true;
        e->oop[k].acc = base | (T_A << 5);                                         // ldp/stp t, t2, [x9]
        e->oop[k].back = e->n;
        if (fp && L) { vstore(e, V_N, rt); vstore(e, V_M, rt2); }
        if (!fp && L) {
            if (rt != 31) writeback(e, rt);
            if (rt2 != 31) writeback(e, rt2);
        }
        if (idx == 1 || idx == 3) ldst_wb(e, gn, hn, imm);
        return true;
    }
    unsigned size = x >> 30, opc = (x >> 22) & 3;
    int rt = x & 31, rn = (x >> 5) & 31;
    unsigned scale;
    if (fp) {
        bool q = opc >= 2;
        if (q && size) return false;
        scale = q ? 4 : size;
    } else {
        if ((opc == 3 && size >= 2) || (size == 3 && opc == 2)) return false;   // prfm and the rest: emit_ldst()
        scale = size;
    }
    bool load = fp ? (opc & 1) : opc != 0;
    int64_t imm = 0;
    int wbmode = 0;   // 0 none, 1 post, 2 pre
    bool regoff = false;
    if ((x & 0x3B000000u) == 0x39000000u) {                       // unsigned offset
        imm = (int64_t) ((x >> 10) & 0xfff) << scale;
        if (imm > 4095 && !bigimm_on) return false;
    } else if ((x & 0x3B200000u) == 0x38000000u) {                // imm9 forms
        unsigned k = (x >> 10) & 3;
        if (k == 2) return false;                                 // unprivileged
        imm = sext((x >> 12) & 0x1ff, 9);
        wbmode = k == 1 ? 1 : k == 3 ? 2 : 0;
        if (!fp && wbmode && rn == rt && rt != 31) return false;
    } else if ((x & 0x3B200C00u) == 0x38200800u) {                // register offset
        if (!(((x >> 13) & 7) & 2)) return false;                 // 32-bit index with option<2 undefined
        regoff = true;
    } else {
        return false;
    }
    int gn = rn == 31 ? G_SP : rn;
    int hn = hreg(e, gn);
    int ht;
    if (fp) {
        if (!load) vload(e, V_N, rt);
        ht = V_N;
    } else {
        ht = rt == 31 ? 31 : hreg(e, rt);
    }
    // the access register-offset form: [base, index]
    uint32_t sizeopc = x & 0xC0C00000u, vbit = fp ? 1u << 26 : 0;
    int bse, idxr, ra;
    int g = -1;
    uint32_t addr = 0, addr2 = 0;
    int hf = (e->foldok >> gn & 1) ? e->fold_of[gn] : -1;   // loop fold: x30 + xn
    uint32_t acc = 0;   // the access, when not the [base, index] form below
    if (regoff) {
        int rm = (x >> 16) & 31;
        int hm = rm == 31 ? 31 : hreg(e, rm);
        unsigned option = (x >> 13) & 7, S = (x >> 12) & 1;
        uint32_t add = 0x8B200000u | ((uint32_t) hm << 16) | (option << 13) | ((S ? scale : 0) << 10) | ((uint32_t) hn << 5) | T_A;
        ra = T_A; bse = SBA_REG; idxr = T_A;
        if (fastmem && option == 2) { ra = hn; g = gn; addr = add; }   // uxtw: the index stays below 2^36, within the guard
        if (fastmem && option == 2 && hf >= 0)
            acc = sizeopc | vbit | 0x38200800u | ((uint32_t) hm << 16) | (option << 13) | (S << 12) | ((uint32_t) hf << 5) | (uint32_t) ht;   // ldr/str t, [fold, wm, uxtw #s]
        else
            put(e, add);
    } else {
        int64_t at = wbmode == 1 ? 0 : imm;   // post-index: the access is at xn
        ra = hn; bse = SBA_REG; idxr = hn; g = gn;
        // at > 4095 (unsigned offset, at most 65520): add the high and the low
        // 12 bits in two steps
        uint32_t at_hi = at > 4095 ? 0x91400000u | (uint32_t) (at >> 12) << 10 : 0;          // add xd, xs, #at>>12, lsl #12
        uint32_t at_lo = at > 4095 && (at & 0xfff) ? 0x91000000u | (uint32_t) (at & 0xfff) << 10 : 0;   // add xd, xd, #at&0xfff
        if (at) {
            if (fastmem) {
                if (at_hi) {
                    addr = at_hi | (uint32_t) hn << 5 | T_A;
                    addr2 = at_lo ? at_lo | (T_A << 5) | T_A : 0;
                } else
                    addr = add_x9_insn(hn, at);
            } else {
                if (at_hi) {
                    put(e, at_hi | (uint32_t) hn << 5 | T_A);
                    if (at_lo) put(e, at_lo | (T_A << 5) | T_A);
                } else
                    add_x9(e, hn, at);
                ra = T_A; g = -1;
            }
            bse = T_E;
        }
        if (fastmem && hf >= 0 && at >= 0 && !(at & ((1 << scale) - 1)) && (at >> scale) < 4096)
            acc = sizeopc | vbit | 0x39000000u | ((uint32_t) (at >> scale) << 10) | ((uint32_t) hf << 5) | (uint32_t) ht;   // ldr/str t, [fold, #at]
        else if (fastmem && hf >= 0 && at >= -256 && at < 256)
            acc = sizeopc | vbit | 0x38000000u | ((uint32_t) at & 0x1ff) << 12 | ((uint32_t) hf << 5) | (uint32_t) ht;     // ldur/stur t, [fold, #at]
        else if (bse == T_E) {
            if (at_hi) {
                put(e, at_hi | (SBA_REG << 5) | T_E);                                          // add x11, x30, #at>>12, lsl #12
                if (at_lo) put(e, at_lo | (T_E << 5) | T_E);                                   // add x11, x11, #at&0xfff
            }
            else if (at >= 0) put(e, 0x91000000u | ((uint32_t) at << 10) | (SBA_REG << 5) | T_E);   // add x11, x30, #at
            else put(e, 0xD1000000u | ((uint32_t) -at << 10) | (SBA_REG << 5) | T_E);         // sub x11, x30, #-at
        }
    }
    unsigned k = window_check(e, ra, g, 1u << scale, !load, spos);
    e->oop[k].addr = addr;
    e->oop[k].addr2 = addr2;
    if (acc) {
        put(e, acc);
        atomic_fetch_add_explicit(&st_folded, 1, memory_order_relaxed);
    } else
        put(e, sizeopc | vbit | 0x38206800u | ((uint32_t) idxr << 16) | ((uint32_t) bse << 5) | (uint32_t) ht);   // ldr/str t, [base, index]
    e->oop[k].own = true;
    e->oop[k].acc = sizeopc | vbit | 0x39000000u | (T_A << 5) | (uint32_t) ht;          // ldr/str t, [x9]
    e->oop[k].back = e->n;
    if (fp && load) vstore(e, V_N, rt);   // the host load zeroed the rest of the register
    if (!fp && load && rt != 31) writeback(e, rt);
    if (wbmode) ldst_wb(e, gn, hn, imm);
    return true;
}
#endif

// LDAR / LDARB / LDARH / STLR / STLRB / STLRH (base only, no offset): the
// host has the same instruction with the same ordering, so the access is the
// guest's word with the base register swapped. Exclusives and the LSE atomics
// share their encoding group and still go to the gadgets.
static bool is_acq_rel(uint32_t x) {
    return (x & 0x3FFFFC00u) == 0x08DFFC00u || (x & 0x3FFFFC00u) == 0x089FFC00u;
}

static bool emit_ldst(struct em *e, uint32_t x, unsigned spos) {
#if ISH_JIT_OPT
    if (emit_ldst_window(e, x, spos))
        return true;
#endif
    if (x & (1u << 26))
        return simd_on && emit_ldst_fp(e, x, spos);
    if (is_acq_rel(x)) {
        unsigned size = x >> 30;
        bool load = (x >> 22) & 1;
        int rt = x & 31, rn = (x >> 5) & 31;
        int gn = rn == 31 ? G_SP : rn;
        int hn = hreg(e, gn);
        put(e, 0xAA0003E0u | ((uint32_t) hn << 16) | T_A);                        // mov x9, xn
        tlb_lookup(e, 1u << size, !load, spos);
        int ht = rt == 31 ? 31 : hreg(e, rt);
        put(e, (x & 0xFFFFFC00u) | (T_A << 5) | (uint32_t) ht);                  // ldar/stlr t, [x9]
        if (load && rt != 31)
            writeback(e, rt);
        return true;
    }
    // --- load/store pair ---
    if ((x & 0x3A000000u) == 0x28000000u) {
        unsigned opc = x >> 30, L = (x >> 22) & 1, idx = (x >> 23) & 3;
        if (opc == 3 || (opc == 1 && !L)) return false;
        unsigned scale = opc == 2 ? 3 : 2;
        int64_t imm = sext((x >> 15) & 0x7f, 7) << scale;
        int rt = x & 31, rt2 = (x >> 10) & 31, rn = (x >> 5) & 31;
        bool wb = idx == 1 || idx == 3;
        if (wb && ((rn == rt && rt != 31) || (rn == rt2 && rt2 != 31))) return false;
        if (L && rt == rt2) return false;
        int gn = rn == 31 ? G_SP : rn;
        int hn = hreg(e, gn);
        if (idx == 1) put(e, 0xAA0003E0u | ((uint32_t) hn << 16) | T_A);       // mov x9, xn (post-index)
        else if (imm >= 0) put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | T_A);
        else put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | T_A);
        tlb_lookup(e, 2u << scale, !L, spos);
        int ht = rt == 31 ? 31 : hreg(e, rt), ht2 = rt2 == 31 ? 31 : hreg(e, rt2);
        // host pair access, signed-offset form, offset 0
        put(e, (x & 0xC0400000u) | 0x29000000u | ((uint32_t) ht2 << 10) | (T_A << 5) | (uint32_t) ht);
        if (L) {
            if (rt != 31) writeback(e, rt);
            if (rt2 != 31) writeback(e, rt2);
        }
        if (wb) {
            if (imm >= 0) put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
            else put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
            writeback(e, gn);
        }
        return true;
    }
    // --- single register ---
    unsigned size = x >> 30, opc = (x >> 22) & 3;
    int rt = x & 31, rn = (x >> 5) & 31;
    int64_t imm = 0;
    int wbmode = 0;   // 0 none, 1 post, 2 pre
    bool regoff = false;
    if ((x & 0x3B000000u) == 0x39000000u) {                       // unsigned offset
        imm = (int64_t) ((x >> 10) & 0xfff) << size;
    } else if ((x & 0x3B200000u) == 0x38000000u) {                // imm9 forms
        unsigned k = (x >> 10) & 3;
        if (k == 2) return false;                                 // unprivileged
        imm = sext((x >> 12) & 0x1ff, 9);
        wbmode = k == 1 ? 1 : k == 3 ? 2 : 0;
    } else if ((x & 0x3B200C00u) == 0x38200800u) {                // register offset
        regoff = true;
    } else {
        return false;
    }
    bool prfm = size == 3 && opc == 2;
    if (!prfm && (opc == 3 && size >= 2)) return false;
    if (size == 3 && opc == 2 && wbmode) return false;
    if (wbmode && rn == rt && rt != 31) return false;
    bool load = opc != 0;
    int gn = rn == 31 ? G_SP : rn;
    int hn = hreg(e, gn);
    if (regoff) {
        int rm = (x >> 16) & 31;
        int hm = rm == 31 ? 31 : hreg(e, rm);
        unsigned option = (x >> 13) & 7, S = (x >> 12) & 1;
        if (!(option & 2)) return false;                          // 32-bit index with option<2 undefined
        put(e, 0x8B200000u | ((uint32_t) hm << 16) | (option << 13) | ((S ? size : 0) << 10) | ((uint32_t) hn << 5) | T_A);
    } else if (wbmode == 1) {
        put(e, 0xAA0003E0u | ((uint32_t) hn << 16) | T_A);
    } else if (imm >= 0) {
        if (imm > 4095) { mov_imm64(e, T_A, (uint64_t) imm); put(e, 0x8B000000u | ((uint32_t) hn << 16) | (T_A << 5) | T_A); }
        else put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | T_A);
    } else {
        put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | T_A);
    }
    if (prfm)
        goto writeback_base;
    tlb_lookup(e, 1u << size, !load, spos);
    {
        int ht = rt == 31 ? 31 : hreg(e, rt);
        put(e, (x & 0xC0C00000u) | 0x39000000u | (T_A << 5) | (uint32_t) ht);   // host access: same size/opc, [x9]
        if (load && rt != 31)
            writeback(e, rt);
    }
writeback_base:
    if (wbmode) {
        if (imm >= 0) put(e, 0x91000000u | ((uint32_t) imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
        else put(e, 0xD1000000u | ((uint32_t) -imm << 10) | ((uint32_t) hn << 5) | (uint32_t) hn);
        writeback(e, gn);
    }
    return true;
}

// Translate one guest instruction. has_mem: set if it may bail out.
static bool emit_insn1(struct em *e, uint32_t x, uint64_t pc, unsigned spos, bool *has_mem);
#if ISH_JIT_OPT
// The guest registers instruction x may write (more than it does is fine).
static uint64_t insn_wr(uint32_t x) {
    uint64_t wr = 1ull << (x & 31);
    if ((x & 31) == 31) wr |= 1ull << G_SP;
    if ((x & 0x0A000000u) == 0x08000000u) {   // loads and stores
        if ((x & 0x3A000000u) == 0x28000000u) {                              // pair
            wr |= 1ull << ((x >> 10) & 31);
            if ((x >> 23) & 1) wr |= 1ull << ((x >> 5) & 31);                // pre/post-index
        } else if ((x & 0x3B200000u) == 0x38000000u && ((x >> 10) & 1)) {   // imm9 pre/post-index
            wr |= 1ull << ((x >> 5) & 31);
        }
        if ((x & 0x3F000000u) == 0x08000000u) wr |= 1ull << ((x >> 16) & 31);   // exclusives, CAS: Rs
        if (((x >> 5) & 31) == 31) wr |= 1ull << G_SP;
    }
    if ((x & 0xBF800000u) == 0x0C800000u || (x & 0xBF800000u) == 0x0D800000u)   // SIMD ld1..4/st1..4 post-index
        wr |= 1ull << ((x >> 5) & 31) | (((x >> 5) & 31) == 31 ? 1ull << G_SP : 0);
    return wr;
}
#endif

static bool emit_insn(struct em *e, uint32_t x, uint64_t pc, unsigned spos, bool *has_mem) {
    bool ok = emit_insn1(e, x, pc, spos, has_mem);
#if ISH_JIT_OPT
    e->chk &= ~insn_wr(x);
    e->foldok &= ~insn_wr(x);
#endif
    return ok;
}
static bool emit_insn1(struct em *e, uint32_t x, uint64_t pc, unsigned spos, bool *has_mem) {
    int wrote = -1;
    e->locked = 0;
    *has_mem = false;
    if (arm64_reserved(x))      // the second of two that the translator took together
        return false;
    if (x == NOP || (x & 0xFFFFF01Fu) == 0xD503201Fu)     // hints
        return true;
    if ((x & 0xFFFFF0FFu) == 0xD50330BFu) {                // dmb: same barrier on the host
        put(e, x);
        return true;
    }
    if ((x & 0xFFFFF0FFu) == 0xD503309Fu || (x & 0xFFFFF0FFu) == 0xD50330DFu) {   // dsb / isb: dmb ish, as the gadget
        put(e, 0xD5033BBFu);
        return true;
    }
    if ((x & 0x5E000000u) == 0x1E000000u && simd_on && emit_fp_scalar(e, x))   // scalar floating point
        return !e->fail;
    if ((x & 0x0E000000u) == 0x0E000000u && (x & 0x5F000000u) != 0x1F000000u && simd_on) {   // SIMD data processing (not fmadd &c.)
        if (emit_simd(e, x)) return !e->fail;
    }
    if ((x & 0x9F000000u) == 0x10000000u || (x & 0x9F000000u) == 0x90000000u) {   // adr / adrp
        int rd = x & 31;
        int64_t imm = sext(((x >> 5) & 0x7ffff) << 2 | ((x >> 29) & 3), 21);
        uint64_t v = (x & 0x80000000u) ? (pc & ~0xfffULL) + ((uint64_t) imm << 12) : pc + (uint64_t) imm;
        if (rd == 31) return true;
        int h = hreg(e, rd);
        mov_guest_ref(e, h, v, T_Q);
        writeback(e, rd);
        return true;
    }
    if ((x & 0xFFFFFFE0u) == 0xD53BE040u || (x & 0xFFFFFFE0u) == 0xD53BE000u) {   // mrs cntvct_el0 / cntfrq_el0: the host's, as the gadget reads them
        int rt = x & 31;
        if (rt == 31) return true;
        int h = hreg(e, rt);
        put(e, (x & ~0x1Fu) | (uint32_t) h);
        writeback(e, rt);
        return true;
    }
    if (((x & 0xFFFFFFC0u) == 0xD53B4400u || (x & 0xFFFFFFC0u) == 0xD51B4400u) && simd_on) {   // mrs/msr fpcr (op2 0) / fpsr (op2 1): the guest's words in cpu_state
        int rt = x & 31;
        bool read = (x & 0x00200000u) != 0;
        unsigned off = (unsigned) (x & 0x20 ? offsetof(struct cpu_state, fpsr) : offsetof(struct cpu_state, fpcr));
        if (read && rt == 31) return true;
        int h = rt == 31 ? 31 : hreg(e, rt);
        put(e, (read ? 0xB9400000u : 0xB9000000u) | ((off / 4) << 10) | (1u << 5) | (uint32_t) h);   // ldr/str wh, [x1, #off]
        if (read) writeback(e, rt);
        return true;
    }
    if ((x & 0xFFFFFFE0u) == 0xD53BD040u || (x & 0xFFFFFFE0u) == 0xD51BD040u) {   // mrs/msr tpidr_el0
        int rt = x & 31;
        bool read = (x & 0x00200000u) != 0;
        int h = rt == 31 ? 31 : hreg(e, rt);
        put(e, (read ? 0xF9400000u : 0xF9000000u) | ((CPU_tls_ptr / 8) << 10) | (1u << 5) | (uint32_t) h);
        if (read && rt != 31) writeback(e, rt);
        return true;
    }
    uint32_t out;
    bool rflags = false, wflags = false;
    if ((x & 0x1F000000u) == 0x11000000u) {                // add/sub immediate
        bool S = (x >> 29) & 1;
        out = remap(e, x, S ? F_ZR : F_SP, F_SP, F_NONE, F_NONE, false, &wrote);
        wflags = S;
    } else if ((x & 0x1F800000u) == 0x12000000u) {         // logical immediate
        bool S = ((x >> 29) & 3) == 3;
        out = remap(e, x, S ? F_ZR : F_SP, F_ZR, F_NONE, F_NONE, false, &wrote);
        wflags = S;
    } else if ((x & 0x1F800000u) == 0x12800000u) {         // move wide
        unsigned opc = (x >> 29) & 3;
        if (opc == 1) return false;
        out = remap(e, x, F_ZR, F_NONE, F_NONE, F_NONE, opc == 3, &wrote);
    } else if ((x & 0x1F800000u) == 0x13000000u) {         // bitfield
        unsigned opc = (x >> 29) & 3;
        if (opc == 3) return false;
        out = remap(e, x, F_ZR, F_ZR, F_NONE, F_NONE, opc == 1, &wrote);
    } else if ((x & 0x7FA00000u) == 0x13800000u) {         // extr
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
    } else if ((x & 0x1F000000u) == 0x0A000000u) {         // logical shifted register
        bool S = ((x >> 29) & 3) == 3;
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
        wflags = S;
    } else if ((x & 0x1F200000u) == 0x0B000000u) {         // add/sub shifted register
        if (((x >> 22) & 3) == 3) return false;
        bool S = (x >> 29) & 1;
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
        wflags = S;
    } else if ((x & 0x1FE00000u) == 0x0B200000u) {         // add/sub extended register
        bool S = (x >> 29) & 1;
        out = remap(e, x, S ? F_ZR : F_SP, F_SP, F_ZR, F_NONE, false, &wrote);
        wflags = S;
    } else if ((x & 0x1FE0FC00u) == 0x1A000000u) {         // adc/sbc
        bool S = (x >> 29) & 1;
        rflags = true;
        wflags = S;
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
    } else if ((x & 0x1FE00800u) == 0x1A800000u) {         // conditional select
        rflags = true;
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
    } else if ((x & 0x1FE00010u) == 0x1A400000u) {         // conditional compare (reg / imm)
        rflags = wflags = true;
        bool immf = (x >> 11) & 1;
        out = remap(e, x, F_NONE, F_ZR, immf ? F_NONE : F_ZR, F_NONE, false, &wrote);
    } else if ((x & 0x7FE00000u) == 0x1AC00000u) {         // dp 2 source (32 and 64 bit)
        unsigned op = (x >> 10) & 0x3f;
        // udiv sdiv lslv lsrv asrv rorv crc32*; not pacga/subp/etc.
        if (!((op >= 2 && op <= 3) || (op >= 8 && op <= 11) || (op >= 16 && op <= 23))) return false;
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_NONE, false, &wrote);
    } else if ((x & 0x7FFF0000u) == 0x5AC00000u) {         // dp 1 source (opcode2 = 0: rbit/rev/clz/cls)
        if (((x >> 10) & 0x3f) > 5) return false;
        out = remap(e, x, F_ZR, F_ZR, F_NONE, F_NONE, false, &wrote);
    } else if ((x & 0x1F000000u) == 0x1B000000u) {         // data-processing 3 source
        out = remap(e, x, F_ZR, F_ZR, F_ZR, F_ZR, false, &wrote);
    } else if ((x & 0x0A000000u) == 0x08000000u) {         // loads and stores
        if ((x & 0x3F000000u) == 0x08000000u && !is_acq_rel(x)) return false;   // exclusives / atomics
        *has_mem = true;
        return emit_ldst(e, x, spos);
    } else {
        return false;
    }
    if (rflags && !e->hflags) load_flags(e);
    put(e, out);
    if (wflags) {
        store_flags(e);
        e->hflags = true;
    }
    if (wrote >= 0) writeback(e, wrote);
    return true;
}

// Loop blocks, for jit_crash_sync(): inside [lo, hi) guest register promo_g[i]
// lives in host register promo_h[i] and donor_g[i] is in cpu_state.
struct loopmap { uintptr_t lo, hi; uint8_t n; int8_t g[8], d[8], h[8]; };
static struct loopmap *loopmaps;
static unsigned nloopmaps, cap_loopmaps;
static pthread_mutex_t loopmap_lock = PTHREAD_MUTEX_INITIALIZER;

static void loopmap_add(uintptr_t lo, uintptr_t hi, const struct em *e) {
    pthread_mutex_lock(&loopmap_lock);
    if (nloopmaps == cap_loopmaps) {
        unsigned cap = cap_loopmaps ? 2 * cap_loopmaps : 1024;
        struct loopmap *m = realloc(loopmaps, cap * sizeof(*m));
        if (!m) { pthread_mutex_unlock(&loopmap_lock); return; }
        loopmaps = m;
        cap_loopmaps = cap;
    }
    struct loopmap *m = &loopmaps[nloopmaps++];
    m->lo = lo; m->hi = hi; m->n = e->npromo;
    memcpy(m->g, e->promo_g, 8); memcpy(m->d, e->donor_g, 8); memcpy(m->h, e->promo_h, 8);
    pthread_mutex_unlock(&loopmap_lock);
}

static struct rec_seg *record_segment(const struct em *e) {
    struct rec_seg *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->words = malloc(4 * e->n);
    r->rel = malloc(sizeof(*r->rel) * (e->nrel + 1));
    if (!r->words || !r->rel) {
        free(r->words);
        free(r->rel);
        free(r);
        return NULL;
    }
    r->nwords = e->n;
    memcpy(r->words, e->buf, 4 * e->n);
    r->nrel = e->nrel;
    memcpy(r->rel, e->rel, sizeof(*r->rel) * e->nrel);
    for (int i = 0; i < FIBER_LINKS; i++)
        r->link_at[i] = e->link_at[i];
    r->loop = e->loop;
    r->loop_head = e->loop_head;
    r->body_end = e->body_end;
    r->npromo = e->npromo;
    memcpy(r->promo_g, e->promo_g, 8);
    memcpy(r->donor_g, e->donor_g, 8);
    memcpy(r->promo_h, e->promo_h, 8);
    return r;
}

// Resolve stub branches and append stubs: x28 = &code[spos + 1]; b code[spos].
// Returns the installed code, NULL if the segment could not be installed.
#if ISH_JIT_OPT
// fastmem: for each word of the code region, where the slow path of the access
// there starts (word index + 1), 0 for anything else; the top bits count the
// faults that went there (FM_COUNT). jit_fastmem_fault() looks the faulting
// access up here. And for the word behind each lookup in the TLB, where the stub
// of its unit starts (FM_STUB): the access is at most FM_NEAR words from there.
static uint32_t *fm_shadow;
#define FM_IDX 0x1ffffffu      // 32M words: 128MB of code
#define FM_COUNT (1u << 25)
#define FM_STUB (127 * FM_COUNT)
#define FM_NEAR 6
#define FM_PATCH 8             // faults sent to the slow path before the access goes there for good

static void fm_record(struct em *e, uint8_t *dst, const unsigned *stub_pos, const unsigned *stub_at, unsigned nstubs) {
    if (!fm_shadow)
        return;
    uintptr_t base = (uintptr_t) (dst - region) / 4;
    for (unsigned i = 0; i < e->nlook; i++)
        for (unsigned s = 0; s < nstubs; s++)
            if (stub_pos[s] == e->look[i].spos)
                __atomic_store_n(&fm_shadow[base + e->look[i].at], (uint32_t) (base + stub_at[s] + 1) | FM_STUB, __ATOMIC_RELEASE);
    for (unsigned i = 0; fastmem && i < e->nfm; i++)
        __atomic_store_n(&fm_shadow[base + e->fm[i].acc], (uint32_t) (base + e->fm[i].slow + 1), __ATOMIC_RELEASE);
}

#if ISH_SBA   // the window's alias
#ifdef __APPLE__
#define FM_PC(uc) ((uc)->uc_mcontext->__ss.__pc)
#define FM_X(uc, i) ((uc)->uc_mcontext->__ss.__x[i])
#define FM_FAR(uc) ((uc)->uc_mcontext->__es.__far)
#define FM_WRITE(uc) (((uc)->uc_mcontext->__es.__esr & 0x40) != 0)
#else
#define FM_PC(uc) ((uc)->uc_mcontext.pc)
#define FM_X(uc, i) ((uc)->uc_mcontext.regs[i])
#define FM_FAR(uc) ((uc)->uc_mcontext.fault_address)
#define FM_WRITE(uc) ((fm_linux_esr(uc) & 0x40) != 0)
// The ESR of the fault, from the esr_context record Linux leaves in the
// signal frame; 0 (a read) if there is none.
static uint64_t fm_linux_esr(ucontext_t *uc) {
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
            return esr;
        }
        p += size;
    }
    return 0;
}
#endif
bool jit_fastmem_fault(void *ucontext) {
    ucontext_t *uc = ucontext;
    uintptr_t pc = FM_PC(uc);
    if (!fm_shadow || pc < (uintptr_t) region || pc >= (uintptr_t) region + REGION_SIZE)
        return false;
    uint32_t *sh = &fm_shadow[(pc - (uintptr_t) region) / 4];
    uint32_t ent = __atomic_load_n(sh, __ATOMIC_ACQUIRE);
    if (!(ent & FM_IDX) || ent >= FM_STUB) {
        // An access that found its page in the TLB: that may be stale, or the page of
        // a file that was cut. The gadget does it again, and faults in a place that
        // is known (cpu_recover_fault()); so far the guest's registers are as before.
        for (unsigned back = 0; back <= FM_NEAR && sh - back >= fm_shadow; back++) {
            ent = __atomic_load_n(sh - back, __ATOMIC_ACQUIRE);
            if (ent >= FM_STUB) {
                FM_PC(uc) = (uintptr_t) region + 4 * (uintptr_t) ((ent & FM_IDX) - 1);
                return true;
            }
        }
        return false;
    }
    if (!fastmem)
        return false;
    uintptr_t far = FM_FAR(uc);
    if (poll_on && far == FM_X(uc, 15) && far) {
        // a poll of a page a poke made unreadable: the edge's slow path, which
        // leaves for the run loop; that makes the page readable again
        struct cpu_state *cpu = (struct cpu_state *) FM_X(uc, 1);
        if ((uintptr_t) cpu->poll_page == far) {
            __atomic_store_n(&cpu->poll_dis, true, __ATOMIC_RELEASE);
            atomic_fetch_add_explicit(&st_poll_faults, 1, memory_order_relaxed);
            FM_PC(uc) = (uintptr_t) region + 4 * (uintptr_t) ((ent & FM_IDX) - 1);
            return true;
        }
    }
    // x2 = &tlb->entries in native code
    struct tlb *tlb = (struct tlb *) (FM_X(uc, 2) - offsetof(struct tlb, entries));
    uintptr_t xb = (uintptr_t) tlb->sba_xbase;
    if (!xb || far < xb - SBA_GUARD || far >= xb + SBA_SPAN + SBA_CHUNK + SBA_GUARD)
        return false;
    bool write = FM_WRITE(uc);
    // In a guard (a bounded offset or index on a base the check passed): the
    // TLB path decides. In the alias: open the page, or the same.
    if (far >= xb && far < xb + SBA_SPAN + SBA_CHUNK &&
            sba_fault(container_of(tlb->mmu, struct mem, mmu), far - xb, write))
        return true;   // opened: run the access again
    uintptr_t slow = (uintptr_t) region + 4 * (uintptr_t) ((ent & FM_IDX) - 1);
    uint32_t n = ent / FM_COUNT + 1;
    if (n < 127)
        __atomic_store_n(sh, (ent & FM_IDX) | n * FM_COUNT, __ATOMIC_RELAXED);
    if (n == FM_PATCH)   // keeps faulting (a host page the guest shares out): the slow path from now on
        patch_insn((uint32_t *) pc, ENC_B((int64_t) slow - (int64_t) pc));
    FM_PC(uc) = slow;
    return true;
}
#endif   // ISH_SBA
#endif

// ---- poll pages (poll_on) ----
static pthread_mutex_t poll_lock = PTHREAD_MUTEX_INITIALIZER;
static void **poll_free;
static unsigned npoll_free, cap_poll_free;
static size_t poll_page_size;

// A page is never unmapped: a poke to a task that is gone may still
// mprotect() it, which must not hit whatever took its place.
void *jit_poll_alloc(void) {
    // Before jit_init() (the first task is made before any code runs) there
    // is no page yet: jit_poll_ready() gets one before native code runs.
    if (!poll_on)
        return NULL;
    pthread_mutex_lock(&poll_lock);
    void *p = NULL;
    if (npoll_free) {
        p = poll_free[--npoll_free];
        mprotect(p, poll_page_size, PROT_READ);
    }
    pthread_mutex_unlock(&poll_lock);
    if (!p) {
        // Written once, so that it is a page of its own: a read-only
        // anonymous page is the kernel's shared zero page, whose loads a
        // Linux VM on an M4 ran markedly slower than the counting it replaces.
        p = mmap(NULL, poll_page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED)
            return NULL;
        *(volatile uint8_t *) p = 1;
        mprotect(p, poll_page_size, PROT_READ);
    }
    return p;
}

void jit_poll_free(void *page) {
    if (!page)
        return;
    pthread_mutex_lock(&poll_lock);
    if (npoll_free == cap_poll_free) {
        unsigned cap = cap_poll_free ? 2 * cap_poll_free : 64;
        void **n = realloc(poll_free, cap * sizeof(*n));
        if (n) { poll_free = n; cap_poll_free = cap; }
    }
    if (npoll_free < cap_poll_free)
        poll_free[npoll_free++] = page;
    pthread_mutex_unlock(&poll_lock);
}

void jit_poll_ready(struct cpu_state *cpu) {
    if (poll_on && !cpu->poll_page) {
        cpu->poll_page = jit_poll_alloc();
    }
}

void jit_poll_disarm(struct cpu_state *cpu) {
    void *p = __atomic_load_n(&cpu->poll_page, __ATOMIC_ACQUIRE);
    if (poll_on && p)
        mprotect(p, poll_page_size, PROT_NONE);
}

void jit_poll_arm(struct cpu_state *cpu) {
    if (poll_on && cpu->poll_page && __atomic_exchange_n(&cpu->poll_dis, false, __ATOMIC_ACQ_REL))
        mprotect(cpu->poll_page, poll_page_size, PROT_READ);
}

static uint8_t *finish_native(struct em *e, struct fiber_block *b, uintptr_t orig_first, unsigned first_pos) {
#if ISH_JIT_OPT
    set_role(e, ROLE_TLB);
    emit_mid_edges(e, b);
    emit_window_slow_paths(e);
    // polls: their faults are looked up like the window accesses' (fm_record())
    for (unsigned k = 0; k < e->npoll && !e->fail; k++) {
        if (e->poll[k].slow == ~0u || e->nfm == sizeof(e->fm) / sizeof(e->fm[0])) { atomic_fetch_add_explicit(&st_poll_unset, 1, memory_order_relaxed); e->fail = true; break; }
        e->fm[e->nfm].acc = e->poll[k].acc;
        e->fm[e->nfm++].slow = e->poll[k].slow;
    }
    if (e->fail) return NULL;
#endif
    // one stub per distinct stream position
    unsigned stub_pos[256], stub_at[256], ns = 0;
    for (unsigned i = 0; i < e->nfix; i++) {
        if (e->fix[i].kind == 4)
            continue;
        unsigned s;
        for (s = 0; s < ns && stub_pos[s] != e->fix[i].spos; s++) {}
        if (s == ns) {
            if (ns == 256) return NULL;
            stub_pos[ns++] = e->fix[i].spos;
        }
    }
    set_role(e, ROLE_SLOW);
    for (unsigned s = 0; s < ns; s++) {
        stub_at[s] = e->n;
        if (e->loop && stub_pos[s] < e->promo_end) emit_canon(e);
        if (n_pinned) set_last_block(e, b);
        set_pc_const(e, b->addr);   // linked entries skip the pc store
        mov_block_addr(e, 28, code_off(stub_pos[s] + 1));
        // x8 is free at a gadget boundary. The first unit's gadget is now
        // replaced by this code; every other one is still in the stream.
        if (pic_on && stub_pos[s] != first_pos) {
            ldr_block(e, 8, code_off(stub_pos[s]));
            emit_exit_x8(e);
        } else {
            emit_exit(e, stub_pos[s] == first_pos ? orig_first : b->code[stub_pos[s]]);
        }
    }
    uint8_t *dst = e->fail ? NULL : region_alloc(e->n * 4);
    if (!dst)
        return NULL;
    for (unsigned i = 0; i < e->nfix; i++) {
        if (e->fix[i].kind == 4) {   // absolute target (a shared stub)
            int64_t d = (int64_t) e->fix[i].abs - (int64_t) ((uintptr_t) dst + 4 * e->fix[i].at);
            if (!fits(d >> 2, 26)) return NULL;
            e->buf[e->fix[i].at] = ENC_B(d);
            if (e->record) {
                unsigned n = e->n;
                e->n = e->fix[i].at;
                add_rel(e, REL_EXIT, e->fix[i].stub);
                e->n = n;
                if (e->fail) return NULL;
            }
            continue;
        }
        unsigned s;
        for (s = 0; stub_pos[s] != e->fix[i].spos; s++) {}
        int64_t d = 4 * ((int64_t) stub_at[s] - (int64_t) e->fix[i].at);
        uint32_t enc;
        if (e->fix[i].kind == 0) enc = ENC_B(d);
        else {
            if (!fits(d >> 2, 19)) return NULL;
            if (e->fix[i].kind == 3)
                enc = 0xB5000000u | ((uint32_t) (d >> 2) & 0x7ffff) << 5 | T_P;                      // cbnz x8
            else
                enc = 0x54000000u | ((uint32_t) (d >> 2) & 0x7ffff) << 5 | (e->fix[i].kind == 1 ? 1u : 8u);  // ne / hi
        }
        e->buf[e->fix[i].at] = enc;
    }
    install_code(dst, e->buf, e->n);
#if ISH_JIT_OPT
    fm_record(e, dst, stub_pos, stub_at, ns);
#endif
    if (e->loop) {
        b->native_loop = (uint32_t *) (dst + 4 * e->loop_head);
        loopmap_add((uintptr_t) b->native_loop, (uintptr_t) dst + 4 * e->body_end, e);
        atomic_fetch_add_explicit(&st_loops, 1, memory_order_relaxed);
    }
    for (int i = 0; i < FIBER_LINKS; i++)
        if (e->link_at[i] >= 0) {
            b->native_link[i] = (uint32_t *) (dst + 4 * e->link_at[i]);
            b->native_link_orig[i] = e->buf[e->link_at[i]];
        }
    if (e->record)
        e->last_rec = record_segment(e);
    b->code[first_pos] = (uintptr_t) dst;
    if (first_pos == 0 && n_pinned)
        __atomic_store_n(&b->native_entry, (uintptr_t) dst + entry_off(), __ATOMIC_RELEASE);
    return dst;
}



// *site: expected -> v, atomically; false if it held something else.
static bool claim_u64(uint64_t *site, uint64_t expected, uint64_t v) {
    if (__atomic_load_n(site, __ATOMIC_ACQUIRE) != expected)
        return false;
#if TARGET_OS_OSX
    bool was_writable = jit_writable;
#endif
    jit_write_begin();
    bool ok = __atomic_compare_exchange_n((uint64_t *) ((uint8_t *) site + rw_delta), &expected, v, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#if TARGET_OS_OSX
    if (!was_writable)
        jit_exec_ready();
#endif
    return ok;
}

// Where a direct link from `from` to `to` goes: the hot entry within one
// module context, else the cross-module entry (which loads x29; x9 holds the
// slot, i.e. to's &code[0]). 0: `to` has no native code.

static uintptr_t link_target(struct fiber_block *from, struct fiber_block *to) {
    uintptr_t entry = __atomic_load_n(&to->native_entry, __ATOMIC_ACQUIRE);
    if (!entry)
        return 0;
    return to->jit_ctx == from->jit_ctx ? entry + 4 : entry;
}

#if ISH_JIT_OPT
// The conditional branch of a block end that jumps to this link site (site[3]
// words before it, see emit_block_end()) goes to the link's target itself:
// one taken branch instead of two. Like the link it is never undone; the slot
// check and the cycle count it skips at the site were done before it.
static void link_cond(uint32_t *site, uintptr_t target) {
    uint32_t back = site[3];
    if (!back || back > 0xffff)
        return;
    uint32_t *c = site - back, w = *c;
    bool tbz = (w & 0x7E000000u) == 0x36000000u;
    int64_t d = ((int64_t) target - (int64_t) (uintptr_t) c) >> 2;
    if (!fits(d, tbz ? 14 : 19))
        return;
    if (tbz)
        patch_insn(c, (w & ~(0x3fffu << 5)) | ((uint32_t) d & 0x3fff) << 5);
    else
        patch_insn(c, (w & ~(0x7ffffu << 5)) | ((uint32_t) d & 0x7ffff) << 5);
    atomic_fetch_add_explicit(&st_cond_links, 1, memory_order_relaxed);
}
#endif

// PIC code is shared: every block with the same translation (in this and
// other address spaces) has the same direct-link site. So deciding a chain
// and claiming the site are one step: a successor may be chained only once
// the site's literal names its code, since any block that claims the site
// later would take the branch in every chain made while it was unlinked.
bool jit_chain_ok(struct fiber_block *from, int i, struct fiber_block *to) {
    if (!pic_on || !from->native_link[i])
        return true;
    uint32_t *site = from->native_link[i];
    bool writable = (uintptr_t) site >= (uintptr_t) region && (uintptr_t) site < (uintptr_t) region + REGION_SIZE;
    uint64_t lit = __atomic_load_n((uint64_t *) (site + 1), __ATOMIC_ACQUIRE);
    if (lit == LINK_UNSET && (!writable || link_off))
        return true;   // never linked (read-only AOT code, or links off): the branch falls through
    uintptr_t target = link_target(from, to);
    if (!target)
        return false;
    int64_t d = (int64_t) target - (int64_t) (uintptr_t) site;
    if (lit == LINK_UNSET) {
        if (fits(d >> 2, 26) && claim_u64((uint64_t *) (site + 1), LINK_UNSET, (uint64_t) d)) {
            patch_insn(site, ENC_B(d));
            atomic_fetch_add_explicit(&st_links, 1, memory_order_relaxed);
#if ISH_JIT_OPT
            link_cond(site, target);
#endif
            return true;
        }
        lit = __atomic_load_n((uint64_t *) (site + 1), __ATOMIC_ACQUIRE);
    }
    return lit == (uint64_t) d;
}

bool jit_chain_refused(struct fiber_block *from, int i, struct fiber_block *to) {
    // The slot stays unchained (bit 63, the guest address below: the gadgets
    // and the run loop read it as before); bit 62 tells from's native code to
    // enter the successor recorded in from's context slot instead.
    struct jit_ctx *ctx = from->jit_ctx;
    if (!pic_on || !ctx || !from->native_link[i] || !from->jump_ip[i] ||
        __atomic_load_n(&ctx->slot[from->jit_idx].blk, __ATOMIC_ACQUIRE) != from)
        return false;
    __atomic_store_n(&ctx_far(ctx, from->jit_idx)->alt[i], (uintptr_t) to->code, __ATOMIC_RELEASE);
    __atomic_store_n(from->jump_ip[i], *from->jump_ip[i] | 1ULL << 62, __ATOMIC_RELEASE);
#if ISH_JIT_OPT
    __atomic_store_n(&ctx->slot[from->jit_idx].mir[i], *from->jump_ip[i], __ATOMIC_RELEASE);
#endif
    return true;
}

#if ISH_JIT_OPT
// The slot's mirror in the context, after the slot changed (jit_link(),
// jit_unlink()). Only while the block owns its index: another owner's native
// code reads the mirror as its own slot.
static void mirror_slot(struct fiber_block *from, int i, uintptr_t v) {
    struct jit_ctx *ctx = from->jit_ctx;
    if (!pic_on || !ctx || !from->jump_ip[i] ||
        __atomic_load_n(&ctx->slot[from->jit_idx].blk, __ATOMIC_ACQUIRE) != from)
        return;
    __atomic_store_n(&ctx->slot[from->jit_idx].mir[i], v, __ATOMIC_RELEASE);
}
#else
#define mirror_slot(from, i, v) ((void) 0)
#endif

void jit_link(struct fiber_block *from, int i, struct fiber_block *to) {
    if (pic_on)
        mirror_slot(from, i, (uintptr_t) to->code);   // the slot was just chained to it
    if (!from->native_link[i] || link_off)
        return;
    if (pic_on)
        return;   // jit_chain_ok() claimed the site, if it could, as it allowed the chain
    uintptr_t entry = to->code[0], target = entry + 4 * (uintptr_t) prologue_words;
    if (from->native_loop && (from->old_jump_ip[i] & ~(1ull << 63)) == from->addr) {
        // back edge of a loop block: only into its own loop head (registers
        // promoted); a replacement block for the same address gets the slow path
        if (to != from)
            return;
        target = (uintptr_t) from->native_loop;
    } else if (entry < (uintptr_t) region || entry >= (uintptr_t) region + REGION_SIZE) {
        return;   // successor starts in the gadget world
    }
    int64_t d = (int64_t) target - (int64_t) (uintptr_t) from->native_link[i];
    if (!fits(d >> 2, 26))
        return;
    patch_insn(from->native_link[i], ENC_B(d));
    atomic_fetch_add_explicit(&st_links, 1, memory_order_relaxed);
}

// Before the slot goes back to its unchained value (fiber_block_free()).
void jit_unlink(struct fiber_block *from, int i) {
    if (pic_on) {
        mirror_slot(from, i, from->old_jump_ip[i]);
        // PIC links are guarded, never undone; a refused successor goes away
        struct jit_ctx *ctx = from->jit_ctx;
        if (ctx && __atomic_load_n(&ctx->slot[from->jit_idx].blk, __ATOMIC_ACQUIRE) == from)
            __atomic_store_n(&ctx_far(ctx, from->jit_idx)->alt[i], 0, __ATOMIC_RELEASE);
        return;
    }
    if (!from->native_link[i])
        return;
    patch_insn(from->native_link[i], from->native_link_orig[i]);
}

// ---- block ends ----

// Patch the branch at `at` (b.cond / cbz / tbz / b) to jump to the current end.
static void patch_here(struct em *e, unsigned at) {
    e->vlast_at = 0;   // reached from elsewhere, too: vload()
    if (at & POLL_AT) {   // a poll (emit_count()): its fault comes here
        if ((at & ~POLL_AT) < e->npoll)
            e->poll[at & ~POLL_AT].slow = e->n;
        return;
    }
    // A full buffer makes put() fail and leaves `at` == n: buf[n] is past the
    // end (it is e->n itself), so never patch then; the segment is dropped.
    if (e->fail || at >= e->n) {
        e->fail = true;
        return;
    }
    int64_t d = (int64_t) e->n - (int64_t) at;   // words
    uint32_t x = e->buf[at];
    if ((x & 0x7E000000u) == 0x36000000u) {                                     // tbz/tbnz
        if (!fits(d, 14)) { e->fail = true; return; }
        e->buf[at] = (x & ~(0x3fffu << 5)) | ((uint32_t) d & 0x3fff) << 5;
    } else if ((x & 0x7C000000u) == 0x14000000u) {                              // b
        e->buf[at] = (x & 0xFC000000u) | ((uint32_t) d & 0x3ffffff);
    } else {                                                                    // b.cond, cbz
        if (!fits(d, 19)) { e->fail = true; return; }
        e->buf[at] = (x & ~(0x7ffffu << 5)) | ((uint32_t) d & 0x7ffff) << 5;
    }
}

// x28 = successor's code stream (block->code or a mid-block slot). Dispatch
// into it: native entries are entered hot (skipping the pinned-register
// prologue), anything else gets the pinned registers stored first.
static void emit_native_dispatch_ex(struct em *e, bool block_start);
static void emit_native_dispatch(struct em *e) { emit_native_dispatch_ex(e, false); }

// block_start: x28 points at a successor's code[0]; if that block is not
// native, record it as last_block for the run loop (native blocks set
// last_block themselves on the way out).
static void emit_native_dispatch_ex(struct em *e, bool block_start) {
    put(e, 0xF8408788u);                                         // ldr x8, [x28], #8
    if (n_pinned == 0) {
        put(e, 0xD61F0100u);                                     // br x8
        return;
    }
    mov_host_ptr(e, 10, region);
    put(e, 0xCB0A010Au);                                         // sub x10, x8, x10
    put(e, 0xD35BFD4Au);                                         // lsr x10, x10, #27  (region < 128MB)
    unsigned cold = e->n; put(e, 0xB500000Au);                   // cbnz x10, cold
    if (pic_on && block_start) {
        put(e, 0x91000108u | ((uint32_t) (4 * (prologue_words - 1)) << 10));   // add x8, x8, #cross-module entry
        put(e, 0xD1002389u);                                     // sub x9, x28, #8
        enter_native(e);
    } else {
        put(e, 0x91000108u | ((uint32_t) (4 * prologue_words) << 10));   // add x8, x8, #hot entry
        put(e, 0xD61F0100u);                                     // br x8
    }
    patch_here(e, cold);
    if (block_start) {
        put(e, 0xD1000000u | ((FIBER_BLOCK_code + 8) << 10) | (28u << 5) | 10);   // sub x10, x28, #code+8
        if (n_pinned)
            put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 10);   // str x10, [x1, #last_block]
        put(e, 0xF9400000u | ((FIBER_BLOCK_addr / 8) << 10) | (10u << 5) | 11);  // ldr x11, [x10, #addr]
        put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);             // str x11, [x1, #pc]
        // Heat (ISH_JIT_HOT > 1): the run loop counts the entries of a block
        // that waits to get hot, but a block entered from native code this
        // way runs its gadgets without the run loop seeing it. Count it here
        // and go through the run loop every 16th time, so that it gets its
        // translation (jit_block_heat_due()); with cycle counting the count
        // wrapping on the edge used to get it there, polls never leave.
        put(e, 0x79400000u | ((offsetof(struct fiber_block, jit_heat) / 2) << 10) | (10u << 5) | 11);   // ldrh w11, [x10, #jit_heat]
        put(e, 0x1100056Bu);                                                     // add w11, w11, #1
        put(e, 0x79000000u | ((offsetof(struct fiber_block, jit_heat) / 2) << 10) | (10u << 5) | 11);   // strh w11, [x10, #jit_heat]
        put(e, 0x12000D6Cu);                                                     // and w12, w11, #0xf
        unsigned gadgets = e->n; put(e, 0x3500000Cu);                            // cbnz w12, gadgets
        emit_exit(e, (uintptr_t) jit_fiber_ret);                                 // the run loop: hot now?
        patch_here(e, gadgets);
    }
    emit_exit_x8(e);                                             // not native: store, br x8
}

// Leave the block through code-stream slot `slot` exactly like inline_chain:
// chained -> count the cycle, check poke, set last_block, dispatch into the
// successor; unchained -> hand the guest PC back to the run loop.
// self_loop: the taken back edge of a loop block (e->loop). Linked, it goes to
// the loop head with the promoted registers in place; every other way out
// swaps them back first.
static void emit_refused_edge(struct em *e, unsigned generic, int link);

// Install the stub in e as stubs[id] (its branches to other stubs resolved)
// and keep its words and relocations for the recording's header.
static void install_stub(struct em *e, int id) {
    uint8_t *dst = e->fail ? NULL : region_alloc(e->n * 4);
    if (!dst)
        return;
    for (unsigned i = 0; i < e->nfix; i++) {
        int64_t d = (int64_t) e->fix[i].abs - (int64_t) ((uintptr_t) dst + 4 * e->fix[i].at);
        if (e->fix[i].kind != 4 || !e->fix[i].abs || !fits(d >> 2, 26))
            return;
        e->buf[e->fix[i].at] = ENC_B(d);
        unsigned n = e->n;
        e->n = e->fix[i].at;
        add_rel(e, REL_EXIT, e->fix[i].stub);
        e->n = n;
    }
    if (e->fail)
        return;
    install_code(dst, e->buf, e->n);
    stub_rec[id] = record_segment(e);
    stubs[id] = (uintptr_t) dst;
}

// PIC with pinned registers: the slow paths of a block end (see
// emit_chain_outlined()), as emit_chain_ex() has them inline.
static void make_stubs(void) {
    struct em *e = calloc(1, sizeof(*e));
    if (!e)
        return;
    int ne = (int) offsetof(struct fiber_block, native_entry) - FIBER_BLOCK_code;
    int boff = FIBER_BLOCK_addr - FIBER_BLOCK_code;
    for (int id = STUB_GENERIC; id < NSTUBS; id++) {
        memset(e, 0, sizeof(*e));
        LINKS_RESET(e);
        if (id == STUB_GENERIC) {
            put(e, 0xF8400000u | ((uint32_t) (ne & 0x1ff) << 12) | (9u << 5) | 8);       // ldur x8, [x9, #native_entry-code]
            unsigned slow = e->n; put(e, 0xB4000008u);                                   // cbz x8, slow
            enter_native(e);
            patch_here(e, slow);
            put(e, 0xF8400000u | ((uint32_t) (boff & 0x1ff) << 12) | (9u << 5) | 11);    // ldur x11, [x9, #addr-code]
            put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
            put(e, 0xAA0903FCu);                                                         // mov x28, x9
            emit_native_dispatch_ex(e, true);
        } else if (id == STUB_POKE) {
            put(e, 0xF8400000u | ((uint32_t) (boff & 0x1ff) << 12) | (9u << 5) | 11);    // ldur x11, [x9, #addr-code]
            put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
            put(e, 0xD1000000u | (FIBER_BLOCK_code << 10) | (9u << 5) | 8);              // sub x8, x9, #code
            put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);        // str x8, [x1, #last_block]
            put(e, 0xAA0903FCu);                                                         // mov x28, x9
            emit_exit(e, (uintptr_t) jit_fiber_ret);
        } else {
            // refused (emit_refused_edge()): x9 = far[idx].alt[link] if set, enter it
            put(e, 0x1200094Bu);                                                         // and w11, w10, #7 (LINK_BITS)
            put(e, 0x51001D68u);                                                         // sub w8, w11, #7 (LINK_NONE)
            unsigned plain1 = e->n; put(e, 0x34000008u);                                 // cbz w8, plain
            unsigned plain2 = e->n; put(e, 0xB6F00009u);                                 // tbz x9, #62, plain
            put(e, 0x53037D4Cu);                                                         // lsr w12, w10, #3 (LINK_BITS)
            put(e, 0x8B0C0FECu);                                                         // add x12, xzr, x12, lsl #3 (idx * CTX_FAR / 8)
            put(e, 0xCB0C0FACu);                                                         // sub x12, x29, x12, lsl #3
            put(e, 0x8B0B0D8Cu);                                                         // add x12, x12, x11, lsl #3
            put(e, 0xF8400000u | ((uint32_t) ((int) offsetof(struct jit_far, alt) - CTX_FAR) & 0x1ff) << 12
                   | (12u << 5) | 12);                                                   // ldur x12, [x12, #alt-CTX_FAR]
            unsigned plain3 = e->n; put(e, 0xB400000Cu);                                 // cbz x12, plain
            put(e, 0xAA0C03E9u);                                                         // mov x9, x12
            emit_to_stub(e, STUB_GENERIC);
            patch_here(e, plain1); patch_here(e, plain2); patch_here(e, plain3);
            // the run loop chains the slot on its way back (set_last_block())
            put(e, 0x53037D4Cu);                                                         // lsr w12, w10, #3 (LINK_BITS)
            put(e, CTX_SLOT == 64 ? 0x8B0C1BACu : 0x8B0C13ACu);                           // add x12, x29, x12, lsl #log2(CTX_SLOT)
            put(e, 0xF9400000u | ((CTX_BLK / 8) << 10) | (12u << 5) | 8);                // ldr x8, [x12, #CTX_BLK]
            put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);        // str x8, [x1, #last_block]
            put(e, 0x9240BC00u | (9u << 5) | 11);                                        // and x11, x9, #0xffffffffffff
            put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
            put(e, 0xAA0903FCu);                                                         // mov x28, x9
            emit_exit(e, (uintptr_t) jit_fiber_ret_chain);
        }
        install_stub(e, id);
        if (!stubs[id])
            break;   // block ends stay inline (emit_chain_ex() checks stubs[STUB_UNCH])
    }
    free(e);
}

// PIC block end, outlined (stubs made): only what the common case runs stays
// inline. Chained slot -> count the cycle -> the direct link, or, not linked
// yet, STUB_GENERIC; the cycle count wrapping and an unchained slot go to
// their stubs. The slot is loaded before the count, so the stubs all start
// from it in x9.
static void emit_chain_outlined(struct em *e, struct fiber_block *b, uintptr_t *slot, int link) {
#if ISH_JIT_OPT
    if (link >= 0 && link < FIBER_LINKS)
        ldr_mir(e, 9, link);
    else
#endif
        ldr_block(e, 9, (unsigned) ((char *) slot - (char *) b));
    unsigned to_unch = e->n; put(e, 0xB7F80009u);                     // tbnz x9, #63, unchained
    unsigned to_poke = ~0u;
    if (!e->chain_fwd) {   // forward edges do not count (see emit_chain_ex)
        to_poke = emit_count(e);                           // b.eq poke
    }
    if (!(e->n & 1))
        put(e, NOP);   // keep the literal 8-byte aligned (segments start 16-aligned)
    unsigned site = e->n; put(e, 0x14000000u);                         // b <link entry> (patched)
    if (link >= 0 && link < FIBER_LINKS) e->link_at[link] = (int) site;
    put(e, LINK_UNSET); put(e, 0);                                     // literal: target - branch
#if ISH_JIT_OPT
    put(e, 0);   // words back to a conditional branch that takes the link too (emit_block_end()), 0: none
#endif
    patch_here(e, site);
    emit_to_stub(e, STUB_GENERIC);
    if (to_poke != ~0u) {
        patch_here(e, to_poke);
        emit_to_stub(e, STUB_POKE);
    }
    patch_here(e, to_unch);
    uint32_t p = e->idx << LINK_BITS | (link >= 0 && link < FIBER_LINKS ? (uint32_t) link : LINK_NONE);
    put(e, 0x5280000Au | (p & 0xffff) << 5);                          // movz w10, #p
    if (p >> 16)
        put(e, 0x72A0000Au | (p >> 16) << 5);                          // movk w10, #p >> 16, lsl #16
    emit_to_stub(e, STUB_UNCH);
}

static void emit_chain_ex(struct em *e, struct fiber_block *b, uintptr_t *slot, int link, bool self_loop) {
    if (pic_on && n_pinned && !self_loop && stubs[STUB_UNCH]) {
        emit_chain_outlined(e, b, slot, link);
        return;
    }
    bool reg_cycle = n_pinned > 0;
    unsigned generic = 0;   // PIC: chained successor in x9, entered natively or through its gadgets
    unsigned slot_off = (unsigned) ((char *) slot - (char *) b);
    int boff = FIBER_BLOCK_addr - FIBER_BLOCK_code;
    unsigned to_poke1, to_poke2 = 0;
    if (reg_cycle) {
        // Cycle counter lives in w15; poke is checked when it wraps. The
        // count comes first so a direct link needs nothing but the branch:
        // jit_link() turns the nop into `b <successor hot entry>`, skipping
        // the slot load and the pc store (every native exit stores pc).
        // Forward edges do not count: a cycle of blocks always has an edge
        // to a lower or equal address (or a ret, which counts too), so poke
        // and the timer are still seen within bounded time.
        if (e->chain_fwd && !self_loop) {
            to_poke1 = ~0u;
        } else {
            to_poke1 = emit_count(e);                                // b.eq poke
        }
        if (!pic_on) {
            if (link >= 0 && link < FIBER_LINKS) e->link_at[link] = (int) e->n;
            put(e, NOP);
        } else if (self_loop) {
            // Still chained to itself (an invalidation restores the slot):
            // straight back to the loop head, promoted registers in place.
            ldr_ctx_block(e, 10);
            ldr_off(e, 9, 10, slot_off);
            put(e, 0x91000000u | (FIBER_BLOCK_code << 10) | (10u << 5) | 10);  // add x10, x10, #code
            put(e, 0xCA0A012Au);                                                 // eor x10, x9, x10
            put(e, 0xB400000Au | ((uint32_t) (e->loop_head - (int) e->n) & 0x7ffff) << 5);   // cbz x10, loop_head
        }
        if (self_loop) emit_canon(e);
    }
    ldr_block(e, 9, slot_off);
    unsigned to_unch = e->n; put(e, 0xB7F80009u);                 // tbnz x9, #63, unchained
    if (pic_on && reg_cycle) {
        // Direct link: jit_link() turns this branch into `b <successor's hot
        // entry>` (an AOT image has it from the start) and records the target,
        // relative to the branch, in the literal after it. jit_chain_ok() only
        // lets the slot chain to a block entered there, so the branch needs no
        // check of its own; a successor it refuses marks the slot instead
        // (jit_chain_refused(), handled at `unchained` below).
        if (!(e->n & 1))
            put(e, NOP);   // keep the literal 8-byte aligned (segments start 16-aligned)
        unsigned site = e->n; put(e, 0x14000000u);                               // b <link entry> (patched)
        if (link >= 0 && link < FIBER_LINKS) e->link_at[link] = (int) site;
        put(e, LINK_UNSET); put(e, 0);                                           // literal: target - branch
#if ISH_JIT_OPT
        put(e, 0);   // as in emit_chain_outlined()
#endif
        patch_here(e, site);                                                     // unlinked: fall to the next line
        generic = e->n;
        // Not linked yet: the successor's native code, if it has some.
        int ne = (int) offsetof(struct fiber_block, native_entry) - FIBER_BLOCK_code;
        put(e, 0xF8400000u | ((uint32_t) (ne & 0x1ff) << 12) | (9u << 5) | 8);  // ldur x8, [x9, #native_entry-code]
        unsigned slow = e->n; put(e, 0xB4000008u);                               // cbz x8, slow
        enter_native(e);
        patch_here(e, slow);
    }
    put(e, 0xF8400000u | ((uint32_t) (boff & 0x1ff) << 12) | (9u << 5) | 11);   // ldur x11, [x9, #addr-code]
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
    if (!reg_cycle) {
        put(e, 0xB9400000u | ((CPU_cycle / 4) << 10) | (1u << 5) | 8);           // ldr w8, [x1, #cycle]
        put(e, 0x11000508u);                                                     // add w8, w8, #1
        put(e, 0xB9000000u | ((CPU_cycle / 4) << 10) | (1u << 5) | 8);           // str w8, [x1, #cycle]
        put(e, 0x7200251Fu);                                                     // tst w8, #0x3ff
        to_poke1 = e->n; put(e, 0x54000000u);                                    // b.eq poke
        put(e, 0xF9400000u | ((CPU_poked_ptr / 8) << 10) | (1u << 5) | 8);       // ldr x8, [x1, #poked_ptr]
        put(e, 0x39400108u);                                                     // ldrb w8, [x8]
        to_poke2 = e->n; put(e, 0x35000008u);                                    // cbnz w8, poke
        put(e, 0xD1000000u | (FIBER_BLOCK_code << 10) | (9u << 5) | 8);          // sub x8, x9, #code
        put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);    // str x8, [x1, #last_block]
        // Direct link: jit_link() turns this nop into `b <successor hot entry>`.
        if (!pic_on) {
            if (link >= 0 && link < FIBER_LINKS) e->link_at[link] = (int) e->n;
            put(e, NOP);
        }
    }
    put(e, 0xAA0903FCu);                                                         // mov x28, x9
    emit_native_dispatch_ex(e, true);
    if (to_poke1 != ~0u) patch_here(e, to_poke1);
    if (!reg_cycle) patch_here(e, to_poke2);
    // timer / poke: enter the successor through the run loop
    if (reg_cycle) {
        if (self_loop) emit_canon(e);
        ldr_block(e, 9, slot_off);
        unsigned unch2 = e->n; put(e, 0xB7F80009u);                              // tbnz x9, #63, unchained
        put(e, 0xF8400000u | ((uint32_t) (boff & 0x1ff) << 12) | (9u << 5) | 11);   // ldur x11, [x9, #addr-code]
        put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);             // str x11, [x1, #pc]
        put(e, 0xD1000000u | (FIBER_BLOCK_code << 10) | (9u << 5) | 8);          // sub x8, x9, #code
        put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);    // str x8, [x1, #last_block]
        put(e, 0xAA0903FCu);                                                     // mov x28, x9
        emit_exit(e, (uintptr_t) jit_fiber_ret);
        patch_here(e, to_unch);
        if (pic_on)
            emit_refused_edge(e, generic, link);   // not after a poke: that goes to the run loop
        patch_here(e, unch2);
    } else {
        put(e, 0xD1000000u | (FIBER_BLOCK_code << 10) | (9u << 5) | 8);          // sub x8, x9, #code
        put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);    // str x8, [x1, #last_block]
        put(e, 0xAA0903FCu);                                                     // mov x28, x9
        emit_exit(e, (uintptr_t) jit_fiber_ret);
        patch_here(e, to_unch);
    }
    set_last_block(e, b);   // the run loop chains our slot on its way back
    put(e, 0x9240BC00u | (9u << 5) | 11);                                        // and x11, x9, #0xffffffffffff
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 11);                 // str x11, [x1, #pc]
    put(e, 0xAA0903FCu);                                                         // mov x28, x9
    emit_exit(e, (uintptr_t) jit_fiber_ret_chain);
}

static void emit_chain(struct em *e, struct fiber_block *b, uintptr_t *slot, int link) {
    emit_chain_ex(e, b, slot, link, false);
}

// ret: same as the RET gadget, but with its own dispatch branch per site.
static void emit_ret(struct em *e, struct fiber_block *b, int rn) {
    int h = rn == 31 ? 31 : hreg(e, rn);
    put(e, 0x9240BC00u | ((uint32_t) h << 5) | 10);                              // and x10, xh, #0xffffffffffff
#if ISH_JIT_OPT
    // pc is stored on the ways out to the run loop below, not when the return
    // continues in native code (see emit_indirect())
#else
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 10);                 // str x10, [x1, #pc]
#endif
    unsigned miss0 = ~0u;
    if (n_pinned) {
        // ret counts a cycle: with forward edges uncounted, a loop closed by
        // a ret to a cached return address would otherwise never see poke
        miss0 = emit_count(e);                                       // b.eq miss (timer/poke)
    }
    put(e, 0xD3443D4Bu);                                                         // ubfx x11, x10, #4, #12
    put(e, 0x91000000u | (LOCAL_ret_cache << 10) | (1u << 5) | 12);              // add x12, x1, #ret_cache
    put(e, 0xF86B798Cu);                                                         // ldr x12, [x12, x11, lsl #3]
    unsigned miss1 = e->n; put(e, 0xB400000Cu);                                  // cbz x12, miss
    put(e, 0xF9400589u);                                                         // ldr x9, [x12, #8]
    put(e, 0xCA09014Bu);                                                         // eor x11, x10, x9
    unsigned miss2 = e->n; put(e, 0xB500000Bu);                                  // cbnz x11, miss
    put(e, 0xF940099Cu);                                                         // ldr x28, [x12, #16]
    unsigned unch = e->n; put(e, 0xB7F8001Cu);                                   // tbnz x28, #63, unchained
    if (n_pinned) {
        // successor native: straight into its hot entry
        int ne = (int) offsetof(struct fiber_block, native_entry) - (int) offsetof(struct fiber_block, code);
        put(e, 0xF8400000u | ((uint32_t) (ne & 0x1ff) << 12) | (28u << 5) | 8);  // ldur x8, [x28, #native_entry-code]
        unsigned slow = e->n; put(e, 0xB4000008u);                               // cbz x8, slow
        if (pic_on) {
            if (xentry_on) {
                put(e, 0xAA1C03E9u);                                             // mov x9, x28
                put(e, 0xD61F0100u);                                             // br x8
            } else {
                int co = (int) offsetof(struct fiber_block, jit_ctx) - FIBER_BLOCK_code;
                put(e, 0xF8400000u | ((uint32_t) (co & 0x1ff) << 12) | (28u << 5) | 10);   // ldur x10, [x28, #jit_ctx-code]
                put(e, 0xCA1D014Au);                                             // eor x10, x10, x29
                unsigned cross = e->n; put(e, 0xB500000Au);                      // cbnz x10, cross
                put(e, 0x91001108u);                                             // add x8, x8, #4 (hot entry)
                put(e, 0xD61F0100u);                                             // br x8
                patch_here(e, cross);
                put(e, 0xAA1C03E9u);                                             // mov x9, x28
                put(e, 0xD61F0100u);                                             // br x8
            }
        } else {
            put(e, 0xD61F0100u);                                                 // br x8
        }
        patch_here(e, slow);
    }
    if (!n_pinned) {
        put(e, 0xD1000000u | (FIBER_BLOCK_code << 10) | (28u << 5) | 8);         // sub x8, x28, #code
        put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);    // str x8, [x1, #last_block]
    }
    emit_native_dispatch_ex(e, true);
    patch_here(e, unch);
#if ISH_JIT_OPT
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 10);                 // str x10, [x1, #pc]
#endif
    put(e, 0xF9400188u);                                                         // ldr x8, [x12]
    put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 8);        // str x8, [x1, #last_block]
    emit_exit(e, (uintptr_t) jit_fiber_ret);
    patch_here(e, miss1);
    patch_here(e, miss2);
    if (miss0 != ~0u) patch_here(e, miss0);
#if ISH_JIT_OPT
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 10);                 // str x10, [x1, #pc]
#endif
    set_last_block(e, b);
    emit_exit(e, (uintptr_t) jit_fiber_ret);
}

// br / blr: look the target up in the per-thread block cache like the run
// loop does (same hash, same staleness check) and dispatch straight into the
// block on a hit; otherwise hand the guest PC back to the run loop.
// xd = x2 + off
static void emit_add_x2(struct em *e, int rd, size_t off) {
    if (off < (1u << 24) && !(off & 0xfff)) {
        put(e, 0x91400000u | (uint32_t) (off >> 12) << 10 | (2u << 5) | (uint32_t) rd);   // add xd, x2, #off>>12, lsl #12
        return;
    }
    mov_imm64(e, rd, off);
    put(e, 0x8B020000u | ((uint32_t) rd << 5) | (uint32_t) rd);                // add xd, xd, x2
}

// ret_cache[(ret >> 4) & 0xfff] = x9 (xbase = &ret_cache, xh = ret). PIC code
// cannot bake the index: it depends on where the module is mapped.
static void store_ret_cache(struct em *e, int h, uint64_t ret, int base) {
    if (!pic_on) {
        put(e, 0xF9000000u | ((uint32_t) ((ret >> 4) & 0xfff) << 10) | ((uint32_t) base << 5) | 9);  // str x9, [xbase, #idx*8]
        return;
    }
    put(e, 0xD3443C00u | ((uint32_t) h << 5) | 11);                                  // ubfx x11, xh, #4, #12
    put(e, 0xF82B7809u | ((uint32_t) base << 5));                                    // str x9, [xbase, x11, lsl #3]
}

// x9 = the block cached for guest address x10 (tlb->block_cache, as
// fiber_ret's lookup keeps it); the three branches go to a miss. A block
// invalidated since it was cached is still there to look at (blocks are only
// freed while no thread of the address space runs guest code, and the run
// loop clears the cache before it does again), so it is enough to skip
// jetsam blocks instead of comparing the cache's generation with the
// address space's, which took three dependent loads.
// xsrc: the register the target was read from (x10 = it with the top 16 bits
// off); the hash takes it straight, so it does not wait for the and.
static void emit_block_cache_lookup(struct em *e, int xsrc, unsigned *miss1, unsigned *miss2, unsigned *miss3) {
#if !ISH_JIT_OPT
    // stale cache? tlb->block_cache_gen != mmu->asbestos->invalidate_gen
    int mmu_off = (int) offsetof(struct tlb, mmu) - (int) offsetof(struct tlb, entries);
    put(e, 0xF8400000u | ((uint32_t) (mmu_off & 0x1ff) << 12) | (2u << 5) | 12);  // ldur x12, [x2, #mmu]
    put(e, 0xF9400000u | ((offsetof(struct mmu, asbestos) / 8) << 10) | (12u << 5) | 12);  // ldr x12, [x12, #asbestos]
    put(e, 0xB9400000u | ((offsetof(struct asbestos, invalidate_gen) / 4) << 10) | (12u << 5) | 12);  // ldr w12, [x12, #gen]
    emit_add_x2(e, 11, offsetof(struct tlb, block_cache_gen) - offsetof(struct tlb, entries));
    put(e, 0xB9400000u | (11u << 5) | 11);                                       // ldr w11, [x11]
    put(e, 0x6B0C017Fu);                                                         // cmp w11, w12
    *miss1 = e->n; put(e, 0x54000001u);                                  // b.ne miss
#endif
    // x9 = block_cache[(ip ^ (ip >> 12)) & 4095]
    put(e, 0xCA4A314Bu ^ ((10u ^ (uint32_t) xsrc) << 5) ^ ((10u ^ (uint32_t) xsrc) << 16));   // eor x11, xsrc, xsrc, lsr #12
    put(e, 0x92402D6Bu);                                                         // and x11, x11, #0xfff
    emit_add_x2(e, 12, offsetof(struct tlb, block_cache) - offsetof(struct tlb, entries));
    put(e, 0xF86B7989u);                                                         // ldr x9, [x12, x11, lsl #3]
    *miss2 = e->n; put(e, 0xB4000009u);                                  // cbz x9, miss
    put(e, 0xF9400000u | ((FIBER_BLOCK_addr / 8) << 10) | (9u << 5) | 12);       // ldr x12, [x9, #addr]
    put(e, 0xCA0A018Cu);                                                         // eor x12, x12, x10
    *miss3 = e->n; put(e, 0xB500000Cu);                                  // cbnz x12, miss
#if ISH_JIT_OPT
    // A jetsam block has native_entry 0 (asbestos.c), so the hit path's
    // `cbz x8` sends it to the slow path, which looks at is_jetsam there:
    // one dependent load less on the hit path.
    *miss1 = ~0u;
#endif
}

// PIC, at a block end's `unchained` exit with the slot in x9: a slot
// jit_chain_refused() marked (bit 62) has a successor whose native code is
// not the one the direct link goes to, recorded in this translation's
// context slot (alt[link]). Enter it (natively or through its gadgets, at
// `generic`); without one, fall through to the exit.
static void emit_refused_edge(struct em *e, unsigned generic, int link) {
    if (link < 0 || link >= FIBER_LINKS)
        return;
    unsigned plain = e->n; put(e, 0xB6F00009u);                              // tbz x9, #62, plain
    ldr_far(e, 10, far_off(e->idx, offsetof(struct jit_far, alt) + 8 * (unsigned) link));   // x10 = far.alt[link]
    unsigned none = e->n; put(e, 0xB400000Au);                               // cbz x10, plain
    put(e, 0xAA0A03E9u);                                                     // mov x9, x10
    put(e, ENC_B(4 * ((int64_t) generic - (int64_t) e->n)));                  // b generic
    patch_here(e, plain); patch_here(e, none);
}

static void emit_indirect(struct em *e, struct fiber_block *b, const struct jit_unit *u, int rn, bool link, uint64_t ret) {
    int h = rn == 31 ? 31 : hreg(e, rn);
    put(e, 0x9240BC00u | ((uint32_t) h << 5) | 10);                              // and x10, xh, #0xffffffffffff
    if (link) {
        int h30 = hreg(e, 30);
        mov_guest(e, h30, ret, 11);
        writeback(e, 30);
        mov_block_addr(e, 9, code_off(u->start + 1));      // BLR params: [self][ret][cont][rn]
        put(e, 0x91000000u | (LOCAL_ret_cache << 10) | (1u << 5) | 12);          // add x12, x1, #ret_cache
        store_ret_cache(e, h30, ret, 12);
    }
#if !ISH_JIT_OPT
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 10);                 // str x10, [x1, #pc]
#endif
    unsigned miss1, miss2, miss3;
    emit_block_cache_lookup(e, h == 31 ? 10 : h, &miss1, &miss2, &miss3);
    // hit: same bookkeeping as a chained branch
    unsigned miss4, miss5;
    if (n_pinned) {
        miss4 = emit_count(e);                                       // b.eq miss (timer/poke)
        miss5 = miss4;
    } else {
        put(e, 0xB9400000u | ((CPU_cycle / 4) << 10) | (1u << 5) | 8);           // ldr w8, [x1, #cycle]
        put(e, 0x11000508u);                                                     // add w8, w8, #1
        put(e, 0xB9000000u | ((CPU_cycle / 4) << 10) | (1u << 5) | 8);           // str w8, [x1, #cycle]
        put(e, 0x7200251Fu);                                                     // tst w8, #0x3ff
        miss4 = e->n; put(e, 0x54000000u);                                       // b.eq miss (timer)
        put(e, 0xF9400000u | ((CPU_poked_ptr / 8) << 10) | (1u << 5) | 8);       // ldr x8, [x1, #poked_ptr]
        put(e, 0x39400108u);                                                     // ldrb w8, [x8]
        miss5 = e->n; put(e, 0x35000008u);                                       // cbnz w8, miss
    }
    if (!n_pinned)
        put(e, 0xF9000000u | ((LOCAL_last_block / 8) << 10) | (1u << 5) | 9);    // str x9, [x1, #last_block]
    if (n_pinned) {
        put(e, 0xF9400000u | ((offsetof(struct fiber_block, native_entry) / 8) << 10) | (9u << 5) | 8);  // ldr x8, [x9, #native_entry]
        unsigned slow = e->n; put(e, 0xB4000008u);                               // cbz x8, slow
        if (pic_on) {
            enter_native_blk(e, 9);
        } else {
            put(e, 0xD61F0100u);                                                 // br x8
        }
        patch_here(e, slow);
    }
#if ISH_JIT_OPT
    // no native code (or a jetsam block, whose native_entry is 0): the run
    // loop for a jetsam block, else its gadgets
    put(e, 0x39400000u | ((uint32_t) offsetof(struct fiber_block, is_jetsam) << 10) | (9u << 5) | 12);  // ldrb w12, [x9, #is_jetsam]
    unsigned jet = e->n; put(e, 0x3500000Cu);                                    // cbnz w12, miss
#endif
    put(e, 0x91000000u | (FIBER_BLOCK_code << 10) | (9u << 5) | 28);             // add x28, x9, #code
    emit_native_dispatch_ex(e, true);
#if ISH_JIT_OPT
    patch_here(e, jet);
#else
    patch_here(e, miss1);
#endif
    patch_here(e, miss2); patch_here(e, miss3);
    patch_here(e, miss4);
    if (miss5 != miss4) patch_here(e, miss5);
#if ISH_JIT_OPT
    // pc only for the run loop: a successor entered natively needs none
    // (direct links store none either; every exit to the gadgets does)
    put(e, 0xF9000000u | ((CPU_pc / 8) << 10) | (1u << 5) | 10);                 // str x10, [x1, #pc]
#endif
    set_last_block(e, b);
    emit_exit(e, (uintptr_t) jit_fiber_ret);
}

#if ISH_JIT_OPT
// Point the branch at `at` (b.cond / cbz / tbz) at buffer index `to`.
static void branch_to(struct em *e, unsigned at, unsigned to) {
    if (e->fail || at >= e->n || to >= e->n) { e->fail = true; return; }
    uint32_t w = e->buf[at];
    int64_t d = (int64_t) to - (int64_t) at;
    if ((w & 0x7E000000u) == 0x36000000u) {
        if (!fits(d, 14)) { e->fail = true; return; }
        e->buf[at] = (w & ~(0x3fffu << 5)) | ((uint32_t) d & 0x3fff) << 5;
    } else {
        if (!fits(d, 19)) { e->fail = true; return; }
        e->buf[at] = (w & ~(0x7ffffu << 5)) | ((uint32_t) d & 0x7ffff) << 5;
    }
}
#endif

static bool is_pure_const(uint32_t x) {
    return (x & 0x1F000000u) == 0x10000000u ||                       // adr/adrp
           ((x & 0x1F800000u) == 0x12800000u && ((x >> 29) & 3) != 3 && ((x >> 29) & 3) != 1);  // movn/movz
}

// Translate the block-ending unit (optional leading instruction + branch).
static bool emit_block_end(struct em *e, struct fiber_block *b, const struct jit_unit *u) {
    if (u->n == 0 || u->follow)
        return false;
    // Not the last unit: a forward conditional branch the block went on past
    // (gen_cond_end()). Its taken edge is chained out of line
    // (emit_mid_edges()); the fall-through is the code that follows.
    bool mid = !u->last;
    int s0 = u->slot[0], s1 = u->slot[1];
    uintptr_t *slot0 = s0 >= 0 ? b->jump_ip[s0] : NULL, *slot1 = s1 >= 0 ? b->jump_ip[s1] : NULL;
#if ISH_JIT_OPT
    if (mid && (!cont_on || e->nmid == sizeof(e->mid) / sizeof(e->mid[0])))
        return false;
#else
    if (mid)
        return false;
#endif
    e->locked = 0;
    uint8_t role0 = set_role(e, ROLE_GUEST);   // the unit's own instructions before the branch
    for (unsigned k = 0; k + 1 < u->n; k++) {
        bool has_mem;
        if (!emit_insn(e, u->w[k], u->pc + 4 * k, u->start, &has_mem) || has_mem || e->fail) {
            set_role(e, role0);
            return false;
        }
    }
    set_role(e, role0);
    uint32_t x = u->w[u->n - 1];
    uint64_t pc = u->pc + 4 * (u->n - 1);
    e->locked = 0;
    if (e->promoted && ((x & 0xFFFFFC1Fu) == 0xD65F0000u || (x & 0xFFFFFC1Fu) == 0xD61F0000u || (x & 0xFFFFFC1Fu) == 0xD63F0000u))
        return false;
    if (mid && !((x & 0xFF000010u) == 0x54000000u || (x & 0x7E000000u) == 0x34000000u || (x & 0x7E000000u) == 0x36000000u))
        return false;
    // The block goes on with the taken side (gen_cond_end()): the branch is
    // emitted inverted, the fall-through is the edge chained out of line.
    bool inv = u->inv;
    if (inv && !mid)
        return false;
    if ((x & 0xFFFFFC1Fu) == 0xD65F0000u) {                                 // ret
        set_role(e, ROLE_RET);
        emit_ret(e, b, (x >> 5) & 31);
        return !e->fail;
    }
    if ((x & 0xFFFFFC1Fu) == 0xD61F0000u || (x & 0xFFFFFC1Fu) == 0xD63F0000u) {   // br / blr
        set_role(e, ROLE_IND);
        emit_indirect(e, b, u, (x >> 5) & 31, (x & 0x00200000u) != 0, pc + 4);
        return !e->fail;
    }
    // Does the taken edge go forward (above this branch)? See emit_chain_ex.
    int64_t toff = 0;
    if ((x & 0x7C000000u) == 0x14000000u) toff = sext(x & 0x3ffffff, 26);                       // b, bl
    else if ((x & 0xFF000010u) == 0x54000000u || (x & 0x7E000000u) == 0x34000000u)
        toff = sext((x >> 5) & 0x7ffff, 19);                                                   // b.cond, cbz
    else if ((x & 0x7E000000u) == 0x36000000u) toff = sext((x >> 5) & 0x3fff, 14);            // tbz
    bool taken_fwd = toff > 0;
    // The taken edge goes to this block's own start: straight to the loop
    // head, with no question of whether the slot is still chained (nothing a
    // block may rely on unchains it in the middle of its own iterations:
    // another thread unmapping or rewriting the code, with no word on when
    // this one notices; the count sends it through the full check every 1024
    // rounds). A promoted loop's head wants its registers promoted: once the
    // block left the loop (canon), a later edge back is an ordinary one.
    bool self = toff != 0 && pc + 4 * toff == b->addr && e->seg_start && (e->promoted || !e->loop);
    if ((x & 0xFC000000u) == 0x14000000u) {                                 // b
        if (!slot0) return false;
        e->chain_fwd = taken_fwd;
        emit_chain_ex(e, b, slot0, s0, self);
        return !e->fail;
    }
    if ((x & 0xFC000000u) == 0x94000000u) {                                 // bl
        if (!slot1 || e->promoted) return false;
        uint64_t ret = pc + 4;
        int h = hreg(e, 30);
        mov_guest(e, h, ret, 11);
        writeback(e, 30);
        // ret_cache[(ret >> 4) & 0xfff] = &BL params (what the RET gadget expects)
        mov_block_addr(e, 9, code_off(u->start + 1));
        put(e, 0x91000000u | (LOCAL_ret_cache << 10) | (1u << 5) | 10);          // add x10, x1, #ret_cache
        store_ret_cache(e, h, ret, 10);
        e->chain_fwd = taken_fwd;
        emit_chain(e, b, slot1, s1);
        return !e->fail;
    }
    bool is_bcond = (x & 0xFF000010u) == 0x54000000u;
    bool is_cbz = (x & 0x7E000000u) == 0x34000000u;
    bool is_tbz = (x & 0x7E000000u) == 0x36000000u;
    if (!is_bcond && !is_cbz && !is_tbz)
        return false;
    if (!slot0 || !slot1)
        return false;
    // Backward conditional branch, PIC: what the taken edge checks at its
    // stub -- the slot still chained, the cycle count -- is done before the
    // branch, without touching the flags, and the branch then goes straight
    // to the successor (the loop head, or the link's target once
    // jit_chain_ok() has claimed the link: link_cond()). A taken guest branch
    // is then one taken host branch instead of two, which is what it costs
    // (about half a cycle each on an M4; the checks themselves a tenth).
    // Slot not chained, or the count wrapped: the block end as it was, below.
#if ISH_JIT_OPT
    unsigned d_unch = ~0u, d_undo = ~0u;
    bool direct = false;
    direct = direct_on && !taken_fwd && !inv && (self || (stubs[STUB_UNCH] && !e->promoted));
    if (direct && is_bcond && (x & 15) >= 14)
        direct = false;
    if (direct) {
        if (is_bcond && !e->hflags) load_flags(e);
        if (!is_bcond && (x & 31) != 31) hreg(e, x & 31);   // loaded before the checks, not between them and the branch
        // A loop block goes back to its own head without asking whether it
        // is still chained to itself: nothing a block may rely on unchains it
        // in the middle of its own iterations (another thread unmapping or
        // rewriting the code, with no word on when this one notices), and the
        // count below sends it through the full check every 1024 rounds.
        // (Any other block's link site wants x9 = the slot.)
        if (!self) {
            ldr_mir(e, 9, s0);
            d_unch = e->n; put(e, 0xB7F80009u);                                  // tbnz x9, #63, old (unchained)
        }
        d_undo = emit_count(e);
    }
#endif
    unsigned to_taken;
    if (is_bcond) {
        unsigned cond = x & 15;
        if (cond >= 14) {   // al / nv
            if (mid) return false;
            e->chain_fwd = taken_fwd;
            emit_chain_ex(e, b, slot0, s0, self);
            return !e->fail;
        }
        if (!e->hflags) load_flags(e);
        to_taken = e->n; put(e, 0x54000000u | (cond ^ (inv ? 1u : 0u)));   // b.cond taken (inverted: fall-through)
    } else {
        int rt = x & 31;
        if (rt == 31) return false;
        int h = hreg(e, rt);
        uint32_t xb = inv ? x ^ 0x01000000u : x;                            // cbz<->cbnz, tbz<->tbnz
        to_taken = e->n;
        put(e, (xb & 0xFF000000u & ~(0u)) | (uint32_t) h);                  // cbz/cbnz/tbz/tbnz (same bit/size), offset patched
        if (to_taken >= e->n) return false;                                  // buffer full
        if (is_tbz) e->buf[to_taken] = (xb & 0xFFF80000u) | (uint32_t) h;   // keep b5/b40
        else e->buf[to_taken] = (xb & 0xFF000000u) | (uint32_t) h;
    }
#if ISH_JIT_OPT
    if (mid) {   // not taken (inv: taken): the block goes on right here
        e->mid[e->nmid].at = to_taken;
        e->mid[e->nmid].link = (int8_t) (inv ? s1 : s0);
        e->mid[e->nmid].fwd = inv ? true : taken_fwd;
        if (inv) atomic_fetch_add_explicit(&st_inv, 1, memory_order_relaxed);
        e->mid[e->nmid].direct = direct;
        e->mid[e->nmid].self = self;
        e->mid[e->nmid].promoted = e->promoted;
        e->mid[e->nmid].d_unch = d_unch;
        e->mid[e->nmid].d_undo = d_undo;
        e->nmid++;
        if (e->promoted && self) {
            // leaving a promoted loop: the registers go back to their places
            // and the rest of the block is translated with the usual pinning
            e->body_end = (int) e->n;
            emit_canon(e);
            e->promoted = false;
            e->promo_end = u->end;
            memcpy(e->pin, pin_of, sizeof(e->pin));
            e->foldok = 0;   // the donors hold their own registers again
        }
        atomic_fetch_add_explicit(&st_cont, 1, memory_order_relaxed);
        return !e->fail;
    }
    unsigned fall = e->n, to_direct = to_taken;
#endif
    if (e->promoted) emit_canon(e);
    e->chain_fwd = true;
    emit_chain(e, b, slot1, s1);    // not taken: fall through
#if ISH_JIT_OPT
    if (direct) {
        if (d_undo != ~0u) patch_here(e, d_undo);
        if (!poll_on) put(e, 0x515001EFu);                                       // undo: sub w15, w15, #1 << 22 (counted again below)
        if (d_unch != ~0u) patch_here(e, d_unch);
        if (e->fail) return false;
        to_taken = e->n; put(e, e->buf[to_direct]);                              // old: the branch again
        put(e, ENC_B(((int64_t) fall - (int64_t) e->n) * 4));                    // b fall
    }
#endif
    patch_here(e, to_taken);
    e->chain_fwd = taken_fwd;
    emit_chain_ex(e, b, slot0, s0, self);    // taken
#if ISH_JIT_OPT
    if (direct && !e->fail)
        direct_to(e, to_direct, s0, self);
#endif
    return !e->fail;
}

#if ISH_JIT_OPT
// The direct conditional branch at `at` (emit_block_end()) goes to its own
// loop head, or to the link site of slot `link`, which then names the branch
// for link_cond().
static void direct_to(struct em *e, unsigned at, int link, bool self) {
    int to = self ? e->loop_head : e->link_at[link];
    if (to < 0) { e->fail = true; return; }
    branch_to(e, at, (unsigned) to);
    if (!self && (unsigned) e->link_at[link] - at <= 0xffff && !e->fail)
        e->buf[e->link_at[link] + 3] = (unsigned) e->link_at[link] - at;
}

// The taken edges of the conditional branches the block went on past
// (emit_block_end() with mid): chained like a block end's, after the body.
// A direct one (a back edge) has the slow way out here as a block end has
// it: the count undone, the branch again, not taken: back to where the block
// goes on.
static void emit_mid_edges(struct em *e, struct fiber_block *b) {
    for (unsigned i = 0; i < e->nmid && !e->fail; i++) {
        unsigned at = e->mid[i].at;
        if (e->mid[i].direct) {
            if (e->mid[i].d_undo != ~0u) patch_here(e, e->mid[i].d_undo);
            if (!poll_on) put(e, 0x515001EFu);                                   // undo: sub w15, w15, #1 << 22
            if (e->mid[i].d_unch != ~0u) patch_here(e, e->mid[i].d_unch);
            if (e->fail || at >= e->n) { e->fail = true; return; }
            unsigned old = e->n; put(e, e->buf[at]);                             // old: the branch again
            put(e, ENC_B(((int64_t) at + 1 - (int64_t) e->n) * 4));              // b <where the block goes on>
            patch_here(e, old);
        } else {
            patch_here(e, at);
        }
        if (e->mid[i].promoted && !e->mid[i].self) emit_canon(e);
        e->chain_fwd = e->mid[i].fwd;
        emit_chain_ex(e, b, b->jump_ip[e->mid[i].link], e->mid[i].link, e->mid[i].self);
        if (e->mid[i].direct && !e->fail)
            direct_to(e, at, e->mid[i].link, e->mid[i].self);
    }
}
#endif

// Emit one segment starting at unit ui (not installed). Returns the next unit.
static bool unit_to_start(const struct jit_unit *u, const struct fiber_block *b);
#if ISH_JIT_OPT
static uint64_t loop_inv_bases(const struct jit_units *U, const struct fiber_block *b, uint64_t *uncond);
#endif
static unsigned emit_segment(struct em *e, struct fiber_block *b, const struct jit_units *U, unsigned ui,
                             bool *ended_out, unsigned *covered_out, unsigned *real_out) {
    memset(e->host, -1, sizeof(e->host));
    memset(e->owner, -1, sizeof(e->owner));
    memset(e->uses, 0, sizeof(e->uses));
    memcpy(e->pin, pin_of, sizeof(e->pin));
    memset(e->fold_of, -1, sizeof(e->fold_of));
    e->foldok = 0;
    for (unsigned i = 0; e->loop && i < e->npromo; i++) {
        e->pin[e->donor_g[i]] = -1;
        if (e->promo_g[i] >= 0) {
            e->pin[e->promo_g[i]] = e->promo_h[i];
        } else {
            e->fold_of[e->fold_base[i]] = e->promo_h[i];
            e->foldok |= 1ull << e->fold_base[i];
        }
    }
    e->npool = 0;
    e->victim = 0;
    e->n = 0;
    e->vlast_at = 0;
    e->nfix = 0;
    e->nrel = 0;
#if ISH_JIT_OPT
    e->noop = 0;
    e->nlook = 0;
#endif
    LINKS_RESET(e);
    e->nmid = 0;
    e->npoll = 0;
    e->fail = false;
    e->hflags = false;
#if ISH_JIT_OPT
    e->hflags = live_flags;   // the hot entry comes with them
#endif
    e->body_end = -1;
    e->chain_fwd = false;
#if ISH_JIT_OPT
    e->chk = 0;
#endif
    unsigned covered = 0, real = 0;   // real: units that emitted code
    bool ended = false;
    e->b = b;
    set_role(e, ROLE_ENTRY);
    // Cold entry: load pinned; hot entry = +prologue_words. PIC: x9 = &code[0]
    // from x28 (= &code[first + 1] here) first, and the cross-module entry --
    // the last prologue word -- loads x29 from the block.
    if (pic_on) {
        unsigned k = 8 * (U->u[ui].start + 1);
        put(e, 0xD1400000u | (k >> 12) << 10 | (28u << 5) | 9);                // sub x9, x28, #k>>12, lsl #12
        put(e, 0xD1000000u | (k & 0xfff) << 10 | (9u << 5) | 9);                // sub x9, x9, #k&0xfff
    }
    load_pinned(e);
    if (align_on)
        for (int k = (int) e->n; k < prologue_words - (pic_on ? 1 : 0); k++)
            put(e, NOP);
    if (pic_on) {
        int co = (int) offsetof(struct fiber_block, jit_ctx) - FIBER_BLOCK_code;
        put(e, 0xF8400000u | ((uint32_t) (co & 0x1ff) << 12) | (9u << 5) | FP);   // ldur x29, [x9, #jit_ctx-code]
    }
    if (e->loop)
        emit_promote(e);
    e->promoted = e->loop;
    e->promo_end = ~0u;
    e->seg_start = ui == 0;
#if ISH_JIT_OPT
    // Loop block: the window checks of the base registers the loop body
    // never writes are done once here, before the head, instead of in every
    // round (e->chk keeps them checked across the back edge). A base outside
    // the window has the block run as gadgets: the stub of the first unit
    // resumes the stream with its own gadget, so the round makes progress and
    // the back edge comes here again. [#669] It used to dispatch through the
    // block's own slot -- this same code -- and fail the same check forever.
    uint64_t hoisted = 0;
    if (e->loop && fastmem && hoist_on) {
        uint64_t inv;
        loop_inv_bases(U, b, &inv);   // accessed on every round: the check cannot fail on a round that never reaches the access
        int hs[8]; unsigned nh = 0;
        for (int g = 0; g <= G_SP && nh < 8; g++)
            if ((inv >> g & 1) && e->pin[g] >= 0) { hs[nh++] = e->pin[g]; hoisted |= 1ull << g; }
        if (nh) {
            set_role(e, ROLE_SBA);
            put(e, 0xD363FC0Au | (uint32_t) hs[0] << 5);                 // lsr x10, xh, #35
            for (unsigned i = 1; i < nh; i++) {
                put(e, 0xD363FC0Bu | (uint32_t) hs[i] << 5);             // lsr x11, xh, #35
                put(e, 0xAA0B014Au);                                     // orr x10, x10, x11
            }
            unsigned ok = e->n; put(e, 0xB400000Au);                     // cbz x10, head
            branch_stub(e, U->u[0].start, 0);                            // b: the first unit's gadget (finish_native())
            patch_here(e, ok);
            atomic_fetch_add_explicit(&st_hoist, 1, memory_order_relaxed);
        }
    }
#endif
    e->loop_head = (int) e->n;   // where an edge to the block's own start goes
#if ISH_JIT_OPT
    e->chk = hoisted;   // the back edge comes here with other values in the registers, but these
#endif
    set_role(e, ROLE_GUEST);
    while (ui < U->n) {
        const struct jit_unit *u = &U->u[ui];
        // the block end, or a conditional branch the block goes on past
        if (u->last || (u->slot[0] >= 0 && !u->follow)) {
#if ISH_JIT_OPT
            unsigned n0 = e->n, nfix0 = e->nfix, nrel0 = e->nrel, noop0 = e->noop, nmid0 = e->nmid, npoll0 = e->npoll;
            uint64_t chk0 = e->chk, foldok0 = e->foldok;
#else
            unsigned n0 = e->n, nfix0 = e->nfix, nrel0 = e->nrel;
#endif
            uint8_t npool0 = e->npool, victim0 = e->victim;
            bool hf0 = e->hflags, promoted0 = e->promoted;
            unsigned promo_end0 = e->promo_end;
            int body_end0 = e->body_end;
            int8_t host0[33], owner0[32], pin0[33];
            memcpy(host0, e->host, sizeof(host0));
            memcpy(owner0, e->owner, sizeof(owner0));
            memcpy(pin0, e->pin, sizeof(pin0));
            if (u->last && e->promoted) e->body_end = (int) e->n;
            set_role(e, ROLE_END);
            if (emit_block_end(e, b, u) && !e->fail) {
                covered++;
                real++;
                ui++;
                if (!u->last) {
                    set_role(e, ROLE_GUEST);
                    continue;
                }
                ended = true;
            } else {
                LINKS_RESET(e);   // only the block end sets them
#if ISH_JIT_OPT
                e->noop = noop0; e->chk = chk0; e->foldok = foldok0; e->nmid = nmid0; e->npoll = npoll0;
#endif
                e->n = n0; e->nfix = nfix0; e->nrel = nrel0; e->npool = npool0; e->fail = false; e->hflags = hf0;
                e->victim = victim0;
                e->promoted = promoted0; e->promo_end = promo_end0; e->body_end = body_end0;
                memcpy(e->host, host0, sizeof(host0));
                memcpy(e->owner, owner0, sizeof(owner0));
                memcpy(e->pin, pin0, sizeof(pin0));
            }
            break;
        }
        if (!u->follow && (u->n == 0 || u->start == u->end))
            break;
        // snapshot for rollback
#if ISH_JIT_OPT
        unsigned n0 = e->n, nfix0 = e->nfix, nrel0 = e->nrel, noop0 = e->noop;
            uint64_t chk0 = e->chk, foldok0 = e->foldok;
#else
        unsigned n0 = e->n, nfix0 = e->nfix, nrel0 = e->nrel;
#endif
        uint8_t npool0 = e->npool, victim0 = e->victim;
        bool hf0 = e->hflags;
        int8_t host0[33], owner0[32];
        memcpy(host0, e->host, sizeof(host0));
        memcpy(owner0, e->owner, sizeof(owner0));
        bool ok = true, pure = true;
        for (unsigned k = 0; ok && k < u->n && !u->follow; k++) {
            bool has_mem;
            ok = emit_insn(e, u->w[k], u->pc + 4 * k, u->start, &has_mem) && !e->fail;
            // A bailout re-runs the whole unit's gadget, so everything the
            // unit did before the access must be safe to redo.
            if (has_mem && k > 0 && !pure) ok = false;
            pure &= is_pure_const(u->w[k]);
            if (!ok && !has_mem)
                atomic_fetch_add_explicit(&st_unsupported_insns, 1, memory_order_relaxed);
        }
        if (!ok) {
#if ISH_JIT_OPT
            e->noop = noop0; e->chk = chk0; e->foldok = foldok0;
#endif
            e->n = n0; e->nfix = nfix0; e->nrel = nrel0; e->npool = npool0; e->fail = false; e->hflags = hf0;
            e->victim = victim0;
            memcpy(e->host, host0, sizeof(host0));
            memcpy(e->owner, owner0, sizeof(owner0));
            break;
        }
        covered++;
        if (!u->follow)
            real++;
        ui++;
    }
    set_role(e, ROLE_END);
    *ended_out = ended;
    *covered_out = covered;
    *real_out = real;
    return ui;
}

// Does unit u end in a branch to the block's own start?
static bool unit_to_start(const struct jit_unit *u, const struct fiber_block *b) {
    if (!u->n || u->follow || (!u->last && u->slot[0] < 0))
        return false;
    uint32_t x = u->w[u->n - 1];
    uint64_t pc = u->pc + 4 * (u->n - 1);
    int64_t off;
    if ((x & 0xFC000000u) == 0x14000000u) off = sext(x & 0x3ffffff, 26);                          // b
    else if ((x & 0xFF000010u) == 0x54000000u || (x & 0x7E000000u) == 0x34000000u)
        off = sext((x >> 5) & 0x7ffff, 19);                                                     // b.cond, cbz
    else if ((x & 0x7E000000u) == 0x36000000u) off = sext((x >> 5) & 0x3fff, 14);              // tbz
    else return false;
    return pc + 4 * off == b->addr;
}

// A block with a taken branch back to its own start, translated whole: pick
// the promotions from the register use counts of that translation. The back
// edge may be a conditional branch the block goes on past (the loop's exit
// falls through into the rest of the block, which runs with the registers
// back in their places); then it must be the only edge back to the start.
#if ISH_JIT_OPT
// The guest registers the loop body (units up to the back edge) uses as a
// memory base and never writes: their window check is done once before the
// head (emit_segment()), and a fold (plan_loop()) spares their address adds.
static uint64_t loop_inv_bases(const struct jit_units *U, const struct fiber_block *b, uint64_t *uncond) {
    uint64_t wr = 0, bases = 0, first = 0;
    unsigned lu = 0;
    bool branched = false;
    while (lu < U->n && !unit_to_start(&U->u[lu], b)) lu++;
    for (unsigned i = 0; i <= lu && i < U->n; i++) {
        for (unsigned k = 0; k < U->u[i].n; k++) {
            uint32_t x = U->u[i].w[k];
            wr |= insn_wr(x);
            // [#669] Only the immediate-offset forms -- unsigned offset,
            // imm9 (not unprivileged) and pairs -- address memory at a
            // bounded distance from Rn, so only theirs is a base whose window
            // check can be hoisted. A register-offset access (`str x1, [x0,
            // x19]`) may hold anything in Rn: busybox ash's shift loop keeps
            // dst - src = -8 there, and checking that once at the head
            // failed on every round. Literal loads have no Rn at all.
            bool imm_form = (x & 0x3B000000u) == 0x39000000u                                // unsigned offset
                         || ((x & 0x3B200000u) == 0x38000000u && ((x >> 10) & 3) != 2)       // imm9, not unprivileged
                         || (x & 0x3A000000u) == 0x28000000u;                               // pair
            if (imm_form) {
                unsigned rn = (x >> 5) & 31;
                bases |= 1ull << (rn == 31 ? G_SP : rn);
                if (!branched) first |= 1ull << (rn == 31 ? G_SP : rn);   // every round gets here
            }
        }
        if (U->u[i].slot[0] >= 0 && !U->u[i].follow) branched = true;
    }
    if (uncond) *uncond = first & ~wr;
    return bases & ~wr;
}
#endif

static bool plan_loop(struct em *e, struct fiber_block *b, const struct jit_units *U) {
    if (loop_off || !n_pinned || !U->n)
        return false;
    unsigned lu = 0;
    while (lu < U->n && !unit_to_start(&U->u[lu], b))
        lu++;
    if (lu == U->n)
        return false;
    if (!U->u[lu].last)
        for (unsigned i = lu + 1; i < U->n; i++)
            if (unit_to_start(&U->u[i], b))
                return false;
    // candidates: unpinned registers by use count; donors: unused pinned ones
    int8_t cand[33], donor[33];
    unsigned nc = 0, nd = 0;
    for (int g = 0; g <= G_SP; g++) {
        if (!e->uses[g] && pin_of[g] >= 0) donor[nd++] = (int8_t) g;
        if (e->uses[g] && pin_of[g] < 0) cand[nc++] = (int8_t) g;
    }
    for (unsigned i = 1; i < nc; i++)
        for (unsigned j = i; j > 0 && e->uses[cand[j]] > e->uses[cand[j - 1]]; j--) {
            int8_t t = cand[j]; cand[j] = cand[j - 1]; cand[j - 1] = t;
        }
    unsigned n = nc < nd ? nc : nd;
    if (n > 8) n = 8;
    for (unsigned i = 0; i < n; i++) {
        e->promo_g[i] = cand[i];
        e->donor_g[i] = donor[i];
        e->promo_h[i] = pin_of[donor[i]];
    }
#if ISH_JIT_OPT
    // folds: x30 + an invariant base in a donor left over
    if (fastmem && fold_on) {
        uint64_t inv = loop_inv_bases(U, b, NULL);
        for (int g = 0; g <= G_SP && n < 8 && n < nd; g++) {
            if (!(inv >> g & 1) || !e->uses[g])
                continue;
            bool resident = pin_of[g] >= 0;
            for (unsigned i = 0; i < n && !resident; i++) resident = e->promo_g[i] == g;
            if (!resident)
                continue;
            e->promo_g[n] = -1;
            e->fold_base[n] = (int8_t) g;
            e->donor_g[n] = donor[n];
            e->promo_h[n] = pin_of[donor[n]];
            n++;
        }
    }
#endif
    if (!n)
        return false;
    e->npromo = (uint8_t) n;
    return true;
}

static void jit_native(struct fiber_block *b, const struct jit_units *U, struct em *e) {
    unsigned ui = 0;
    e->ninst = 0;
    while (ui < U->n) {
        unsigned first = ui, covered, real;
        bool ended;
        e->loop = false;
        e->npromo = 0;
        ui = emit_segment(e, b, U, first, &ended, &covered, &real);
        if (first == 0 && ended && ui == U->n && plan_loop(e, b, U)) {
            e->loop = true;
            ui = emit_segment(e, b, U, first, &ended, &covered, &real);
            if (!ended || ui != U->n) {
                e->loop = false;
                e->npromo = 0;
                ui = emit_segment(e, b, U, first, &ended, &covered, &real);
            }
        }
        if (ended)
            atomic_fetch_add_explicit(&st_block_ends, 1, memory_order_relaxed);
        else if (ui < U->n && U->u[ui].last)
            atomic_fetch_add_explicit(&st_block_end_fail, 1, memory_order_relaxed);
        // A segment of nothing but followed `b` units would be installed in
        // the slot of the unit after them (they own no words) and fall
        // through into that same slot: never install it.
        if (real >= 1) {
            // fall through into the gadget of the next unit
            // ...or into gen_exit when the block was cut short at a page limit
            if (!ended) {
                // Resume at whatever the next slot holds when we get there:
                // the next native segment (installed after this one) or the
                // unit's gadget.
                unsigned next = ui < U->n ? U->u[ui].start : U->u[U->n - 1].end;
                if (n_pinned) set_last_block(e, b);
                set_pc_const(e, b->addr);
                mov_block_addr(e, 28, code_off(next));
                emit_native_dispatch(e);
            }
            uintptr_t orig_first = b->code[U->u[first].start];
            e->last_rec = NULL;
            uint8_t *code = e->fail ? NULL : finish_native(e, b, orig_first, U->u[first].start);
            if (code) {
#if ISH_JIT_OPT
                jit_segment_installed(b, U, first, ui, code, e->n, e->role);
#else
                jit_segment_installed(b, U, first, ui, code, e->n);
#endif
                if (e->ninst < sizeof(e->inst) / sizeof(e->inst[0])) {
                    e->inst[e->ninst].pos = U->u[first].start;
                    e->inst[e->ninst].code = code;
                    e->inst[e->ninst].rec = e->last_rec;
                }
                e->ninst++;
            }
        }
        if (covered == 0)
            ui++;
    }
}


// ---- translation registry (PIC)
//
// PIC code depends only on what goes into the key below, so a block with the
// same key -- in another process, at another base, with another fiber_block
// -- runs the code already generated instead of translating again. This is
// the lookup an AOT image needs, with the image kept in memory; it also stops
// short-lived processes from filling the region with copies of the same
// library code. The key names the module and the block's offset in it, which
// also gives each translation its own index in the module contexts.

struct reg_entry {
    struct reg_entry *next;
    uint64_t hash;
    unsigned nkey, nseg, idx;
    uint32_t *link[FIBER_LINKS];
    struct { unsigned pos; uint8_t *code; struct rec_seg *rec; } *seg;
    uint32_t key[];
};
#define REG_BUCKETS (1u << 16)
static struct reg_entry **reg_table;
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;

// Everything the generated code depends on: the module and offset, page
// offset of the block (adrp), stream layout, each unit's words, pc relative
// to the block, and the gadget at each unit start (a segment's first gadget
// is baked into its stubs).
static unsigned reg_key(const struct fiber_block *b, const struct jit_units *U, int mod, uint64_t off,
                        uint32_t *k) {
    unsigned n = 0;
    k[n++] = (uint32_t) mod;
    k[n++] = (uint32_t) off;
    k[n++] = (uint32_t) (off >> 32);
    k[n++] = (uint32_t) (b->addr & 0xfff);
    k[n++] = U->n;
    for (int i = 0; i < FIBER_LINKS; i++)
        k[n++] = b->jump_ip[i] ? (uint32_t) (b->jump_ip[i] - b->code) : ~0u;
    for (unsigned i = 0; i < U->n; i++) {
        const struct jit_unit *u = &U->u[i];
        uint64_t dpc = u->pc - b->addr;
        uint64_t g = u->start < b->used ? b->code[u->start] : 0;
        k[n++] = u->start;
        k[n++] = u->end;
        k[n++] = u->n | (uint32_t) u->follow << 8 | (uint32_t) u->last << 16 | (uint32_t) u->inv << 24;
        k[n++] = (uint32_t) dpc;
        k[n++] = (uint32_t) (dpc >> 32);
        k[n++] = u->w[0];
        k[n++] = u->w[1];
        k[n++] = (uint32_t) g;
        k[n++] = (uint32_t) (g >> 32);
    }
    return n;
}
#define REG_KEY_HDR (5 + FIBER_LINKS)   // key words before the units: mod, off lo/hi, page offset, units, the slots
#define REG_KEY_MAX (REG_KEY_HDR + 9 * JIT_MAX_UNITS)

// Two independent hashes of a key in one pass (the second only checks a hit in
// the AOT memo; its chain runs alongside the first).
static uint64_t reg_hash(const uint32_t *k, unsigned n, uint64_t *h2_out) {
    uint64_t h = 0xcbf29ce484222325ull, h2 = 0x84222325cbf29ce4ull;
    for (unsigned i = 0; i < n; i++) {
        h = (h ^ k[i]) * 0x100000001b3ull;
        h2 = (h2 ^ (k[i] + 0x9e3779b9u)) * 0xff51afd7ed558ccdull;
    }
    *h2_out = h2;
    return h;
}

// The registry's bucket: the key's header alone (module, offset, layout);
// the units are compared in full. Hashing every word of every key was a
// tenth of a process start, as every block of every process looks itself up.
static uint64_t reg_bucket_hash(const uint32_t *k) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < REG_KEY_HDR; i++)
        h = (h ^ k[i]) * 0x100000001b3ull;
    return h;
}

// ---- module contexts: one per (address space, module, base)

// One per (module mapping, owner): translations made here share one index
// space, and so does each AOT image -- its indices are baked into its code,
// so two images of one module (two versions of the file) need two contexts.
struct ctx_node {
    struct ctx_node *next;
    int mod;
    uint64_t base;
    const void *owner;      // the AOT image, NULL for this process's own translations
    size_t bytes;
    void *map;              // the mapping: ctx_far() of every index, then ctx
    struct jit_ctx *ctx;
};
static pthread_mutex_t ctx_lock = PTHREAD_MUTEX_INITIALIZER;   // adding to an address space's jit_ctxs

// Every guest process compiles in this one host process, and each block takes
// a slot and may look in the memo: one lock for all of them had the threads
// of a few node processes starting together wait more than they translated.
#define STRIPES 256
static struct { _Alignas(128) pthread_mutex_t m; } stripe[STRIPES] = {[0 ... STRIPES - 1] = {PTHREAD_MUTEX_INITIALIZER}};
static pthread_mutex_t *stripe_of(uint64_t v) {
    return &stripe[(v * 0x9E3779B97F4A7C15ull) >> 56].m;
}

static struct jit_ctx *ctx_get(struct asbestos *a, int mod, uint64_t base, const struct aot_module *owner) {
    // Nodes are only added, at the head, until the address space goes away
    struct ctx_node *n;
    for (n = __atomic_load_n(&a->jit_ctxs, __ATOMIC_ACQUIRE); n; n = n->next)
        if (n->mod == mod && n->base == base && n->owner == owner)
            return n->ctx;
    pthread_mutex_lock(&ctx_lock);
    for (n = a->jit_ctxs; n; n = n->next)
        if (n->mod == mod && n->base == base && n->owner == owner)
            break;
    if (!n && (n = malloc(sizeof(*n)))) {
        // Address space only: pages are touched as translations get indices.
        // An image knows how many it uses.
        size_t nidx = owner ? owner->nidx : CTX_MAX;
        size_t far = CTX_FAR * nidx, bytes = far + CTX_BLK + CTX_SLOT * nidx;
#ifdef _WIN32
        void *p = px_reserve_lazy(bytes);   // Windows commits an anonymous mmap at once
        if (p == NULL) {
#else
        void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) {
#endif
            free(n);
            n = NULL;
        } else {
            n->mod = mod;
            n->base = base;
            n->owner = owner;
            n->bytes = bytes;
            n->map = p;
            n->ctx = (struct jit_ctx *) ((char *) p + far);
            n->ctx->base = base;
            n->next = a->jit_ctxs;
            __atomic_store_n(&a->jit_ctxs, n, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&ctx_lock);
    return n ? n->ctx : NULL;
}

void jit_asbestos_free(struct asbestos *a) {
    pthread_mutex_lock(&ctx_lock);
    struct ctx_node *n = a->jit_ctxs;
    a->jit_ctxs = NULL;
    pthread_mutex_unlock(&ctx_lock);
    while (n) {
        struct ctx_node *next = n->next;
#ifdef _WIN32
        px_reserve_lazy_free(n->map);
#else
        munmap(n->map, n->bytes);
#endif
        free(n);
        n = next;
    }
}

static __thread struct tlb *cm_tlb;   // tlb of the block being compiled (code map below)

// Module, offset and base of the guest code at pc; anonymous code is its own
// module per address, at base 0. -1 if pc is not mapped.
static int jit_locate(addr_t pc, uint64_t *off, uint64_t *base);

// Every unit must come from the same mapping as the block start: constants
// are relative to one base.
static bool one_mapping(const struct jit_units *U, int mod, uint64_t base) {
    addr_t page = PAGE(U->u[0].pc);
    for (unsigned i = 1; i < U->n; i++) {
        if (PAGE(U->u[i].pc) == page)
            continue;
        page = PAGE(U->u[i].pc);
        uint64_t off, b2;
        if (jit_locate(U->u[i].pc, &off, &b2) != mod || b2 != base)
            return false;
    }
    return true;
}

// The block's address space is going, contexts included (asbestos_free):
// only what the block itself holds.
void jit_block_drop(struct fiber_block *b) {
    asbestos_mem_drop(b->jit_pending);
    b->jit_pending = NULL;
}

void jit_block_free(struct fiber_block *b) {
    asbestos_mem_free(b->jit_pending);
    b->jit_pending = NULL;
    struct jit_ctx *ctx = b->jit_ctx;
    if (!ctx || !pic_on)
        return;
    struct fiber_block *expected = b;
#if ISH_JIT_OPT
    if (__atomic_load_n(&ctx->slot[b->jit_idx].blk, __ATOMIC_ACQUIRE) == b)
        for (int i = 0; i < FIBER_LINKS; i++)
            __atomic_store_n(&ctx->slot[b->jit_idx].mir[i], 1ull << 63, __ATOMIC_RELEASE);
#endif
    __atomic_compare_exchange_n(&ctx->slot[b->jit_idx].blk, &expected, NULL, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

// Point a slot at block b, whose translation's constants are relative to base.
// The slot must be free or b's (slot_claim()).
static void slot_set(struct jit_ctx *ctx, unsigned idx, struct fiber_block *b, uint64_t base, uint64_t dbase) {
    b->jit_idx = idx;
    for (int i = 0; i < FIBER_LINKS; i++)
        ctx_far(ctx, idx)->alt[i] = 0;
    ctx_far(ctx, idx)->dbase = dbase;
    ctx->slot[idx].base = base;
#if ISH_JIT_OPT
    for (int i = 0; i < FIBER_LINKS; i++)
        ctx->slot[idx].mir[i] = b->jump_ip[i] ? *b->jump_ip[i] : 1ull << 63;
#endif
    __atomic_store_n(&ctx->slot[idx].blk, b, __ATOMIC_RELEASE);
}

// Take slot idx for b if it is free (or b's already): a slot has one owner,
// whose native code its translation's direct links were made to reach.
static bool slot_claim(struct jit_ctx *ctx, unsigned idx, struct fiber_block *b, uint64_t base, uint64_t dbase) {
    pthread_mutex_t *lock = stripe_of((uintptr_t) &ctx->slot[idx]);
    pthread_mutex_lock(lock);
    struct fiber_block *owner = __atomic_load_n(&ctx->slot[idx].blk, __ATOMIC_ACQUIRE);
    bool ok = !owner || owner == b;
    if (ok)
        slot_set(ctx, idx, b, base, dbase);
    pthread_mutex_unlock(lock);
    return ok;
}

static void reg_install(struct fiber_block *b, struct jit_ctx *ctx, const struct reg_entry *r) {
    // Another block of this address space holds the translation (the same
    // code at the same place, still in the cache): b keeps its gadgets.
    if (!slot_claim(ctx, r->idx, b, ctx->base, ctx->base))
        return;
    b->jit_ctx = ctx;
    for (int i = 0; i < FIBER_LINKS; i++)
        b->native_link[i] = r->link[i];
    for (unsigned i = 0; i < r->nseg; i++) {
        b->code[r->seg[i].pos] = (uintptr_t) r->seg[i].code;
        if (r->seg[i].pos == 0 && n_pinned)
            __atomic_store_n(&b->native_entry, (uintptr_t) r->seg[i].code + entry_off(), __ATOMIC_RELEASE);
    }
}

// ISH_JIT_RECORD=<file>: at exit, write every translation of the modules whose
// path contains ISH_JIT_RECORD_MOD (default "ld-musl") for an AOT exporter.
static const char *rec_file, *rec_mod;
static bool rec_hot;   // ISH_JIT_RECORD_HOT: a recording waits for blocks to get hot too
static bool module_path_has(int mod, const char *sub);
static bool rec_module(int mod) {
    return rec_file && module_path_has(mod, rec_mod);
}

static unsigned *mod_next_idx;   // per module: indices handed out (reg_lock)

// What the images have for a module. Made once, under reg_lock, and never
// changed after that but for the counters: read without a lock.
struct mod_info {
    const struct aot_module *aot;   // the first image of the module, NULL if none
    uint64_t same, family;          // bit i = aot_images[i] is its build / of its family
    _Atomic uint64_t blocks, hits, moved;   // blocks translated or looked up, AOT installs, of
                                            // which from an image of another version
};
#define MOD_INFO_MAX 65536   // files past this many get no images
static struct mod_info *mod_infos[MOD_INFO_MAX];
static unsigned mod_next_cap;

#if ISH_JIT_FLUSH
// Every block is gone (asbestos.c, no thread in guest code): forget every
// translation and start the region over.
void jit_region_reset(void) {
    pthread_mutex_lock(&reg_lock);
    for (unsigned i = 0; reg_table && i < REG_BUCKETS; i++) {
        struct reg_entry *r = reg_table[i];
        reg_table[i] = NULL;
        while (r) {
            struct reg_entry *next = r->next;
            free(r->seg);
            free(r);
            r = next;
        }
    }
    for (unsigned m = 0; m < mod_next_cap; m++)
        mod_next_idx[m] = 0;
    pthread_mutex_unlock(&reg_lock);
    // the streams' ties to the freed translations
    pthread_mutex_lock(&stream_lock);
    for (unsigned i = 0; stream_table && i < STREAM_BUCKETS; i++)
        for (struct stream_entry *e = stream_table[i]; e; e = e->next)
            __atomic_store_n(&e->reg, NULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&stream_lock);
    pthread_mutex_lock(&loopmap_lock);
    nloopmaps = 0;
    pthread_mutex_unlock(&loopmap_lock);
    region_used = region_start;
    region_full = false;
#if ISH_JIT_OPT
    if (fm_shadow)
        mmap(fm_shadow, REGION_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
#endif
    atomic_fetch_add(&region_flushes, 1);
    atomic_store_explicit(&flush_wanted, false, memory_order_release);
}
#endif

// ---- AOT images (asbestos/guest-arm64/aot.h)
//
// Translations of a module recorded from this PIC code and linked into the
// binary. A block whose key matches a recorded translation at the same file
// offset gets that code installed instead of being translated: the key
// covers every guest word, the stream layout and the gadgets, so a match
// means the recorded code is exactly what translating would produce.

static const struct aot_module **aot_images;
static unsigned aot_nimages;
static const struct aot_module *aot_rejected[64];   // registered, made with other conventions or layouts
static unsigned aot_nrejected;
static _Atomic bool aot_off;    // /proc/ish/jit "off": blocks compiled from now on skip the images
static bool aot_family = true;  // images also serve other versions of their module (ISH_AOT_FAMILY=0: no)

// Images register themselves from a constructor in their own object (see
// tools/jit_aot/gen.py), before main: the binary that links an image in is
// the only thing that knows about it.
#define AOT_MAX 64
static const struct aot_module *aot_registered[AOT_MAX];
static unsigned aot_nregistered;

void ish_aot_register(const struct aot_module *m) {
    if (aot_nregistered < AOT_MAX)
        aot_registered[aot_nregistered++] = m;
}

// Bump whenever the code emitted for some guest instruction, stub or exit
// changes: images made before would still pass every other check.
#if ISH_JIT_OPT
#define JIT_CODE_VERSION 15
#else
#define JIT_CODE_VERSION 11
#endif

// Everything the emitted code bakes in besides the gadgets it names: the
// conventions, the struct layouts it loads from and the TLB / block cache
// hashing. An image made by an ish that differs in any of these would run
// with stale offsets, so it is rejected (never 0: images from before this
// check carry 0 there).
static uint32_t jit_abi(void) {
    const uint64_t v[] = {
        JIT_CODE_VERSION, (uint64_t) prologue_words, entry_off(), (uint64_t) n_pinned, CTX_BLK, CTX_SLOT, CTX_FAR,
#if ISH_JIT_OPT
        (uint64_t) sba_jit, offsetof(struct tlb, sba_base), (uint64_t) fastmem, offsetof(struct tlb, sba_xbase),
        (uint64_t) direct_on, CYC_SHIFT, SBA_GUARD_BITS, (uint64_t) live_flags, (uint64_t) cont_on, FIBER_LINKS,
        (uint64_t) poll_on,
#endif
        FIBER_BLOCK_code, FIBER_BLOCK_addr, offsetof(struct fiber_block, native_entry),
        offsetof(struct fiber_block, jit_ctx),
        CPU_pc, CPU_cycle, CPU_poked_ptr, CPU_tls_ptr, offsetof(struct cpu_state, sp),
        offsetof(struct cpu_state, regs), offsetof(struct cpu_state, nzcv), offsetof(struct cpu_state, fp),
        LOCAL_last_block, LOCAL_ret_cache,
        sizeof(struct tlb_entry), offsetof(struct tlb_entry, page), offsetof(struct tlb_entry, page_if_writable),
        offsetof(struct tlb_entry, gen), offsetof(struct tlb_entry, data_minus_addr), TLB_BITS, PAGE_BITS,
        offsetof(struct tlb, entries), offsetof(struct tlb, mmu), offsetof(struct tlb, stale),
        offsetof(struct tlb, block_cache_gen),
        offsetof(struct tlb, block_cache), sizeof(((struct tlb *) 0)->block_cache),
        offsetof(struct mmu, changes), offsetof(struct mmu, asbestos), offsetof(struct asbestos, invalidate_gen),
        sizeof(struct aot_module), sizeof(struct aot_trans),
    };
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(v); i++)
        h = (h ^ ((const uint8_t *) v)[i]) * 16777619u;
    return h ? h : 1;
}

// Where each image's translations of a file offset start: its
// trans[] is sorted by offset, and a lookup reads first[] for its bucket of
// offsets instead of binary-searching the whole table (about 15 steps for
// libpython, most of them cache misses). Made when the image is first
// looked up, about one bucket per translation.
struct aot_offidx {
    uint32_t *first;            // bucket -> index of its first translation; nb + 1 entries
    uint64_t lo;                // offset of trans[0]
    size_t nb;
    unsigned shift;             // bucket = (off - lo) >> shift
    bool made;
};
static struct aot_offidx *aot_offidx;   // one per aot_images[]

// What aot_find_family() found for a key, kept for the next block with the same
// key (in any process of this ish): another version's module only costs its
// search once. Keyed by the key's two independent hashes; a translation that
// no image has is remembered too (that is the costly search).
struct aot_memo {
    uint64_t h, h2;
    int32_t img, trans;        // trans < 0: no image has it
    int64_t dshift;            // dbase - (b->addr - off)
    uint32_t fixed, valid;
};
#define AOT_MEMO_BITS 17   // entries, 2-way: a python start looks up ~40k blocks
static struct aot_memo *aot_memo;   // each set under its stripe

static void aot_init(void) {
    unsigned n = aot_nregistered;
    aot_images = n ? malloc(n * sizeof(*aot_images)) : NULL;
    uint32_t abi = jit_abi();
    for (unsigned i = 0; aot_images && i < n; i++) {
        const struct aot_module *m = aot_registered[i];
        if (m->abi != abi || m->prologue_words != prologue_words || (uintptr_t) m->entry_off != entry_off() ||
            m->n_pinned != n_pinned) {
            fprintf(stderr, "⚠️  AOT image of %s was made by an ish with other conventions or layouts "
                    "(abi %08x, this ish %08x), not used\n", m->path, m->abi, abi);
            if (aot_nrejected < 64)
                aot_rejected[aot_nrejected++] = m;
            ish_diag_add(DIAG_AOT_REJECTED_IMAGES, 1);   // [FEAT-261027-15]
            ish_diag_event(DIAG_EV_AOT_REJECT, m->abi, abi);
            continue;
        }
        aot_images[aot_nimages++] = m;
    }
    if (aot_nimages) {
        aot_offidx = calloc(aot_nimages, sizeof(*aot_offidx));
        aot_memo = calloc((size_t) 1 << AOT_MEMO_BITS, sizeof(*aot_memo));
    }
}

enum { IMG_NONE, IMG_SAME, IMG_FAMILY };
static int mod_match(int mod, const struct aot_module *m);

static bool mod_tables_fit(int mod) {   // reg_lock held
    if ((unsigned) mod < mod_next_cap)
        return true;
    unsigned cap = mod_next_cap ? 2 * mod_next_cap : 64;
    while (cap <= (unsigned) mod) cap *= 2;
    unsigned *idx = realloc(mod_next_idx, cap * sizeof(*idx));
    if (idx) mod_next_idx = idx;
    if (!idx)
        return false;
    memset(mod_next_idx + mod_next_cap, 0, (cap - mod_next_cap) * sizeof(*idx));
    mod_next_cap = cap;
    return true;
}

static struct mod_info *mod_info_get(int mod) {
    if ((unsigned) mod >= MOD_INFO_MAX)
        return NULL;
    struct mod_info *mi = __atomic_load_n(&mod_infos[mod], __ATOMIC_ACQUIRE);
    if (mi)
        return mi;
    pthread_mutex_lock(&reg_lock);
    mi = mod_infos[mod];
    if (!mi && (mi = calloc(1, sizeof(*mi)))) {
        // Several images may fit one module (versions of a file without a
        // build-id share its path); each block matches at most the one
        // recorded from its bytes.
        for (unsigned i = 0; i < aot_nimages; i++) {
            int match = mod_match(mod, aot_images[i]);
            if (match == IMG_NONE)
                continue;
            if (match == IMG_SAME)
                mi->same |= 1ULL << i;
            else
                mi->family |= 1ULL << i;
            // shown in /proc/ish/jit: this build's image if there is one
            if (!mi->aot || (match == IMG_SAME && !(mi->same & ((1ULL << i) - 1))))
                mi->aot = aot_images[i];
        }
        __atomic_store_n(&mod_infos[mod], mi, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&reg_lock);
    return mi;
}

static bool key_is_gadget(unsigned i) {
    return i >= REG_KEY_HDR && (i - REG_KEY_HDR) % 9 >= 7;
}


static void aot_offidx_make(struct aot_offidx *x, unsigned img) {
    const struct aot_module *m = aot_images[img];
    if (!m->ntrans || m->ntrans > UINT32_MAX)
        return;
    uint64_t lo = m->trans[0].off, span = m->trans[m->ntrans - 1].off - lo + 1;
    unsigned shift = 0;
    while ((span >> shift) > m->ntrans)
        shift++;
    size_t nb = ((span - 1) >> shift) + 1;
    uint32_t *first = malloc((nb + 1) * sizeof(*first));
    if (!first)
        return;
    size_t t = 0;
    for (size_t bk = 0; bk <= nb; bk++) {
        while (t < m->ntrans && ((m->trans[t].off - lo) >> shift) < bk)
            t++;
        first[bk] = (uint32_t) t;
    }
    x->lo = lo;
    x->nb = nb;
    x->shift = shift;
    x->first = first;
}

static const struct aot_offidx *aot_offidx_get(unsigned img) {
    if (!aot_offidx)   // aot_init() makes it
        return NULL;
    struct aot_offidx *x = &aot_offidx[img];
    if (!__atomic_load_n(&x->made, __ATOMIC_ACQUIRE)) {
        static pthread_mutex_t make_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&make_lock);
        if (!x->made) {
            aot_offidx_make(x, img);
            __atomic_store_n(&x->made, true, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&make_lock);
    }
    return x->first ? x : NULL;
}


// Key words of a recorded translation against a block's (gadgets excepted:
// the image has 0 there, the pointers are compared separately).
static bool aot_key_same(const struct aot_trans *t, const uint32_t *k, unsigned nkey) {
    const uint32_t *tk = aot_rel(&t->key);
    for (unsigned i = 1; i < REG_KEY_HDR && i < nkey; i++)
        if (tk[i] != k[i])
            return false;
    for (unsigned u = REG_KEY_HDR, c = REG_KEY_HDR; u + 9 <= nkey; u += 9, c += AOT_KEY_UNIT) {
        const uint32_t *ku = &k[u], *tu = &tk[c];
        if (ku[0] != tu[0] || ku[1] != tu[1] || ku[2] != tu[2] || ku[3] != tu[3] || ku[4] != 0 ||
            ku[5] != tu[4] || ku[6] != tu[5])
            return false;
    }
    return true;
}

// Word i of t's key as reg_key() lays it out (the image leaves out words that are 0).
static uint32_t aot_key_word(const struct aot_trans *t, unsigned i) {
    static const int8_t at[9] = {0, 1, 2, 3, -1, 4, 5, -1, -1};
    const uint32_t *tk = aot_rel(&t->key);
    if (i < REG_KEY_HDR)
        return tk[i];
    int j = at[(i - REG_KEY_HDR) % 9];
    return j < 0 ? 0 : tk[REG_KEY_HDR + AOT_KEY_UNIT * ((i - REG_KEY_HDR) / 9) + (unsigned) j];
}

static const void *aot_gadget(const struct aot_trans *t, unsigned u) {
    return aot_rel(&((const int32_t *) aot_rel(&t->gadget))[u]);
}

// The recorded translation of b (key as built by reg_key), if image img has it.
static const struct aot_trans *aot_find(unsigned img, const struct fiber_block *b,
                                        const struct jit_units *U, const uint32_t *key, unsigned nkey) {
    const struct aot_module *m = aot_images[img];
    uint64_t off = key[1] | (uint64_t) key[2] << 32;
    size_t lo = 0, hi = m->ntrans;
    const struct aot_offidx *x = aot_offidx_get(img);
    if (x) {
        if (off < x->lo || ((off - x->lo) >> x->shift) >= x->nb)
            return NULL;
        size_t bk = (off - x->lo) >> x->shift;
        lo = x->first[bk];
        hi = x->first[bk + 1];
    }
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m->trans[mid].off < off) lo = mid + 1; else hi = mid;
    }
    for (; lo < m->ntrans && m->trans[lo].off == off; lo++) {
        const struct aot_trans *t = &m->trans[lo];
        if (t->nkey != nkey || t->nunits != U->n)
            continue;
        bool same = aot_key_same(t, key, nkey);
        for (unsigned u = 0; same && u < U->n; u++) {
            uintptr_t g = U->u[u].start < b->used ? b->code[U->u[u].start] : 0;
            same = (uintptr_t) aot_gadget(t, u) == g;
        }
        if (same)
            return t;
    }
    return NULL;
}

// Instruction words of a key: the guest words of each unit.
static bool key_is_insn(unsigned i) {
    return i >= REG_KEY_HDR && ((i - REG_KEY_HDR) % 9 == 5 || (i - REG_KEY_HDR) % 9 == 6);
}

// A guest word with the pc-relative immediate left out where the translation
// does not depend on it: block-end branches get their targets from the
// block's code stream (built from the module's own bytes), and adr / adrp
// targets are relative to the slot's dbase (mov_guest_ref()), set from the
// block's own words when it is installed.
static uint32_t insn_norm(uint32_t w) {
    if ((w & 0x7C000000u) == 0x14000000u) return w & 0xFC000000u;            // b, bl
    if ((w & 0xFF000010u) == 0x54000000u) return w & 0xFF00001Fu;            // b.cond
    if ((w & 0x7E000000u) == 0x34000000u) return w & 0xFF00001Fu;            // cbz / cbnz
    if ((w & 0x7E000000u) == 0x36000000u) return w & 0xFFF8001Fu;            // tbz / tbnz
    if ((w & 0x1F000000u) == 0x10000000u) return w & 0x9F00001Fu;            // adr / adrp
    return w;
}

// Target of adr / adrp w at pc.
static uint64_t adr_target(uint32_t w, uint64_t pc) {
    int64_t imm = sext(((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3), 21);
    return (w & 0x80000000u) ? (pc & ~0xfffULL) + ((uint64_t) imm << 12) : pc + (uint64_t) imm;
}

// Content of a translation's key, wherever the block is: every word after
// the module, file offset and page offset (instruction words as insn_norm()
// has them), except the gadgets (runtime pointers; compared separately).
// gen.py computes the same hash.
static uint64_t key_content_hash(const uint32_t *k, unsigned n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 4; i < n; i++)
        if (!key_is_gadget(i))
            h = (h ^ (key_is_insn(i) ? insn_norm(k[i]) : k[i])) * 0x100000001b3ull;
    return h;
}

// Where the block would run: its address space and module mapping. A moved
// block can only have a translation whose slot is free or serves its place.
struct aot_place {
    struct asbestos *a; int mod; uint64_t base;
    const struct aot_module *m; struct jit_ctx *ctx;   // the last context looked up for image m
};

static bool aot_slot_usable(struct aot_place *p, const struct aot_module *m, const struct aot_trans *t,
                            const struct fiber_block *b) {
    if (p->m != m) {
        p->ctx = ctx_get(p->a, p->mod, p->base, m);
        p->m = m;
    }
    struct jit_ctx *ctx = p->ctx;
    if (!ctx)
        return false;
    struct fiber_block *owner = __atomic_load_n(&ctx->slot[t->idx].blk, __ATOMIC_ACQUIRE);
    return !owner || owner == b;
}

// [FEAT-261027-15] An installed moved translation whose words differ from the
// block's only in pc-relative immediates: count which classes differed.
static void diag_count_fixed(const struct aot_trans *t, const uint32_t *k, unsigned nkey) {
    for (unsigned i = 4; i < nkey; i++) {
        if (key_is_gadget(i) || !key_is_insn(i))
            continue;
        uint32_t w = aot_key_word(t, i);
        if (w == k[i])
            continue;
        enum ish_diag_counter c =
            (w & 0x7C000000u) == 0x14000000u ? DIAG_AOT_FIX_B :
            (w & 0xFF000010u) == 0x54000000u ? DIAG_AOT_FIX_BCOND :
            (w & 0x7E000000u) == 0x34000000u ? DIAG_AOT_FIX_CBZ :
            (w & 0x7E000000u) == 0x36000000u ? DIAG_AOT_FIX_TBZ :
            (w & 0x9F000000u) == 0x10000000u ? DIAG_AOT_FIX_ADR :
            (w & 0x9F000000u) == 0x90000000u ? DIAG_AOT_FIX_ADRP : DIAG_AOT_FIX_OTHER;
        ish_diag_add(c, 1);
    }
}

// Would recorded translation t (key tk) run block b (key k, at file offset
// off) right, and with what dbase? Every word must be the same except the
// immediates insn_norm() leaves out; where adr / adrp targets moved, all of
// the block's must have moved by the same distance, which dbase then adds.
// A self-loop translation also keeps its branches.
static bool aot_fits_moved(const struct aot_trans *t, const uint32_t *k, unsigned nkey, uint64_t off,
                           const struct fiber_block *b, uint64_t *dbase, bool *fixed_out) {
    bool loop = t->loop != 0, fixed = false, have = false;
    int64_t shift = (int64_t) (off - t->off);   // no adr / adrp: as the code moved
    for (unsigned i = 4; i < nkey; i++) {
        if (key_is_gadget(i))
            continue;
        uint32_t w = aot_key_word(t, i);
        if (!key_is_insn(i) || loop) {
            if (w != k[i]) {
                ish_diag_add(key_is_insn(i) ? DIAG_AOT_GIVEUP_LOOP : DIAG_AOT_GIVEUP_DATA, 1);   // [FEAT-261027-15]
                return false;
            }
            continue;
        }
        if (insn_norm(w) != insn_norm(k[i])) {
            // [FEAT-261027-15] An ldr (literal) whose offset alone moved is
            // the one pc-relative class insn_norm() does not leave out.
            bool ldrlit = (w & 0x3B000000u) == 0x18000000u && (w & ~0x00FFFFE0u) == (k[i] & ~0x00FFFFE0u);
            ish_diag_add(DIAG_AOT_GIVEUP_INSN, 1);
            if (ldrlit)
                ish_diag_add(DIAG_AOT_GIVEUP_LDRLIT, 1);
            return false;
        }
        fixed |= w != k[i];
    }
    for (unsigned u = 0; u < k[4]; u++) {
        const uint32_t *ku = &k[REG_KEY_HDR + 9 * u];
        uint64_t dpc = ku[3] | (uint64_t) ku[4] << 32;
        for (unsigned j = 0; j < (ku[2] & 0xff) && j < 2; j++) {
            if ((ku[5 + j] & 0x1F000000u) != 0x10000000u)
                continue;
            int64_t d = (int64_t) (adr_target(ku[5 + j], off + dpc + 4 * j) -
                                   adr_target(aot_key_word(t, REG_KEY_HDR + 9 * u + 5 + j), t->off + dpc + 4 * j));
            if (have && d != shift) {
                ish_diag_add(DIAG_AOT_GIVEUP_ADRSHIFT, 1);   // [FEAT-261027-15]
                return false;
            }
            have = true;
            shift = d;
        }
    }
    *dbase = b->addr - off + (uint64_t) shift;
    *fixed_out = fixed;
    return true;
}

// The recorded translation of a block with the same code as b at another
// file offset (another version of the module, where code before it grew or
// shrank): the code is right with its constants relative to base + the
// distance the block moved (identical bytes keep every pc-relative distance)
// and adr / adrp targets relative to dbase (aot_fits_moved()).
static const struct aot_trans *aot_find_moved(const struct aot_module *m, const struct fiber_block *b,
                                              const struct jit_units *U, const uint32_t *key, unsigned nkey,
                                              struct aot_place *place, uint64_t off, uint64_t *dbase,
                                              bool *fixed) {
    if (!m->by_hash)
        return NULL;
    uint64_t h = key_content_hash(key, nkey);
    size_t lo = 0, hi = m->nhash;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m->by_hash[mid].hash < h) lo = mid + 1; else hi = mid;
    }
    for (; lo < m->nhash && m->by_hash[lo].hash == h; lo++) {
        const struct aot_trans *t = &m->trans[m->by_hash[lo].trans];
        if (t->nkey != nkey || t->nunits != U->n)
            continue;
        bool same = true;
        for (unsigned u = 0; same && u < U->n; u++) {
            uintptr_t g = U->u[u].start < b->used ? b->code[U->u[u].start] : 0;
            same = (uintptr_t) aot_gadget(t, u) == g;
        }
        // The same code is often recorded at several places (short
        // epilogues and the like, one per function): take a copy whose slot
        // is free rather than give up on the first.
        if (same && aot_fits_moved(t, key, nkey, off, b, dbase, fixed) && aot_slot_usable(place, m, t, b))
            return t;
    }
    return NULL;
}

// Look b up in the images recorded from this very file (at its file offset).
static const struct aot_trans *aot_find_same(uint64_t images, const struct fiber_block *b, const struct jit_units *U,
                                             const uint32_t *key, unsigned nkey, const struct aot_module **found) {
    for (unsigned i = 0; images; i++, images >>= 1) {
        if (!(images & 1))
            continue;
        const struct aot_trans *t = aot_find(i, b, U, key, nkey);
        if (t) {
            *found = aot_images[i];
            return t;
        }
    }
    return NULL;
}

// Look b up in the images of other versions of its module: at its offset,
// else wherever its code was recorded.
static const struct aot_trans *aot_find_family(uint64_t images, const struct fiber_block *b, const struct jit_units *U,
                                               const uint32_t *key, unsigned nkey, struct aot_place *place,
                                               uint64_t off, const struct aot_module **found, uint64_t *dbase,
                                               bool *fixed) {
    for (unsigned i = 0; images; i++, images >>= 1) {
        if (!(images & 1))
            continue;
        const struct aot_module *m = aot_images[i];
        // at its recorded offset: base (a candidate aot_find_moved() turned
        // down may have left another dbase here)
        *dbase = b->addr - off;
        *fixed = false;
        const struct aot_trans *t = aot_find(i, b, U, key, nkey);
        if (!t)
            t = aot_find_moved(m, b, U, key, nkey, place, off, dbase, fixed);
        if (t) {
            *found = m;
            return t;
        }
    }
    return NULL;
}

// Install recorded translation t for b; false if its slot has another owner.
// A translation has one slot, so it serves one block at a time: a block
// matched by content can have the same bytes as one at another offset (a
// short epilogue, duplicated code), and the first to get the translation
// keeps it until it leaves the cache.
static bool aot_install(struct fiber_block *b, struct jit_ctx *ctx, const struct aot_trans *t, int32_t entry,
                        uint64_t dbase) {
    // The recorded constants are relative to the guest address of file
    // offset 0 where the block was recorded: here, b->addr - t->off.
    if (!slot_claim(ctx, t->idx, b, b->addr - t->off, dbase))
        return false;
    b->jit_ctx = ctx;
    for (int i = 0; i < FIBER_LINKS; i++)
        b->native_link[i] = (uint32_t *) aot_rel(&t->link[i]);
    const struct aot_seg *seg = aot_rel(&t->seg);
    for (unsigned i = 0; i < t->nseg; i++) {
        uintptr_t code = (uintptr_t) aot_rel(&seg[i].code);
        b->code[seg[i].pos] = (uintptr_t) code;
        if (seg[i].pos == 0 && n_pinned)
            __atomic_store_n(&b->native_entry, code + (uintptr_t) entry, __ATOMIC_RELEASE);
    }
    return true;
}

static bool in_aot_text(uintptr_t pc, const struct aot_module **img) {
    for (unsigned i = 0; i < aot_nimages; i++)
        if (pc >= (uintptr_t) aot_images[i]->text_start && pc < (uintptr_t) aot_images[i]->text_end) {
            if (img) *img = aot_images[i];
            return true;
        }
    return false;
}

static _Atomic uint64_t st_memo_hits, st_search_n, st_search_ticks;

// [FEAT-261027-15] For kernel/diag.c (crash dump and snapshots): atomic loads only.
static void jit_diag_counts(uint64_t out[6]) {
    out[0] = __atomic_load_n(&aot_nimages, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&aot_nrejected, __ATOMIC_RELAXED);
    out[2] = atomic_load_explicit(&st_aot, memory_order_relaxed);
    out[3] = atomic_load_explicit(&st_aot_moved, memory_order_relaxed);
    out[4] = atomic_load_explicit(&st_aot_fixed, memory_order_relaxed);
    out[5] = atomic_load_explicit(&st_aot_busy, memory_order_relaxed);
}
__attribute__((constructor)) static void jit_diag_register(void) {
    ish_diag_jit_counts = jit_diag_counts;
}

// Look b up in the images of its module: those recorded from
// this very file first, so that with several images of one family linked in,
// the one made from this build wins wherever it has the block; then other
// versions, through the memo.
static const struct aot_trans *aot_lookup(const struct mod_info *mi, const struct fiber_block *b, const struct jit_units *U,
                                          const uint32_t *key, unsigned nkey, struct aot_place *place, uint64_t off,
                                          const struct aot_module **found, uint64_t *dbase, bool *fixed) {
    *dbase = b->addr - off;
    *fixed = false;
    const struct aot_trans *t = aot_find_same(mi->same, b, U, key, nkey, found);
    if (t || !mi->family)
        return t;
    uint64_t h2, h = reg_hash(key, nkey, &h2);
    struct aot_memo *set = aot_memo ? &aot_memo[h & ((1u << AOT_MEMO_BITS) - 2)] : NULL;
    pthread_mutex_t *lock = stripe_of((uintptr_t) set);
    if (set) {
        pthread_mutex_lock(lock);
        struct aot_memo mo = set[0].h == h && set[0].h2 == h2 ? set[0] : set[1];
        pthread_mutex_unlock(lock);
        if (mo.valid && mo.h == h && mo.h2 == h2) {
            // (its slot may be taken in this address space: aot_install() says)
            atomic_fetch_add_explicit(&st_memo_hits, 1, memory_order_relaxed);
            if (mo.trans < 0)
                return NULL;
            *found = aot_images[mo.img];
            *dbase = b->addr - off + (uint64_t) mo.dshift;
            *fixed = mo.fixed;
            return &(*found)->trans[mo.trans];
        }
    }
    uint64_t ts = jit_ticks();
    t = aot_find_family(mi->family, b, U, key, nkey, place, off, found, dbase, fixed);
    atomic_fetch_add_explicit(&st_search_ticks, jit_ticks() - ts, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_search_n, 1, memory_order_relaxed);
    if (set) {
        struct aot_memo mo = {.h = h, .h2 = h2, .trans = -1, .valid = 1};
        if (t) {
            for (unsigned i = 0; i < aot_nimages; i++)
                if (aot_images[i] == *found) mo.img = (int32_t) i;
            mo.trans = (int32_t) (t - (*found)->trans);
            mo.dshift = (int64_t) (*dbase - (b->addr - off));
            mo.fixed = *fixed;
        }
        // an empty way, else the one not refilled last time
        pthread_mutex_lock(lock);
        set[!set[0].valid ? 0 : !set[1].valid ? 1 : (h >> AOT_MEMO_BITS) & 1] = mo;
        pthread_mutex_unlock(lock);
    }
    return t;
}

// Translate b, or install an earlier translation with the same key.
static void jit_translate(struct fiber_block *b, const struct jit_units *U, struct em *e, uint32_t *key) {
    e->record = false;
    if (!pic_on) {
        jit_native(b, U, e);
        return;
    }
    uint64_t off, base;
    int mod = jit_locate(b->addr, &off, &base);
    struct asbestos *a = cm_tlb ? cm_tlb->mmu->asbestos : NULL;
    if (mod < 0 || !a || !U->n || !one_mapping(U, mod, base))
        return;
    // This process's own translations need a context with room for CTX_MAX
    // indices (8MB of address space, per module mapping of every guest
    // process, all in this one host process): not made when only images run.
    struct jit_ctx *ctx = NULL;
    if (!aot_only && !(ctx = ctx_get(a, mod, base, NULL)))
        return;
    // Go programs, code a guest JIT made: most modules have no image
    struct mod_info *mi = aot_nimages ? mod_info_get(mod) : NULL;
    const struct aot_module *img = mi ? mi->aot : NULL;
    if (aot_only && !img)
        return;
    unsigned nkey = reg_key(b, U, mod, off, key);
    // for the registry (images are found by offset; aot_lookup() hashes for its memo)
    uint64_t h = aot_only ? 0 : reg_bucket_hash(key);
    struct aot_place place = {a, mod, base, NULL, NULL};
    uint64_t dbase = base;
    bool fixed = false;
    uint64_t t0 = jit_ticks();
    const struct aot_trans *at = img && !aot_off ? aot_lookup(mi, b, U, key, nkey, &place, off, &img, &dbase, &fixed)
                                                 : NULL;
    if (img) {
        atomic_fetch_add_explicit(&st_find_ticks, jit_ticks() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&mi->blocks, 1, memory_order_relaxed);
    }
    if (at) {
        struct jit_ctx *actx = ctx_get(a, mod, base, img);
        if (!actx)
            return;
        if (!aot_install(b, actx, at, img->entry_off, dbase)) {
            atomic_fetch_add_explicit(&st_aot_busy, 1, memory_order_relaxed);
            return;
        }
        bool moved = at->off != off;
        atomic_fetch_add_explicit(&st_aot, 1, memory_order_relaxed);
        if (moved)
            atomic_fetch_add_explicit(&st_aot_moved, 1, memory_order_relaxed);
        if (fixed) {
            atomic_fetch_add_explicit(&st_aot_fixed, 1, memory_order_relaxed);
            diag_count_fixed(at, key, nkey);
        }
        atomic_fetch_add_explicit(&mi->hits, 1, memory_order_relaxed);
        if (moved)
            atomic_fetch_add_explicit(&mi->moved, 1, memory_order_relaxed);
        return;
    }
    if (aot_only)
        return;
    // Recording translates only the recorded module: the others' code would
    // only take room in the code region (once it is full nothing more is
    // translated, so nothing more recorded) and their blocks run as gadgets.
    if (rec_file && !rec_module(mod))
        return;
    pthread_mutex_lock(&reg_lock);
    if (!reg_table)
        reg_table = calloc(REG_BUCKETS, sizeof(*reg_table));
    struct reg_entry *r = reg_table ? reg_table[h & (REG_BUCKETS - 1)] : NULL;
    for (; r; r = r->next)
        if (r->hash == h && r->nkey == nkey && !memcmp(r->key, key, nkey * 4))
            break;
    unsigned idx = 0;
    if (!r && reg_table)
        idx = mod_tables_fit(mod) ? mod_next_idx[mod]++ : CTX_MAX;
    pthread_mutex_unlock(&reg_lock);
    if (r) {
        stream_bind(b, r);
        reg_install(b, ctx, r);
        atomic_fetch_add_explicit(&st_shared, 1, memory_order_relaxed);
        return;
    }
    if (!reg_table || idx >= CTX_MAX)
        return;
    // The code may run as soon as the first segment is installed.
    e->record = rec_module(mod);
    e->idx = idx;
    e->base = base;
    b->jit_ctx = ctx;
    slot_set(ctx, idx, b, base, base);
    jit_native(b, U, e);
    if (e->ninst > sizeof(e->inst) / sizeof(e->inst[0]))
        return;
    r = malloc(sizeof(*r) + nkey * 4);
    if (!r)
        return;
    r->seg = malloc(e->ninst * sizeof(*r->seg) + 1);
    if (!r->seg) {
        free(r);
        return;
    }
    r->hash = h;
    r->nkey = nkey;
    r->idx = idx;
    for (int i = 0; i < FIBER_LINKS; i++)
        r->link[i] = b->native_link[i];
    r->nseg = e->ninst;
    memcpy(r->key, key, nkey * 4);
    for (unsigned i = 0; i < e->ninst; i++) {
        r->seg[i].pos = e->inst[i].pos;
        r->seg[i].code = e->inst[i].code;
        r->seg[i].rec = e->inst[i].rec;
    }
    pthread_mutex_lock(&reg_lock);
    r->next = reg_table[h & (REG_BUCKETS - 1)];
    reg_table[h & (REG_BUCKETS - 1)] = r;
    pthread_mutex_unlock(&reg_lock);
    stream_bind(b, r);
}

// Host fault inside native code: the pinned guest registers only live in host
// registers, so copy them from the signal context into cpu_state before the
// crash-recovery path re-runs the block.
bool jit_is_native(uintptr_t pc) {
    const struct aot_module *img;
    return region && ((pc >= (uintptr_t) region && pc < (uintptr_t) region + REGION_SIZE) || in_aot_text(pc, &img));
}

bool jit_crash_sync_regs(uintptr_t pc, const uint64_t *x, uint64_t pstate) {
    if (!region || n_pinned <= 0)
        return false;
    const struct aot_module *img = NULL;
    bool in_region = pc >= (uintptr_t) region && pc < (uintptr_t) region + REGION_SIZE;
    if (!in_region && !in_aot_text(pc, &img))
        return false;
    char *cpu = (char *) x[1];
    // Faults only happen at guest accesses, which in a loop block are all in
    // the promoted body. (Blocking lock: this runs in a signal handler, but
    // only for faults inside native code, never from within loopmap_add.)
    struct loopmap lm = {0};
    if (in_region) {
        pthread_mutex_lock(&loopmap_lock);
        for (unsigned k = 0; k < nloopmaps; k++)
            if (pc >= loopmaps[k].lo && pc < loopmaps[k].hi) { lm = loopmaps[k]; break; }
        pthread_mutex_unlock(&loopmap_lock);
    } else {
        for (unsigned k = 0; k < img->ntrans; k++) {
            const struct aot_loop *l = aot_rel(&img->trans[k].loop);
            if (!l || pc < (uintptr_t) l->lo || pc >= (uintptr_t) l->hi)
                continue;
            lm.n = l->n;
            memcpy(lm.g, l->g, 8); memcpy(lm.d, l->d, 8); memcpy(lm.h, l->h, 8);
            break;
        }
    }
    for (int i = 0; i < n_pinned; i++) {
        bool donor = false;
        for (unsigned k = 0; k < lm.n; k++) donor |= lm.d[k] == pin_guest[i];
        if (!donor)
            *(uint64_t *) (cpu + greg_off(pin_guest[i])) = x[pin_host[i]];
    }
    for (unsigned k = 0; k < lm.n; k++)
        if (lm.g[k] >= 0)   // a fold (< 0) holds no guest register
            *(uint64_t *) (cpu + greg_off(lm.g[k])) = x[lm.h[k]];
#if ISH_JIT_OPT
    if (live_flags)
        *(uint32_t *) (cpu + offsetof(struct cpu_state, nzcv)) = (uint32_t) pstate & 0xF0000000u;
#else
    (void) pstate;
#endif
    return true;
}

#ifdef __APPLE__
bool jit_crash_sync(void *ucontext) {
    ucontext_t *uc = ucontext;
    uint64_t x[31];
    for (int i = 0; i < 29; i++)
        x[i] = uc->uc_mcontext->__ss.__x[i];
    x[29] = uc->uc_mcontext->__ss.__fp;
    x[30] = uc->uc_mcontext->__ss.__lr;
    return jit_crash_sync_regs(uc->uc_mcontext->__ss.__pc, x, uc->uc_mcontext->__ss.__cpsr);
}
#elif defined(__linux__)
bool jit_crash_sync(void *ucontext) {
    ucontext_t *uc = ucontext;
    uint64_t x[31];
    for (int i = 0; i < 31; i++)
        x[i] = uc->uc_mcontext.regs[i];
    return jit_crash_sync_regs(uc->uc_mcontext.pc, x, uc->uc_mcontext.pstate);
}
#endif


// ================================================================ code map
//
// ISH_JIT_MAP=<file>: remember which guest code every block and native
// segment came from, as (module path, file offset), and write it at exit:
//   M <id> <blocks> <translated units> <segments> <code bytes> <path>
//   S <host code> <words> <id> <file offset of the first unit> <guest pc> <units> <first insn>
// Host PC samples of native code resolve to modules through the S lines; the
// same identity is what a recorder needs to find the code in another process.

// A module is one file build: its ELF build-id when it has one (wherever it
// is installed), else its path.
struct cm_module {
    char path[256];              // the first path it was seen at
    uint8_t id[20], id_len;      // NT_GNU_BUILD_ID, id_len 0 if none
    uint64_t blocks, units, segments, bytes;
};
#if ISH_JIT_OPT
struct cm_segment { uint64_t code, off, pc; uint32_t words, units, insn; int mod; char *roles; };
#else
struct cm_segment { uint64_t code, off, pc; uint32_t words, units, insn; int mod; };
#endif
static bool cm_on;
static pthread_mutex_t cm_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cm_module *cm_mods;
static unsigned cm_nmods, cm_capmods;
static struct cm_segment *cm_segs;
static size_t cm_nsegs, cm_capsegs;

// NT_GNU_BUILD_ID of the ELF file behind fd (at most 20 bytes); 0 if none.
static unsigned elf_build_id(struct fd *fd, uint8_t id[20]) {
    uint8_t eh[64];
    if (!fd->ops->pread || fd->ops->pread(fd, eh, sizeof(eh), 0) != sizeof(eh))
        return 0;
    if (memcmp(eh, "\177ELF\2\1", 6) != 0)   // 64-bit little endian
        return 0;
    uint64_t phoff;
    uint16_t phentsize, phnum;
    memcpy(&phoff, eh + 0x20, 8);
    memcpy(&phentsize, eh + 0x36, 2);
    memcpy(&phnum, eh + 0x38, 2);
    uint8_t ph[64 * 56];
    if (phentsize != 56 || phnum == 0 || phnum > 64 ||
        fd->ops->pread(fd, ph, (size_t) phnum * 56, (off_t) phoff) != (ssize_t) phnum * 56)
        return 0;
    for (unsigned i = 0; i < phnum; i++) {
        uint32_t type;
        uint64_t noff, nsize;
        memcpy(&type, ph + 56 * i, 4);
        memcpy(&noff, ph + 56 * i + 8, 8);
        memcpy(&nsize, ph + 56 * i + 32, 8);
        uint8_t n[1024];
        if (type != 4 /* PT_NOTE */ || nsize > sizeof(n) || fd->ops->pread(fd, n, nsize, (off_t) noff) != (ssize_t) nsize)
            continue;
        for (uint64_t p = 0; p + 12 <= nsize;) {
            uint32_t namesz, descsz, ntype;
            memcpy(&namesz, n + p, 4);
            memcpy(&descsz, n + p + 4, 4);
            memcpy(&ntype, n + p + 8, 4);
            uint64_t name = p + 12, desc = name + ((namesz + 3u) & ~3u);
            if (desc + descsz > nsize)
                break;
            if (ntype == 3 /* NT_GNU_BUILD_ID */ && namesz == 4 && !memcmp(n + name, "GNU", 4) &&
                descsz > 0 && descsz <= 20) {
                memcpy(id, n + desc, descsz);
                return descsz;
            }
            p = desc + ((descsz + 3u) & ~3u);
        }
    }
    return 0;
}

static int cm_module_of(const char *path, const uint8_t *id, unsigned id_len) {
    for (unsigned i = 0; i < cm_nmods; i++)
        if (id_len ? cm_mods[i].id_len == id_len && !memcmp(cm_mods[i].id, id, id_len)
                   : !cm_mods[i].id_len && !strcmp(cm_mods[i].path, path))
            return (int) i;
    if (cm_nmods == cm_capmods) {
        unsigned cap = cm_capmods ? 2 * cm_capmods : 64;
        struct cm_module *m = realloc(cm_mods, cap * sizeof(*m));
        if (!m)
            return -1;
        cm_mods = m;
        cm_capmods = cap;
    }
    struct cm_module *m = &cm_mods[cm_nmods];
    memset(m, 0, sizeof(*m));
    snprintf(m->path, sizeof(m->path), "%s", path);
    memcpy(m->id, id, id_len);
    m->id_len = (uint8_t) id_len;
    return (int) cm_nmods++;
}

// Module and file offset of guest address pc, and the data
// mapped there. The caller runs guest code, so the address space is
// read-locked.
static int cm_locate(addr_t pc, uint64_t *off, struct data **datap) {
    *off = 0;
    if (!cm_tlb)
        return -1;
    struct mem *mem = container_of(cm_tlb->mmu, struct mem, mmu);
    struct pt_entry *pt = mem_pt(mem, PAGE(pc));
    struct data *data = pt_data(pt);   // once: pt_unmap_fast() may be taking it out
    if (data == NULL)
        return -1;
    if (datap)
        *datap = data;
    // realfs maps the file from file_offset rounded down to a host page, and
    // pt->offset counts from there.
    if (data->fd)
        *off = data->file_offset - data->file_offset % real_page_size + pt->offset + PGOFFSET(pc);
    // Looked up once per mapping (shared by forked address spaces).
    int known = __atomic_load_n(&data->jit_mod, __ATOMIC_ACQUIRE);
    if (known)
        return known - 1;
    char path[MAX_PATH] = "[anon]";
    uint8_t id[20];
    unsigned id_len = 0;
    if (data->name) {
        snprintf(path, sizeof(path), "%s", data->name);
    } else if (data->fd) {
        if (generic_getpath(data->fd, path) < 0)
            snprintf(path, sizeof(path), "[unnamed file]");
        id_len = elf_build_id(data->fd, id);
    }
    pthread_mutex_lock(&cm_lock);
    int mod = cm_module_of(path, id, id_len);
    pthread_mutex_unlock(&cm_lock);
    if (mod >= 0)
        __atomic_store_n(&data->jit_mod, mod + 1, __ATOMIC_RELEASE);
    return mod;
}

static int jit_locate(addr_t pc, uint64_t *off, uint64_t *base) {
    struct data *data;
    int mod = cm_locate(pc, off, &data);
    bool anon = mod >= 0 && !data->fd;
    if (mod < 0)
        return -1;
    if (anon)
        *off = pc;
    *base = pc - *off;
    return mod;
}

int jit_prof_locate(struct tlb *tlb, addr_t pc, uint64_t *off) {
    struct tlb *saved = cm_tlb;
    cm_tlb = tlb;
    uint64_t base;
    int mod = jit_locate(pc, off, &base);
    cm_tlb = saved;
    return mod;
}

void jit_module_path(int mod, char *buf, size_t size) {
    pthread_mutex_lock(&cm_lock);
    snprintf(buf, size, "%s", (unsigned) mod < cm_nmods ? cm_mods[mod].path : "?");
    pthread_mutex_unlock(&cm_lock);
}

// Was image m recorded from this module (IMG_SAME: by build-id when both have
// one, the same build anywhere in the file system, else by path), or from
// another version of it (IMG_FAMILY: the file name matches the image's
// family pattern, e.g. "libz.so.1*")? Either way every block is still
// checked word by word before it gets recorded code, so the pattern only
// picks which images to search.
static int mod_match(int mod, const struct aot_module *m) {
    pthread_mutex_lock(&cm_lock);
    int match = IMG_NONE;
    if (mod >= 0 && (unsigned) mod < cm_nmods) {
        const struct cm_module *c = &cm_mods[mod];
        bool same = c->id_len && m->build_id_len ? c->id_len == m->build_id_len && !memcmp(c->id, m->build_id, c->id_len)
                                                 : !strcmp(c->path, m->path);
        const char *name = strrchr(c->path, '/');
        name = name ? name + 1 : c->path;
        if (same)
            match = IMG_SAME;
        else if (aot_family && m->family && fnmatch(m->family, name, 0) == 0)
            match = IMG_FAMILY;
    }
    pthread_mutex_unlock(&cm_lock);
    return match;
}

static bool module_path_has(int mod, const char *sub) {
    pthread_mutex_lock(&cm_lock);
    bool has = mod >= 0 && (unsigned) mod < cm_nmods && strstr(cm_mods[mod].path, sub);
    pthread_mutex_unlock(&cm_lock);
    return has;
}

// ---- ISH_JIT_RECORD: one JSON object per translation
//   {"mod", "off", "idx", "key": [...], "keysym": {"i": "sym"}, "segs": [
//     {"pos", "code" (host address), "words": [...],
//      "rel": [[at, "sym", name] | [at, "exit"] | [at, "stub", id]],
//      "links": [[slot, at, target translation | -1, target segment, target word]],
//      "loop": [head, end, [promoted], [donors], [host regs]] | null}]}
// Host addresses become symbol names (gadgets, fiber_ret, ...; "@region" for
// the code region); a direct link resolves to the translation it went to.
// The header has the shared stubs: "exit_stub" (words) and "stubs" (id 1...:
// {"words", "rel"}), which an image carries copies of.

static void rec_sym(FILE *f, uintptr_t p) {
#ifdef _WIN32
    // No dladdr: "=<rva>" for an address in ish.exe, named afterwards from its
    // symbol table (tools/jit_aot on Windows), "?<address>" for anything else.
    extern char __ImageBase;
    uintptr_t base = (uintptr_t) &__ImageBase;
    if (p == (uintptr_t) region)
        fputs("\"@region\"", f);
    else if (p >= base && p - base < (256u << 20))
        fprintf(f, "\"=%llx\"", (unsigned long long) (p - base));
    else
        fprintf(f, "\"?%llx\"", (unsigned long long) p);
#else
    Dl_info info;
    if (p == (uintptr_t) region) {
        fputs("\"@region\"", f);
    } else if (dladdr((void *) p, &info) && info.dli_sname && (uintptr_t) info.dli_saddr == p) {
        fprintf(f, "\"%s\"", info.dli_sname);
    } else if (dladdr((void *) p, &info) && info.dli_sname) {
        fprintf(f, "\"%s+%lu\"", info.dli_sname, (uintptr_t) (p - (uintptr_t) info.dli_saddr));
    } else {
        fprintf(f, "\"?%lx\"", (uintptr_t) p);
    }
#endif
}

static void rec_rels(FILE *f, const struct rec_seg *rs) {
    for (unsigned j = 0; j < rs->nrel; j++) {
        fprintf(f, "%s[%u, ", j ? ", " : "", rs->rel[j].at);
        if (rs->rel[j].kind == REL_EXIT && rs->rel[j].val == STUB_EXIT) {
            fprintf(f, "\"exit\"]");
        } else if (rs->rel[j].kind == REL_EXIT) {
            fprintf(f, "\"stub\", %lu]", (uintptr_t) rs->rel[j].val);
        } else {
            fprintf(f, "\"sym\", ");
            rec_sym(f, rs->rel[j].val);
            fprintf(f, "]");
        }
    }
}

struct rec_where { uintptr_t lo, hi; unsigned t, seg; };
static int rec_where_cmp(const void *a, const void *b) {
    uintptr_t x = ((const struct rec_where *) a)->lo, y = ((const struct rec_where *) b)->lo;
    return x < y ? -1 : x > y;
}

static void rec_write(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    pthread_mutex_lock(&reg_lock);
    // Pass 1: the recorded translations, in a fixed order, and where their code is.
    size_t n = 0, cap = 1024, nw = 0, capw = 4096;
    struct reg_entry **t = malloc(cap * sizeof(*t));
    struct rec_where *w = malloc(capw * sizeof(*w));
    for (unsigned bkt = 0; reg_table && bkt < REG_BUCKETS && t && w; bkt++) {
        for (struct reg_entry *r = reg_table[bkt]; r; r = r->next) {
            if (!r->nseg || !r->seg[0].rec)
                continue;
            if (n == cap) t = realloc(t, (cap *= 2) * sizeof(*t));
            for (unsigned i = 0; i < r->nseg && t; i++) {
                if (nw == capw) w = realloc(w, (capw *= 2) * sizeof(*w));
                if (!w || !r->seg[i].rec) break;
                w[nw++] = (struct rec_where) {(uintptr_t) r->seg[i].code,
                                              (uintptr_t) r->seg[i].code + 4 * r->seg[i].rec->nwords, (unsigned) n, i};
            }
            if (t) t[n++] = r;
        }
    }
    if (t && w)
        qsort(w, nw, sizeof(*w), rec_where_cmp);
    // The conventions the code was generated with.
    // region_full: the code region filled up, so the recording misses what ran after that.
    fprintf(f, "{\"header\": {\"abi\": %u, \"prologue_words\": %d, \"entry_off\": %lu, \"n_pinned\": %d, "
            "\"region_full\": %s, \"region_used\": %zu, \"exit_stub\": [",
            jit_abi(), prologue_words, (uintptr_t) entry_off(), n_pinned, region_full ? "true" : "false",
            region_full ? (size_t) REGION_SIZE : (size_t) region_used);
    for (unsigned i = 0; i < exit_stub_words; i++)
        fprintf(f, "%s%u", i ? ", " : "", ((uint32_t *) exit_stub)[i]);
    fprintf(f, "], \"stubs\": [");
    for (int id = STUB_GENERIC; id < NSTUBS && stub_rec[id]; id++) {
        fprintf(f, "%s{\"words\": [", id > STUB_GENERIC ? ", " : "");
        for (unsigned j = 0; j < stub_rec[id]->nwords; j++)
            fprintf(f, "%s%u", j ? ", " : "", stub_rec[id]->words[j]);
        fprintf(f, "], \"rel\": [");
        rec_rels(f, stub_rec[id]);
        fprintf(f, "]}");
    }
    fprintf(f, "]}}\n");
    // Pass 2: write them.
    for (size_t k = 0; t && w && k < n; k++) {
        struct reg_entry *r = t[k];
        uint64_t off = r->key[1] | (uint64_t) r->key[2] << 32;
        fprintf(f, "{\"mod\": ");
        pthread_mutex_lock(&cm_lock);
        fprintf(f, "\"%s\"", r->key[0] < cm_nmods ? cm_mods[r->key[0]].path : "?");
        pthread_mutex_unlock(&cm_lock);
        fprintf(f, ", \"off\": %llu, \"idx\": %u, \"key\": [", (unsigned long long) off, r->idx);
        for (unsigned i = 0; i < r->nkey; i++)
            fprintf(f, "%s%u", i ? ", " : "", r->key[i]);
        fprintf(f, "], \"keysym\": {");
        // gadget pointer of each unit: key words REG_KEY_HDR + 9 * unit + 7 / 8
        for (unsigned u = 0, first = 1; REG_KEY_HDR + 9 * u + 8 < r->nkey; u++) {
            uintptr_t g = r->key[REG_KEY_HDR + 9 * u + 7] | (uintptr_t) r->key[REG_KEY_HDR + 9 * u + 8] << 32;
            if (!g) continue;
            fprintf(f, "%s\"%u\": ", first ? "" : ", ", REG_KEY_HDR + 9 * u + 7);
            rec_sym(f, g);
            first = 0;
        }
        fprintf(f, "}, \"segs\": [");
        for (unsigned i = 0; i < r->nseg; i++) {
            const struct rec_seg *rs = r->seg[i].rec;
            if (!rs) continue;
            fprintf(f, "%s{\"pos\": %u, \"code\": %lu, \"words\": [", i ? ", " : "", r->seg[i].pos,
                    (uintptr_t) r->seg[i].code);
            for (unsigned j = 0; j < rs->nwords; j++)
                fprintf(f, "%s%u", j ? ", " : "", rs->words[j]);
            fprintf(f, "], \"rel\": [");
            rec_rels(f, rs);
            fprintf(f, "], \"links\": [");
            for (int slot = 0, first = 1; slot < FIBER_LINKS; slot++) {
                if (rs->link_at[slot] < 0) continue;
                uint32_t *site = (uint32_t *) (r->seg[i].code + 4 * (unsigned) rs->link_at[slot]);
                uint64_t lit = __atomic_load_n((uint64_t *) (site + 1), __ATOMIC_ACQUIRE);
                long tt = -1, ts = 0, tw = 0;
                if (lit != LINK_UNSET) {
                    uintptr_t target = (uintptr_t) site + lit;
                    size_t lo = 0, hi = nw;
                    while (lo < hi) {
                        size_t mid = (lo + hi) / 2;
                        if (w[mid].lo <= target) lo = mid + 1; else hi = mid;
                    }
                    if (lo && target < w[lo - 1].hi) {
                        tt = w[lo - 1].t;
                        ts = w[lo - 1].seg;
                        tw = (long) (target - w[lo - 1].lo) / 4;
                    }
                }
                fprintf(f, "%s[%d, %d, %ld, %ld, %ld]", first ? "" : ", ", slot, rs->link_at[slot], tt, ts, tw);
                first = 0;
            }
            fprintf(f, "], \"loop\": ");
            if (rs->loop) {
                fprintf(f, "[%d, %d, [", rs->loop_head, rs->body_end);
                for (unsigned j = 0; j < rs->npromo; j++) fprintf(f, "%s%d", j ? ", " : "", rs->promo_g[j]);
                fprintf(f, "], [");
                for (unsigned j = 0; j < rs->npromo; j++) fprintf(f, "%s%d", j ? ", " : "", rs->donor_g[j]);
                fprintf(f, "], [");
                for (unsigned j = 0; j < rs->npromo; j++) fprintf(f, "%s%d", j ? ", " : "", rs->promo_h[j]);
                fprintf(f, "]]");
            } else {
                fprintf(f, "null");
            }
            fprintf(f, "}");
        }
        fprintf(f, "]}\n");
    }
    pthread_mutex_unlock(&reg_lock);
    free(t);
    free(w);
    fclose(f);
}

static void cm_block(struct fiber_block *b) {
    uint64_t off;
    int mod = cm_locate(b->addr, &off, NULL);
    pthread_mutex_lock(&cm_lock);
    if (mod >= 0)
        cm_mods[mod].blocks++;
    pthread_mutex_unlock(&cm_lock);
}

#if ISH_JIT_OPT
static void cm_segment(const struct jit_units *U, unsigned first, unsigned end,
                       const uint8_t *code, unsigned words, const uint8_t *roles) {
    char *r = malloc(words + 1);
    if (r) {
        memcpy(r, roles, words);
        r[words] = 0;
    }
#else
static void cm_segment(const struct jit_units *U, unsigned first, unsigned end,
                       const uint8_t *code, unsigned words) {
#endif
    uint64_t off;
    int mod = cm_locate(U->u[first].pc, &off, NULL);
    pthread_mutex_lock(&cm_lock);
    if (mod >= 0) {
        cm_mods[mod].units += end - first;
        cm_mods[mod].segments++;
        cm_mods[mod].bytes += 4 * (uint64_t) words;
    }
    if (cm_nsegs == cm_capsegs) {
        size_t cap = cm_capsegs ? 2 * cm_capsegs : 65536;
        struct cm_segment *n = realloc(cm_segs, cap * sizeof(*n));
        if (!n) {
            pthread_mutex_unlock(&cm_lock);
            return;
        }
        cm_segs = n;
        cm_capsegs = cap;
    }
    cm_segs[cm_nsegs++] = (struct cm_segment) {
#if ISH_JIT_OPT
        (uint64_t) (uintptr_t) code, off, U->u[first].pc, words, end - first, U->u[first].w[0], mod, r};
#else
        (uint64_t) (uintptr_t) code, off, U->u[first].pc, words, end - first, U->u[first].w[0], mod};
#endif
    pthread_mutex_unlock(&cm_lock);
}

static void cm_write(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    pthread_mutex_lock(&cm_lock);
    for (unsigned i = 0; i < cm_nmods; i++)
        fprintf(f, "M %u %llu %llu %llu %llu %s\n", i, (unsigned long long) cm_mods[i].blocks,
                (unsigned long long) cm_mods[i].units, (unsigned long long) cm_mods[i].segments,
                (unsigned long long) cm_mods[i].bytes, cm_mods[i].path);
    for (size_t i = 0; i < cm_nsegs; i++)
        fprintf(f, "S %llx %u %d %llx %llx %u %08x\n", (unsigned long long) cm_segs[i].code, cm_segs[i].words,
                cm_segs[i].mod, (unsigned long long) cm_segs[i].off, (unsigned long long) cm_segs[i].pc,
                cm_segs[i].units, cm_segs[i].insn);
#if ISH_JIT_OPT
    for (size_t i = 0; i < cm_nsegs; i++)
        if (cm_segs[i].roles)
            fprintf(f, "R %llx %s\n", (unsigned long long) cm_segs[i].code, cm_segs[i].roles);
#endif
    pthread_mutex_unlock(&cm_lock);
    fclose(f);
}

// ================================================================ entry

int jit_control(const char *cmd, size_t len) {
    while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == ' '))
        len--;
    if (len == 2 && !memcmp(cmd, "on", 2)) {
        aot_off = false;
        return 0;
    }
    if (len == 3 && !memcmp(cmd, "off", 3)) {
        aot_off = true;
        return 0;
    }
    return -1;
}

// /proc/ish/jit: what runs and whether the AOT images are being used.
size_t jit_describe(char *buf, size_t size) {
    size_t n = 0;
#define OUT(...) do { if (n < size) n += (size_t) snprintf(buf + n, size - n, __VA_ARGS__); } while (0)
    const char *mode = !jit_on ? "off (gadgets only)" :
                       aot_only ? "AOT images only (no executable memory)" :
                       pic_on ? "JIT, position-independent" : "JIT";
    OUT("mode: %s\n", mode);
#ifndef ISH_JIT_NO_EMIT
    OUT("executable memory: %s\n", emit_note);
#endif
    if (jit_on && !aot_only)
#if ISH_JIT_FLUSH
        OUT("code region: %.1f of %u MB used%s, started over %u times\n",
            (region_full ? REGION_SIZE : (size_t) region_used) / 1048576.0, REGION_SIZE >> 20,
            region_full ? " (full: blocks compiled since run as gadgets)" : "", region_flushes);
#else
        OUT("code region: %.1f of %u MB used%s\n",
            (region_full ? REGION_SIZE : (size_t) region_used) / 1048576.0, REGION_SIZE >> 20,
            region_full ? " (full: blocks compiled since run as gadgets)" : "");
#endif
    OUT("AOT: %s (echo on|off > /proc/ish/jit; affects blocks compiled afterwards, i.e. new processes)\n",
        aot_off ? "off" : "on");
    OUT("blocks translated or looked up: %llu, AOT installs: %llu (moved: %llu, with pc-relative immediates "
        "fixed: %llu, slot taken elsewhere: %llu), reused: %llu\n", (unsigned long long) st_blocks,
        (unsigned long long) st_aot, (unsigned long long) st_aot_moved, (unsigned long long) st_aot_fixed,
        (unsigned long long) st_aot_busy, (unsigned long long) st_shared);
    OUT("gadget streams kept: %llu (%zu MB), reused: %llu, stale: %llu (ISH_JIT_STREAM=0 turns off)\n",
        (unsigned long long) st_stream_kept, stream_bytes >> 20, (unsigned long long) st_stream_hits,
        (unsigned long long) st_stream_stale);
    OUT("other versions: %s (ISH_AOT_FAMILY=0 turns off)\n", aot_family ? "images serve their family" : "off");
    OUT("image lookups: %.1f ms (%llu answered from the memo; %llu searches of other versions: %.1f ms)\n",
        jit_ticks_ms(st_find_ticks), (unsigned long long) st_memo_hits,
        (unsigned long long) st_search_n, jit_ticks_ms(st_search_ticks));
    OUT("images: %u in use, %u rejected (abi %08x)\n", aot_nimages, aot_nrejected, jit_abi());
    for (unsigned i = 0; i < aot_nimages; i++)
        OUT("  ok        %s (%u translations, family %s)\n", aot_images[i]->path, aot_images[i]->ntrans,
            aot_images[i]->family ? aot_images[i]->family : "-");
    for (unsigned i = 0; i < aot_nrejected; i++)
        OUT("  rejected  %s (made by an ish with other conventions or layouts)\n", aot_rejected[i]->path);
    // Modules that have an image: hits tell whether the module file is the
    // one the image was recorded from (no hits at all: a different version).
    pthread_mutex_lock(&reg_lock);
    OUT("modules with an image (blocks / AOT hits / of which moved):\n");
    unsigned nmods = cm_nmods < MOD_INFO_MAX ? cm_nmods : MOD_INFO_MAX;
    uint64_t loaded = 0;
    for (unsigned m = 0; m < nmods; m++) {
        const struct mod_info *mi = mod_infos[m];
        if (!mi || !mi->aot)
            continue;
        loaded |= mi->same | mi->family;
        pthread_mutex_lock(&cm_lock);
        const char *path = cm_mods[m].path;
        pthread_mutex_unlock(&cm_lock);
        OUT("  %-40s %8llu / %-8llu / %-8llu %s\n", path, (unsigned long long) mi->blocks,
            (unsigned long long) mi->hits, (unsigned long long) mi->moved,
            mi->hits ? "" : mi->blocks ? "<- no match: module file differs from the recorded one" : "");
    }
    for (unsigned i = 0; i < aot_nimages; i++) {
        bool seen = loaded >> i & 1;
        if (!seen)
            OUT("  %-40s not loaded by any process yet\n", aot_images[i]->path);
    }
    pthread_mutex_unlock(&reg_lock);
#undef OUT
    return n < size ? n : size;
}

void jit_edge_dump(void);
void jit_report(void) {
    jit_edge_dump();
    // ISH_JIT_DUMP=<file>: [u64 region base][u64 bytes][code], for attributing
    // host PC samples to generated code.
    if (!jit_on)
        return;
    const char *dump = getenv("ISH_JIT_DUMP");
    if (dump) {
        FILE *f = fopen(dump, "wb");
        if (f) {
            uint64_t base = (uint64_t) (uintptr_t) region, used = region_used;
            fwrite(&base, 8, 1, f);
            fwrite(&used, 8, 1, f);
            fwrite(region, 1, used, f);
            fclose(f);
        }
    }
    const char *map = getenv("ISH_JIT_MAP");
    if (map && cm_on)
        cm_write(map);
    if (rec_file) {
        rec_write(rec_file);
        if (region_full)
            fprintf(stderr, "❌ JIT: the %u MB code region filled up: %s misses what ran after that\n",
                    REGION_SIZE >> 20, rec_file);
    }
#if ISH_SBA
    if (sba_jit && getenv("ISH_SBA_STATS"))
        sba_stats();
#endif
    if (!getenv("ISH_JIT_STATS"))
        return;
    fprintf(stderr,
            "🛠  JIT(%s): blocks %llu, segments %llu, units %llu, code %llu KB, compile %.1f ms | "
            "block ends %llu (not translated %llu, continued %llu), direct links %llu, loop blocks %llu | "
            "unsupported insns %llu, out of regs %llu | shared %llu, AOT %llu (%u images) | "
            "waited to get hot %llu (ISH_JIT_HOT=%u) | poll faults %llu, polls without a slow path %llu | taken sides gone on with %llu, loops with hoisted checks %llu, folded accesses %llu\n",
            dual_map ? (pic_on ? "dual-map, PIC" : "dual-map") : (pic_on ? "MAP_JIT, PIC" : "MAP_JIT"), st_blocks, st_segments, st_units, st_bytes / 1024, jit_ticks_ms(st_ticks),
            st_block_ends, st_block_end_fail, st_cont, st_links, st_loops, st_unsupported_insns, st_fail_regs, st_shared, st_aot, aot_nimages,
            st_deferred, hot_now(), (unsigned long long) st_poll_faults, (unsigned long long) st_poll_unset, (unsigned long long) st_inv, (unsigned long long) st_hoist, (unsigned long long) st_folded);
}

static pthread_once_t init_once = PTHREAD_ONCE_INIT;

static _Atomic bool init_ran;

// -1: the translator has not started (no guest code ran yet); 0: no code
// region, jit_exec_note() says why; 1: translating into a code region.
int jit_code_region_state(void) {
    return !atomic_load(&init_ran) ? -1 : region != NULL;
}

const char *jit_exec_note(void) {
#ifndef ISH_JIT_NO_EMIT
    return emit_note;
#else
    return "a build without the runtime JIT";
#endif
}

static void jit_init(void) {
    atomic_store(&init_ran, true);
    if (env_off("ISH_JIT"))
        return;
    // Without a code region (-Djit_emit=false, or no executable memory at
    // run time) only AOT images run: PIC conventions, nothing translated.
    bool have_region = false;
    bool dual = !TARGET_OS_OSX || getenv("ISH_JIT_DUALMAP") != NULL;
#ifndef ISH_JIT_NO_EMIT
    if (jit_exec_permitted()) {
        have_region = dual ? map_dual() : map_jit();
        if (!have_region)
            emit_note = "permitted, but mapping the code region failed";
    }
    // The app's log wants the answer either way; a CLI's stderr is the
    // guest's, so it hears only when the region could not be had.
#if defined(__APPLE__) && !TARGET_OS_OSX
    if (true)
#else
    if (!have_region)
#endif
        fprintf(stderr, "JIT: executable memory %s (%s)\n", have_region ? "on" : "off", emit_note);
#endif
    bool have_images = aot_nregistered > 0;
    if (!have_region && !have_images) {
        fprintf(stderr, "⚠️  JIT: no executable code region (%s), running gadgets only\n",
                dual ? "dual mapping" : "MAP_JIT");
        return;
    }
    link_off = env_off("ISH_JIT_LINK");
    stream_on = !env_off("ISH_JIT_STREAM");
    xentry_on = getenv("ISH_JIT_XENTRY") && !env_off("ISH_JIT_XENTRY");
    bigimm_on = !env_off("ISH_JIT_BIGIMM");
    if (getenv("ISH_JIT_STREAM_MB"))
        stream_cap = (size_t) atoi(getenv("ISH_JIT_STREAM_MB")) << 20;
    loop_off = env_off("ISH_JIT_LOOP");
    const char *hot = getenv("ISH_JIT_HOT");
    if (hot && atoi(hot) >= 1) {
        hot_after = atoi(hot) < 65535 ? (unsigned) atoi(hot) : 65535;   // jit_heat is 16 bits
        hot_grow = false;   // asked for a fixed threshold
    }
    simd_on = !env_off("ISH_JIT_SIMD");
    pin_on = !env_off("ISH_JIT_PIN");
#if ISH_JIT_OPT
#if ISH_SBA
    sba_jit = sba_on() && pin_on;   // the window base lives in x30, loaded with the pinned registers
    fastmem = sba_jit && have_region && !env_off("ISH_FASTMEM") && sba_fastmem();
#else
    sba_jit = fastmem = false;   // no shadow window on this host (yet)
#endif
    void *sh = mmap(NULL, REGION_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (sh == MAP_FAILED)
        fastmem = false;
    else
        fm_shadow = sh;
#endif
    // AOT images are PIC code, so PIC is the default once one is linked in.
    // On macOS it is the default anyway: translations are shared by every
    // process that maps the same code, so a new process (each shell command,
    // each python3) mostly finds its code translated already instead of
    // translating it again -- 20 `python3 -c pass` take half the time -- and
    // a long session no longer fills the code region with copies of the same
    // libraries (60 starts: 11 instead of 120+ MB). ISH_JIT_PIC=0 turns it off.
    const char *pic = getenv("ISH_JIT_PIC");
#ifdef _WIN32
    // Windows: PIC by default even without images. Its registry hands a
    // translation to every process of the kernel that runs the same code, so
    // the second python of a resident ish.exe starts like it had AOT images,
    // and the code region does not fill up with copies of the same blocks.
    pic_on = pic ? pic[0] == '1' : true;
#elif defined(__APPLE__)
    pic_on = pic ? pic[0] == '1' : have_images || TARGET_OS_OSX;
#else
    pic_on = pic ? pic[0] == '1' : have_images;
#endif
    if (!have_region)
        pic_on = true;
#if ISH_JIT_OPT
    live_flags = fastmem && pin_on && !env_off("ISH_JIT_LIVE_FLAGS");   // before pin_init(): the prologue has their load
    poll_on = fastmem && pin_on && !env_off("ISH_JIT_POLL");             // same: the prologue loads x15 differently
    poll_page_size = (size_t) sysconf(_SC_PAGESIZE);
#endif
    pin_init(pin_on);
#if ISH_JIT_OPT
    direct_on = pic_on && n_pinned && !link_off && !env_off("ISH_JIT_DIRECT");
    if (!n_pinned) live_flags = poll_on = false;
    cont_on = pic_on && n_pinned && !env_off("ISH_JIT_CONT");
    // The edge profile needs a block to run as gadgets a few times before it
    // is translated: where ISH_JIT_HOT is 1 (macOS) that is a second compile
    // of every block, 13% of a process's start, for a gain CoreMark does not
    // show; so there it is off unless asked for (ISH_JIT_PROF=1).
    const char *prof_env = getenv("ISH_JIT_PROF");
    prof_on = cont_on && (prof_env ? atoi(prof_env) != 0 : hot_after >= 8);
    hoist_on = !env_off("ISH_JIT_HOIST");
    fold_on = !env_off("ISH_JIT_FOLD");
    if (prof_on) {
        edge_tab = calloc(EDGE_N, sizeof(*edge_tab));
        if (!edge_tab) prof_on = false;
        else if (!hot && hot_after < 8) hot_after = 8;   // the profile needs the block to run as gadgets a few times
    }
#endif
    cm_on = getenv("ISH_JIT_MAP") != NULL;
    rec_file = pic_on && have_region ? getenv("ISH_JIT_RECORD") : NULL;
    rec_mod = getenv("ISH_JIT_RECORD_MOD") ? getenv("ISH_JIT_RECORD_MOD") : "ld-musl";
    // [T-ish-record-hot] ISH_JIT_RECORD_HOT=<n>: record only the blocks that
    // ran n times. A recording translates every block of the module at once,
    // and chromium's own code alone is more than the 120 MB code region holds
    // (what runs after it fills is missing from the image).
    const char *rec_hot_env = getenv("ISH_JIT_RECORD_HOT");
    if (rec_file && rec_hot_env && atoi(rec_hot_env) > 1) {
        rec_hot = true;
        hot_after = atoi(rec_hot_env) < 65535 ? (unsigned) atoi(rec_hot_env) : 65535;
    }
    if (have_region) {
        make_exit_stub();
        if (pic_on && n_pinned && !env_off("ISH_JIT_STUBS"))
            make_stubs();
        jit_exec_ready();
#if ISH_JIT_FLUSH
        region_start = region_used;
        const char *mb = getenv("ISH_JIT_REGION_MB");
        if (mb && atoi(mb) > 0 && ((size_t) atoi(mb) << 20) < REGION_SIZE)
            region_limit = (size_t) atoi(mb) << 20;
#endif
    }
    if (pic_on)
        aot_init();
    const char *fam = getenv("ISH_AOT_FAMILY");
    aot_family = !(fam && fam[0] == '0');
    const char *ao = getenv("ISH_JIT_AOT_ONLY");
    aot_only = pic_on && (!have_region || (ao && ao[0] == '1'));
    if (aot_only && !aot_nimages)
        return;
    jit_on = true;
}

// Per-thread scratch: the units of the block being compiled and the emitter.
struct jit_scratch {
    struct jit_units units;
    struct stream_hit hit;
    struct em em;
    uint32_t key[REG_KEY_MAX];
};
static pthread_key_t scratch_key;
static pthread_once_t scratch_once = PTHREAD_ONCE_INIT;
static __thread struct jit_scratch *scratch;
static struct jit_scratch *get_scratch(void);
static struct stream_hit *stream_hit_of(struct jit_units *U) {
    return &container_of(U, struct jit_scratch, units)->hit;
}
static struct stream_hit *stream_hit_here(void) {
    struct jit_scratch *s = get_scratch();
    return s ? &s->hit : NULL;
}

static void scratch_key_init(void) {
    pthread_key_create(&scratch_key, free);
}

static struct jit_scratch *get_scratch(void) {
    if (scratch)
        return scratch;
    pthread_once(&scratch_once, scratch_key_init);
    scratch = calloc(1, sizeof(*scratch));   // hit: no block yet
    if (scratch)
        pthread_setspecific(scratch_key, scratch);
    return scratch;
}

bool jit_enabled(void) {
    pthread_once(&init_once, jit_init);
    return jit_on;
}

struct jit_units *jit_units_begin(void) {
    pthread_once(&init_once, jit_init);
    if (!jit_on)
        return NULL;
    struct jit_scratch *s = get_scratch();
    if (!s)
        return NULL;
    s->units.n = 0;
    s->units.ncand = 0;
    return &s->units;
}

void jit_step_end(struct jit_units *U, const struct jit_step *step,
                  const struct gen_state *state, bool more, struct tlb *tlb) {
    if (!U || U->n > JIT_MAX_UNITS)
        return;
    cm_tlb = tlb;
    if (U->n == JIT_MAX_UNITS) {
        U->n++;   // overflow: leave the whole block to the gadgets
        return;
    }
    struct jit_unit *u = &U->u[U->n++];
    u->start = step->size;
    u->end = state->size;
    u->pc = step->ip;
    u->follow = step->follow_depth != state->b_follow_depth;
    u->last = !more;
    u->inv = state->ninv != step->ninv;
    u->slot[0] = state->njump > step->njump ? (int8_t) step->njump : -1;
    u->slot[1] = state->njump > step->njump + 1 ? (int8_t) (step->njump + 1) : -1;
    addr_t consumed = u->follow ? 4 : (u->inv ? state->inv_from : state->ip) - step->ip;
    if (state->ncont != step->ncont && !u->inv && U->ncand < 2) {
        U->cand_pc[U->ncand] = state->ip - 4;
        U->cand_target[U->ncand] = state->cont_target;
        U->ncand++;
    }
    u->n = consumed == 4 ? 1 : consumed == 8 ? 2 : 0;
    u->w[0] = u->w[1] = 0;
    for (unsigned k = 0; k < u->n; k++)
        tlb_read_code(tlb, step->ip + 4 * k, &u->w[k]);
}

void jit_block_init(struct fiber_block *b) {
    for (int i = 0; i < FIBER_LINKS; i++)
        b->native_link[i] = NULL;
    b->native_loop = NULL;
    b->native_entry = 0;
    b->jit_ctx = NULL;
    b->jit_idx = 0;
    b->jit_pending = NULL;
    b->jit_heat = 0;
    b->prof_pc = b->prof_target = 0;
}

static void jit_block_now(struct fiber_block *b, struct jit_units *U);
static bool jit_block_registered(struct fiber_block *b, const struct jit_units *U);

static void jit_block_(struct fiber_block *b, struct jit_units *U);
void jit_block(struct fiber_block *b, struct jit_units *U) {
    if (!U) {
        jit_block_(b, U);
        return;
    }
    // A block from the streams whose translation is known: installed, nothing
    // else to work out.
    struct stream_hit *h = stream_hit_of(U);
    if (h->reg && h->last_blk == b && h->ctx) {
        reg_install(b, h->ctx, h->reg);
        atomic_fetch_add_explicit(&st_shared, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&st_blocks, 1, memory_order_relaxed);
    } else {
        jit_block_(b, U);
    }
    *h = (struct stream_hit) {};
}

static void jit_block_(struct fiber_block *b, struct jit_units *U) {
    if (!U || U->n > JIT_MAX_UNITS)
        return;
    // Most blocks run a few times (start-up code): translating them costs more
    // than it saves, so a block waits until it has run hot_after times. AOT
    // images and recordings translate (look up) every block at once.
    if (hot_now() > 1 && !aot_nimages && (!rec_file || rec_hot)) {
        // ... unless the registry already holds its translation (the same
        // code ran in an earlier process): installing is a lookup, cheaper
        // than hot_after runs as gadgets, and every process start repeats
        // the code of the one before it.
        if (jit_block_registered(b, U))
            return;
        size_t size = offsetof(struct jit_units, u) + U->n * sizeof(U->u[0]);
        struct jit_units *keep = asbestos_mem_alloc(fiber_block_home(b), size);
        if (keep) {
            memcpy(keep, U, size);
            b->jit_pending = keep;
            atomic_fetch_add_explicit(&st_deferred, 1, memory_order_relaxed);
            return;
        }
    }
    jit_block_now(b, U);
}

// --- Edge profile (ISH_JIT_PROF) ---
// Which way a block's first conditional branch went, counted by the run loop
// while the block ran as gadgets (its gadgets always leave it there, so the
// next block's address tells). gen_cond_end() asks for it when a block is
// translated: a forward branch taken nearly every time has the block go on
// with its taken side. Keyed by the branch's guest address, one table per
// process (a fork takes a copy); open addressing, a full table loses counts.
static inline unsigned edge_hash(uint64_t pc) {
    return (unsigned) ((pc * 0x9E3779B97F4A7C15ull) >> (64 - EDGE_BITS));
}
void jit_edge_record(struct fiber_block *last, addr_t next) {
    if (!edge_tab || !last->prof_pc)
        return;
    bool fall = next == last->prof_pc + 4;
    if (!fall && next != last->prof_target)
        return;
    uint64_t pc = last->prof_pc;
    unsigned h = edge_hash(pc);
    for (int probe = 0; probe < 8; probe++) {
        unsigned i = (h + probe) & (EDGE_N - 1);
        uint64_t cur = atomic_load_explicit(&edge_tab[i].pc, memory_order_relaxed);
        if (cur == 0) {
            uint64_t expect = 0;
            if (!atomic_compare_exchange_strong(&edge_tab[i].pc, &expect, pc) && expect != pc)
                continue;
            cur = pc;
        }
        if (cur != pc)
            continue;
        atomic_fetch_add_explicit(fall ? &edge_tab[i].fall : &edge_tab[i].taken, 1, memory_order_relaxed);
        return;
    }
}
bool jit_edge_taken_biased(addr_t br_pc) {
    if (!edge_tab)
        return false;
    unsigned h = edge_hash(br_pc);
    for (int probe = 0; probe < 8; probe++) {
        unsigned i = (h + probe) & (EDGE_N - 1);
        uint64_t cur = atomic_load_explicit(&edge_tab[i].pc, memory_order_relaxed);
        if (cur == 0)
            return false;
        if (cur != br_pc)
            continue;
        uint32_t t = atomic_load_explicit(&edge_tab[i].taken, memory_order_relaxed);
        uint32_t f = atomic_load_explicit(&edge_tab[i].fall, memory_order_relaxed);
        return t >= 3 && t >= 4 * f;
    }
    return false;
}

void jit_edge_dump(void) {
    if (!edge_tab || !getenv("ISH_JIT_EDGE_DUMP")) return;
    unsigned n = 0, biased = 0;
    for (unsigned i = 0; i < EDGE_N; i++) {
        uint64_t pc = edge_tab[i].pc;
        if (!pc) continue;
        uint32_t t = edge_tab[i].taken, f = edge_tab[i].fall;
        n++;
        if (t >= 3 && t >= 4 * f) biased++;
        if (t + f >= 4) fprintf(stderr, "edge %llx taken %u fall %u\n", (unsigned long long) pc, t, f);
    }
    fprintf(stderr, "edges %u biased %u\n", n, biased);
}

bool jit_block_regen_wanted(struct fiber_block *b) {
    struct jit_units *U = b->jit_pending;
    if (!U || !edge_tab || U->n > JIT_MAX_UNITS)
        return false;
    for (unsigned i = 0; i < U->ncand; i++) {
        addr_t pc = U->cand_pc[i], t = U->cand_target[i];
        if (t > pc + 4 && PAGE(t) == PAGE(b->addr) && jit_edge_taken_biased(pc))
            return true;
    }
    return false;
}

bool jit_block_heat_due(struct fiber_block *b) {
    uint16_t heat = __atomic_load_n(&b->jit_heat, __ATOMIC_RELAXED);
    if (heat < 65535)
        __atomic_store_n(&b->jit_heat, ++heat, __ATOMIC_RELAXED);   // a lost count only delays it
    return heat >= hot_now();
}

void jit_block_heat(struct fiber_block *b, struct tlb *tlb) {
    struct jit_units *U = b->jit_pending;
    b->jit_pending = NULL;
    if (!U || !get_scratch())
        return;
    struct tlb *saved = cm_tlb;
    cm_tlb = tlb;
    jit_block_now(b, U);
    cm_tlb = saved;
    asbestos_mem_free(U);
}

// The registry's translation of b, if it has one, installed (jit_translate's
// shared path alone: no compiling, no AOT image lookup, no recording, no code map).
static bool jit_block_registered(struct fiber_block *b, const struct jit_units *U) {
    if (!pic_on || !reg_table || rec_file || cm_on || !U->n)
        return false;
    struct jit_scratch *s = get_scratch();
    if (!s)
        return false;
    uint64_t off, base;
    int mod = jit_locate(b->addr, &off, &base);
    struct asbestos *a = cm_tlb ? cm_tlb->mmu->asbestos : NULL;
    if (mod < 0 || !a || !one_mapping(U, mod, base))
        return false;
    unsigned nkey = reg_key(b, U, mod, off, s->key);
    uint64_t h = reg_bucket_hash(s->key);
    pthread_mutex_lock(&reg_lock);
    struct reg_entry *r = reg_table[h & (REG_BUCKETS - 1)];
    for (; r; r = r->next)
        if (r->hash == h && r->nkey == nkey && !memcmp(r->key, s->key, nkey * 4))
            break;
    pthread_mutex_unlock(&reg_lock);
    if (!r)
        return false;
    struct jit_ctx *ctx = ctx_get(a, mod, base, NULL);
    if (!ctx)
        return false;
    stream_bind(b, r);
    reg_install(b, ctx, r);
    atomic_fetch_add_explicit(&st_shared, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_blocks, 1, memory_order_relaxed);
    return true;
}

// ---- gadget streams of earlier processes (jit_stream_get / jit_stream_put)
//
// Every process decodes the same start-up code into the same gadget stream:
// a module is mapped at the same address each time (the mmap hint is
// deterministic), so the stream, which holds absolute guest addresses, is the
// same too. The stream and its units are kept by (module, offset, address)
// after a block is compiled, and the next process gets a copy instead of
// decoding -- once every instruction word the block was made from reads the
// same at the same place (so a changed file or an unmapped page is a miss,
// never a wrong block). Templates are never freed: ISH_JIT_STREAM_MB caps
// what they may take, after which nothing more is kept.

static inline unsigned stream_bucket(int mod, uint64_t off, addr_t addr) {
    uint64_t h = ((uint64_t) (unsigned) mod * 0x9E3779B97F4A7C15ull) ^ (off * 0xff51afd7ed558ccdull) ^ addr;
    return (unsigned) (h >> 32) & (STREAM_BUCKETS - 1);
}

// The module and offset of ip, for a file-backed mapping (anonymous code is
// its own module at base 0: made and remade too often to keep).
static bool stream_locate(addr_t ip, int *mod, uint64_t *off, uint64_t *base) {
    // There are no instructions at an odd address, only the fault. Compared
    // word by word (stream_verify()) such a page has no end.
    if (ip & 3)
        return false;
    *mod = jit_locate(ip, off, base);
    return *mod >= 0 && *base != 0;
}

// Only when nothing about the block's making depends on this process:
// recording and the code map do. (The edge profile, which has a hot block
// compiled again the other way past a branch, is checked by jit_stream_get:
// a template the profile would have made differently is left alone.)
static bool stream_usable(void) {
    return stream_on && pic_on && !rec_file && !cm_on && !aot_nimages;
}

// No lock: entries are immutable and never freed, and jit_stream_put()
// publishes one (its fields written) with a release store at the head.
static struct stream_entry *stream_find(int mod, uint64_t off, addr_t ip) {
    struct stream_entry **table = __atomic_load_n(&stream_table, __ATOMIC_ACQUIRE);
    if (!table)
        return NULL;
    struct stream_entry *e = __atomic_load_n(&table[stream_bucket(mod, off, ip)], __ATOMIC_ACQUIRE);
    for (; e; e = e->next)
        if (e->mod == mod && e->off == off && e->addr == ip)
            return e;
    return NULL;
}

// The same instructions at the same places? (a run is within a block's two
// pages: at most one page boundary.)
static bool stream_verify(const struct stream_entry *e, struct tlb *tlb) {
    const uint32_t *gw = e->gwords;
    for (unsigned i = 0; i < e->nruns; i++) {
        addr_t pc = e->runs[i].pc;
        unsigned left = e->runs[i].n;
        while (left) {
            unsigned n = (PAGE_SIZE - PGOFFSET(pc)) / 4;
            if (n > left)
                n = left;
            const void *p = __tlb_read_ptr(tlb, pc);
            if (!p || !host_same32(p, gw, n)) {
                atomic_fetch_add_explicit(&st_stream_stale, 1, memory_order_relaxed);
                return false;
            }
            pc += n * 4;
            gw += n;
            left -= n;
        }
    }
    return true;
}

static void stream_copy_units(struct jit_units *U, const struct stream_entry *e) {
    memcpy(U->u, e->units, e->nunits * sizeof(U->u[0]));
}

static void stream_copy_code(struct fiber_block *b, const struct stream_entry *e) {
    memcpy(b->code, e->code, e->nwords * sizeof(b->code[0]));
}

struct fiber_block *jit_stream_get(addr_t ip, struct tlb *tlb, struct jit_units *U) {
    if (!stream_usable())
        return NULL;
    struct tlb *saved = cm_tlb;
    cm_tlb = tlb;
    int mod;
    uint64_t off, base;
    bool located = stream_locate(ip, &mod, &off, &base);
    cm_tlb = saved;
    if (!located)
        return NULL;
    struct stream_entry *e = stream_find(mod, off, ip);
    if (!e)
        return NULL;
    // what jit_block_regen_wanted() would ask for once hot: decode it instead
    for (unsigned i = 0; edge_tab && i < e->ncand; i++) {
        addr_t pc = e->cand_pc[i], t = e->cand_target[i];
        if (t > pc + 4 && PAGE(t) == PAGE(ip) && jit_edge_taken_biased(pc))
            return NULL;
    }
    if (!stream_verify(e, tlb))
        return NULL;
    struct fiber_block *b = fiber_block_alloc(tlb->mmu->asbestos, sizeof(*b) + e->nwords * sizeof(b->code[0]));
    if (!b)
        return NULL;
    stream_copy_code(b, e);
    // what gen_start(), gen_end() and the compile set
    b->addr = e->addr;
    b->end_addr = e->end_addr;
    b->used = e->nwords;
    for (int i = 0; i < FIBER_LINKS; i++) {
        if (e->jump_off[i] != ~0u) {
            b->jump_ip[i] = &b->code[e->jump_off[i]];
            b->old_jump_ip[i] = *b->jump_ip[i];
        } else {
            b->jump_ip[i] = NULL;
        }
        list_init(&b->jumps_from[i]);
        list_init(&b->jumps_from_links[i]);
    }
    if (e->patch)
        b->code[e->patch] = (uintptr_t) b;
    list_init(&b->chain);
    list_init(&b->page[0]);
    list_init(&b->page[1]);
    list_init(&b->jetsam);
    b->is_jetsam = false;
    jit_block_init(b);
    b->gen_how = e->gen_how;
    b->prof_pc = e->prof_pc;
    b->prof_target = e->prof_target;
    U->n = e->nunits;
    U->ncand = e->ncand;
    memcpy(U->cand_pc, e->cand_pc, sizeof(U->cand_pc));
    memcpy(U->cand_target, e->cand_target, sizeof(U->cand_target));
    stream_copy_units(U, e);
    struct stream_hit *h = stream_hit_of(U);
    h->last = e;
    h->last_blk = b;
    h->reg = __atomic_load_n(&e->reg, __ATOMIC_ACQUIRE);
    h->ctx = NULL;
    if (h->reg) {
        struct asbestos *a = tlb->mmu->asbestos;
        h->ctx = a ? ctx_get(a, mod, base, NULL) : NULL;
    }
    atomic_fetch_add_explicit(&st_stream_hits, 1, memory_order_relaxed);
    return b;
}

void jit_stream_put(const struct fiber_block *b, const struct jit_units *U, unsigned nwords, unsigned patch) {
    struct stream_hit *h = U ? stream_hit_of((struct jit_units *) U) : NULL;
    if (h)
        *h = (struct stream_hit) {};
    if (!h || !stream_usable() || !U->n || U->n > JIT_MAX_UNITS || nwords == 0 || nwords > b->used)
        return;
    int mod;
    uint64_t off, base;
    if (!stream_locate(b->addr, &mod, &off, &base))   // cm_tlb: jit_step_end() set it
        return;
    // the instruction words, in runs
    unsigned ngw = 0, nruns = 0;
    addr_t end = 0;
    for (unsigned i = 0; i < U->n; i++) {
        if (!U->u[i].n)
            continue;
        if (U->u[i].pc != end)
            nruns++;
        end = U->u[i].pc + 4 * U->u[i].n;
        ngw += U->u[i].n;
    }
    if (!ngw)
        return;
    size_t words = nwords * sizeof(b->code[0]);
    size_t bytes = sizeof(struct stream_entry) + words + U->n * sizeof(U->u[0]) +
                   nruns * sizeof(struct stream_run) + ngw * 4;
    pthread_mutex_lock(&stream_lock);
    if (!stream_table)
        __atomic_store_n(&stream_table, calloc(STREAM_BUCKETS, sizeof(*stream_table)), __ATOMIC_RELEASE);
    struct stream_entry *e = stream_table ? stream_table[stream_bucket(mod, off, b->addr)] : NULL;
    for (; e; e = e->next)
        if (e->mod == mod && e->off == off && e->addr == b->addr)
            break;
    bool room = stream_table && !e && stream_bytes + bytes <= stream_cap;
    if (room)
        stream_bytes += bytes;
    pthread_mutex_unlock(&stream_lock);
    // (An entry is there already: this block was decoded although it exists,
    // so the two may differ -- the edge profile had it go on the other way --
    // and its translation is not the entry's. Only a hit ties one.)
    if (!room)
        return;
    e = malloc(bytes);
    if (!e)
        return;
    e->mod = mod;
    e->off = off;
    e->addr = b->addr;
    e->end_addr = b->end_addr;
    e->prof_pc = b->prof_pc;
    e->prof_target = b->prof_target;
    e->gen_how = b->gen_how;
    e->nwords = nwords;
    e->patch = patch;
    for (int i = 0; i < FIBER_LINKS; i++)
        e->jump_off[i] = b->jump_ip[i] ? (unsigned) (b->jump_ip[i] - b->code) : ~0u;
    e->nunits = U->n;
    e->ncand = U->ncand;
    memcpy(e->cand_pc, U->cand_pc, sizeof(e->cand_pc));
    memcpy(e->cand_target, U->cand_target, sizeof(e->cand_target));
    memcpy(e->code, b->code, words);
    e->units = (struct jit_unit *) ((uint8_t *) e->code + words);
    memcpy(e->units, U->u, U->n * sizeof(U->u[0]));
    e->runs = (struct stream_run *) (e->units + U->n);
    e->gwords = (uint32_t *) (e->runs + nruns);
    e->nruns = 0;
    e->reg = NULL;
    end = 0;
    unsigned g = 0;
    for (unsigned i = 0; i < U->n; i++) {
        const struct jit_unit *u = &U->u[i];
        if (!u->n)
            continue;
        if (u->pc != end) {
            e->runs[e->nruns].pc = u->pc;
            e->runs[e->nruns].n = 0;
            e->nruns++;
        }
        for (unsigned k = 0; k < u->n; k++)
            e->gwords[g++] = u->w[k];
        e->runs[e->nruns - 1].n += u->n;
        end = u->pc + 4 * u->n;
    }
    pthread_mutex_lock(&stream_lock);
    unsigned bkt = stream_bucket(mod, off, b->addr);
    e->next = stream_table[bkt];
    __atomic_store_n(&stream_table[bkt], e, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&stream_lock);
    h->last = e;
    h->last_blk = (struct fiber_block *) b;
    atomic_fetch_add_explicit(&st_stream_kept, 1, memory_order_relaxed);
}

static void jit_block_now(struct fiber_block *b, struct jit_units *U) {
    uint64_t t0 = jit_ticks();
    if (cm_on)
        cm_block(b);
    jit_translate(b, U, &scratch->em, scratch->key);
    atomic_fetch_add_explicit(&st_ticks, jit_ticks() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_blocks, 1, memory_order_relaxed);
}

// A native segment covering units [first, end) of block b is installed at
// code (words instructions, stubs included). This is where a recording mode
// hooks in to capture translations.
#if ISH_JIT_OPT
static void jit_segment_installed(struct fiber_block *b, const struct jit_units *U, unsigned first,
                                  unsigned end, const uint8_t *code, unsigned words, const uint8_t *roles) {
#else
static void jit_segment_installed(struct fiber_block *b, const struct jit_units *U, unsigned first,
                                  unsigned end, const uint8_t *code, unsigned words) {
#endif
    (void) b;
    atomic_fetch_add_explicit(&st_segments, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&st_units, end - first, memory_order_relaxed);
    if (cm_on)
#if ISH_JIT_OPT
        cm_segment(U, first, end, code, words, roles);
#else
        cm_segment(U, first, end, code, words);
#endif
}
