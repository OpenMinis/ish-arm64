#define DEFAULT_CHANNEL instr
#include "debug.h"
#include <signal.h>
#include <stdatomic.h>
#include <sched.h>
#ifdef _WIN32
#include <malloc.h>
#endif
#ifdef __ANDROID__
#include <sys/mman.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "asbestos/asbestos.h"
#include "kernel/diag.h"
#include "platform/host.h"
#include "asbestos/gen.h"
#include "asbestos/frame.h"
#include "kernel/sctimes.h"
#ifdef ISH_XJIT
#include "asbestos/guest-x86/xjit.h"
#endif
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
#endif
#include "emu/cpu.h"
#include "emu/interrupt.h"
#include "emu/tlb.h"
#include "kernel/memory.h"
#include "util/list.h"
#include "util/signpost.h"
#ifdef GUEST_ARM64
#include "kernel/native_offload.h"
#endif

// Thread-local recovery state for JIT crash handling.
// When a host SIGSEGV occurs inside JIT code (due to a stale TLB pointer
// from a concurrent CoW), the signal handler redirects PC to
// jit_crash_trampoline via ucontext, which returns INT_GPF to the
// dispatch loop. handle_interrupt resolves via mem_ptr (CoW/GROWSDOWN).
//
// This avoids the overhead of _setjmp on every block entry (~1.5% of
// total execution time). The signal handler writes crash info directly
// to cpu_state via the _cpu pointer (x1) from ucontext.
__thread volatile sig_atomic_t in_jit;
// [T-ish-jit-recovery-frame-check] The frame fiber_enter() runs on while
// in_jit is set. Gadgets keep it in x1 (_cpu), but the C helpers they call
// (tlb_handle_miss, mem_ptr, malloc below them) reuse x1 for arguments: a
// host fault there must not be "recovered" by writing through x1. The app's
// signal handler recovers only when x1 equals this.
__thread void *volatile jit_frame;
_Atomic uint64_t s_dispatch_iterations = 0;
_Atomic uint64_t st_block_cache_miss = 0, st_block_compile = 0, st_chain_attempts = 0;
_Atomic uint64_t st_int_poke = 0, st_int_poke_foreign = 0, st_int_cycle = 0, st_poke_calls = 0;
// Stage-trace profiling hooks were part of an in-progress instrumentation whose
// definitions lived in a scratch file; provide no-op stubs so the tree links.
// (Enable real staging by restoring that file.)
int stage_trace_on(void) { return 0; }
void dump_stage_trace(void) { }

__thread volatile addr_t jit_saved_pc;  // block start PC, read by signal handler
extern __thread volatile uint64_t jit_last_host_fault;  // kernel/calls.c, set by the signal handler

// PC dispatch trace: capture first N consecutive guest PCs hitting the
// dispatch loop. Used for V8-realistic micro-bench harness. Set
// ISH_PC_TRACE_FILE=/path to enable; trace is filtered to a hot range
// for size, written at exit.
#define PC_TRACE_MAX 4096
static uint64_t g_pc_trace[PC_TRACE_MAX];
static _Atomic int g_pc_trace_n;
static int g_pc_trace_enabled = -1;
static uint64_t g_pc_trace_lo, g_pc_trace_hi;

static inline void pc_trace_record(uint64_t pc) {
    if (g_pc_trace_enabled == -1) {
        const char *path = getenv("ISH_PC_TRACE_FILE");
        g_pc_trace_enabled = path ? 1 : 0;
        const char *r = getenv("ISH_PC_TRACE_RANGE");
        if (r) {
            unsigned long long lo, hi;
            if (sscanf(r, "%llx-%llx", &lo, &hi) == 2) {
                g_pc_trace_lo = lo; g_pc_trace_hi = hi;
            }
        }
        if (g_pc_trace_lo == 0) {
            g_pc_trace_lo = 0xee900000ULL;
            g_pc_trace_hi = 0xee940000ULL;
        }
    }
    if (g_pc_trace_enabled <= 0) return;
    if (pc < g_pc_trace_lo || pc >= g_pc_trace_hi) return;
    int n = atomic_fetch_add_explicit(&g_pc_trace_n, 1, memory_order_relaxed);
    if (n < PC_TRACE_MAX) g_pc_trace[n] = pc;
}

void dump_pc_trace(void) {
    if (g_pc_trace_enabled <= 0) return;
    const char *path = getenv("ISH_PC_TRACE_FILE");
    if (!path) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    int n = atomic_load_explicit(&g_pc_trace_n, memory_order_relaxed);
    if (n > PC_TRACE_MAX) n = PC_TRACE_MAX;
    for (int i = 0; i < n; i++) fprintf(f, "0x%llx\n", (unsigned long long)g_pc_trace[i]);
    fclose(f);
    fprintf(stderr, "[pc_trace] wrote %d PCs to %s\n", n, path);
}

// PC histogram for trace-JIT feasibility study.
// Sampled at every INT_TIMER tick (every 1024 blocks). 1MB buckets covering
// low 4GB. Set ISH_PC_HIST=1 to enable. Dump via dump_pc_hist() at exit.
// ISH_PC_HIST_FINE: 256-byte buckets over a 16MB window based at 0xef900000
// (covers libpython + musl for function-level attribution). Default off keeps the
// original coarse 64KB/4GB histogram.
#define PC_HIST_FINE_BASE  0xeee00000ULL
#define PC_HIST_FINE_SHIFT 8            // 256-byte buckets
#define PC_HIST_FINE_N     (32*1024*1024 / 256)   // 16MB / 256 = 65536 buckets
static _Atomic uint64_t pc_hist_fine[PC_HIST_FINE_N];
static int pc_hist_fine_on = -1;
static inline int pc_fine_on(void) {
    if (pc_hist_fine_on == -1) { extern char *getenv(const char*);
        const char *e = getenv("ISH_PC_HIST_FINE"); pc_hist_fine_on = (e && e[0]=='1') ? 1 : 0; }
    return pc_hist_fine_on;
}
#define PC_HIST_BUCKETS 65536  // 64KB each, low 4GB
#define PC_HIST_SHIFT   16
static _Atomic uint64_t pc_hist[PC_HIST_BUCKETS];
static int pc_hist_enabled = -1;
static inline int pc_hist_on(void) {
    if (pc_hist_enabled == -1) {
        const char *e = getenv("ISH_PC_HIST");
        pc_hist_enabled = (e && e[0] == '1') ? 1 : 0;
    }
    return pc_hist_enabled;
}
void dump_pc_hist(void) {
    if (!pc_hist_on()) return;
    uint64_t total = 0;
    for (int i = 0; i < PC_HIST_BUCKETS; i++) total += pc_hist[i];
    if (total == 0) return;
    /* Per-process file dump: aggregate profiles across fork'd subprocesses (e.g.
     * pip's wheel-build children). Set ISH_PC_HIST_DIR=/dir; each exiting guest
     * process writes raw "bucket count" pairs to <dir>/hist.<pid>.<nonce>. */
    const char *dir = getenv("ISH_PC_HIST_DIR");
    if (dir) {
        char path[512];
        extern int current_pid(void);
        snprintf(path, sizeof(path), "%s/hist.%d.%llu", dir, current_pid(),
                 (unsigned long long)total);
        FILE *pf = fopen(path, "w");
        if (pf) {
            if (pc_fine_on()) {   /* 256-byte buckets: emit absolute addr + count */
                for (int i = 0; i < PC_HIST_FINE_N; i++)
                    if (pc_hist_fine[i])
                        fprintf(pf, "%llx %llu\n",
                                (unsigned long long)(PC_HIST_FINE_BASE + ((uint64_t)i << PC_HIST_FINE_SHIFT)),
                                (unsigned long long)pc_hist_fine[i]);
            } else {
                for (int i = 0; i < PC_HIST_BUCKETS; i++)
                    if (pc_hist[i]) fprintf(pf, "%d %llu\n", i, (unsigned long long)pc_hist[i]);
            }
            fclose(pf);
        }
    }
    fprintf(stderr, "=== PC histogram (insn-weighted, dispatched blocks, total=%llu) ===\n",
            (unsigned long long)total);
    for (int i = 0; i < PC_HIST_BUCKETS; i++) {
        uint64_t c = pc_hist[i];
        if (c == 0) continue;
        double pct = 100.0 * (double)c / (double)total;
        if (pct < 0.1) continue;
        fprintf(stderr, "  0x%08x-0x%08x  %8llu  %6.2f%%\n",
                i << PC_HIST_SHIFT, ((i + 1) << PC_HIST_SHIFT) - 1,
                (unsigned long long)c, pct);
    }
    fflush(stderr);
}
// --- Block execution profile (ISH_BLOCK_PROF_FILE=/path) ---
// Records exact per-block dispatch counts + insn length (tools/jit_aot/hotblocks.py
// picks an AOT image's translations by them). For exact counts run with
// ISH_JIT=0 ISH_NO_CHAIN=1: chained transitions bypass the dispatch loop, and
// unchained, a return-cache hit goes through it too (ISH_NO_RETCACHE=1, which
// clears the 32 KB cache at every dispatch, is not needed and 10x slower).
// Open-addressing hash, fixed size; dump at pid-1 exit.
#define BLK_PROF_SZ (1 << 21)   // 2M entries * 16B = 32MB
static struct { _Atomic uint64_t addr; _Atomic uint64_t cnt_len; } *blk_prof; // cnt_len = count<<8 | insns
static int blk_prof_enabled = -1;
static inline int blk_prof_on(void) {
    if (blk_prof_enabled == -1) {
        const char *e = getenv("ISH_BLOCK_PROF_FILE");
        if (e && !blk_prof) blk_prof = calloc(BLK_PROF_SZ, 16);
        blk_prof_enabled = (e && blk_prof) ? 1 : 0;
    }
    return blk_prof_enabled;
}
static inline void blk_prof_record(uint64_t addr, uint64_t insns) {
    if (insns > 255) insns = 255;
    uint64_t h = (addr * 0x9E3779B97F4A7C15ULL) >> 43;  // top 21 bits
    for (int probe = 0; probe < 64; probe++) {
        uint64_t i = (h + probe) & (BLK_PROF_SZ - 1);
        uint64_t cur = atomic_load_explicit(&blk_prof[i].addr, memory_order_relaxed);
        if (cur == addr) {
            atomic_fetch_add_explicit(&blk_prof[i].cnt_len, 256, memory_order_relaxed);
            return;
        }
        if (cur == 0) {
            uint64_t expect = 0;
            if (atomic_compare_exchange_strong(&blk_prof[i].addr, &expect, addr)) {
                atomic_fetch_add_explicit(&blk_prof[i].cnt_len, 256 + insns, memory_order_relaxed);
                return;
            }
            if (expect == addr) {
                atomic_fetch_add_explicit(&blk_prof[i].cnt_len, 256, memory_order_relaxed);
                return;
            }
        }
    }
}
// With the JIT the key is the block's module and file offset (BLK_PROF_MOD |
// module << 40 | offset), the same in every process: dumped as
// "<module path> <offset> <insns> <count>".
#define BLK_PROF_MOD (1ull << 63)
static inline uint64_t blk_prof_key(struct tlb *tlb, uint64_t addr) {
#ifdef ISH_JIT
    uint64_t off;
    int mod = jit_prof_locate(tlb, addr, &off);
    if (mod >= 0 && mod < (1 << 22) && off < (1ull << 40))
        return BLK_PROF_MOD | (uint64_t) mod << 40 | off;
#endif
    (void) tlb;
    return addr;
}
void dump_block_prof(void) {
    const char *path = getenv("ISH_BLOCK_PROF_FILE");
    if (!path || !blk_prof) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    uint64_t n = 0;
    for (uint64_t i = 0; i < BLK_PROF_SZ; i++) {
        uint64_t a = blk_prof[i].addr;
        if (!a) continue;
        uint64_t cl = blk_prof[i].cnt_len;
#ifdef ISH_JIT
        if (a & BLK_PROF_MOD) {
            char mod[1024];
            jit_module_path((int) (a >> 40 & ((1 << 22) - 1)), mod, sizeof(mod));
            fprintf(f, "%s %llx %llu %llu\n", mod, (unsigned long long)(a & ((1ull << 40) - 1)),
                    (unsigned long long)(cl & 0xff), (unsigned long long)(cl >> 8));
            n++;
            continue;
        }
#endif
        fprintf(f, "%llx %llu %llu\n", (unsigned long long)a,
                (unsigned long long)(cl & 0xff), (unsigned long long)(cl >> 8));
        n++;
    }
    fclose(f);
    fprintf(stderr, "[block_prof] wrote %llu blocks to %s\n", (unsigned long long)n, path);
}

// Marker set to 1 on iSH execution threads so the signal handler can distinguish
// iSH threads from app threads (Swift async, networking, UI).
__thread int ish_thread_marker;

// Architecture-specific instruction pointer access
#if defined(GUEST_ARM64)
#define CPU_IP(cpu) ((cpu)->pc)
#define CPU_HAS_SINGLE_STEP 0
#elif defined(GUEST_X86_64)
#define CPU_IP(cpu) ((cpu)->rip)
#define CPU_HAS_SINGLE_STEP ((cpu)->tf)
#else
#define CPU_IP(cpu) ((cpu)->eip)
#define CPU_HAS_SINGLE_STEP ((cpu)->tf)
#endif

extern int current_pid(void);

// Stubs for debug hooks referenced from assembly/gen.c/tlb.c
volatile bool g_trace_highbits = false;
volatile addr_t g_watch_page_val = 0;
// Second watched page, contiguous with a shadow copy of the first so the asm
// fast path can ldp both. main.c keeps g_watch_pages[0] == g_watch_page_val.
volatile addr_t g_watch_pages[2] = {0, 0};

#ifdef ISH_GADGET_PROFILE
// Gadget call profile: ring buffer of next-gadget pointers, written by `gret`.
// 64K entries; reader (atexit handler) processes after run.
__attribute__((aligned(64))) uint64_t g_profile_buf[65536] = {0};
__attribute__((aligned(64))) uint64_t g_profile_idx = 0;
#endif

void jit_trace_regs(struct cpu_state *cpu) { (void)cpu; }

// Write-watchpoint recording (diagnostic). Arm with ISH_WATCH_PAGE=<hex page>;
// every guest store to that page (asm fast path via jit_watch_write_hit, C
// helpers via c_watch_write_hit) is recorded in a ring, dumped on fatal GPF
// (ISH_GPF_BT) and at exit. block_pc is the start PC of the translated block
// doing the store — symbolizable against the guest binary.
#define WATCH_RING 8192
// stored_lo/hi = a candidate stored value captured from cpu regs at the hit
// (for the numCalleeLocals block we snapshot x9, the value being str'd).
static struct watch_hit { uint64_t addr, block_pc, cpu_pc, stored; uint32_t field_val; int c_path; } watch_ring[WATCH_RING];
static _Atomic uint32_t watch_ring_n;
// Optional sub-page record filter (ISH_WATCH_LO/ISH_WATCH_HI, hex): keeps the
// ring from being flooded by unrelated writes to the same hot heap page.
// ISH_WATCH_FIELD: a u32 guest address snapshotted at every hit (pre-store),
// so the timeline shows exactly when the field changed and which recorded
// write (or unrecorded host-side write) it correlates with.
volatile uint64_t g_watch_lo, g_watch_hi, g_watch_lo2, g_watch_hi2, g_watch_field;
uint32_t mem_watch_peek32(uint64_t addr);  // kernel/memory.c
static inline void watch_record2(uint64_t addr, uint64_t block_pc, uint64_t cpu_pc, uint64_t stored, int c_path) {
    if (c_path < 2 && g_watch_hi &&
            (addr < g_watch_lo || addr >= g_watch_hi) &&
            !(g_watch_hi2 && addr >= g_watch_lo2 && addr < g_watch_hi2))
        return;
    uint32_t fv = g_watch_field ? mem_watch_peek32(g_watch_field) : 0;
    uint32_t i = atomic_fetch_add_explicit(&watch_ring_n, 1, memory_order_relaxed);
    watch_ring[i % WATCH_RING] = (struct watch_hit){addr, block_pc, cpu_pc, stored, fv, c_path};
}
static inline void watch_record(uint64_t addr, uint64_t block_pc, uint64_t cpu_pc, int c_path) {
    watch_record2(addr, block_pc, cpu_pc, 0, c_path);
}
void c_watch_write_hit(addr_t addr, const char *caller) {
    (void)caller;
    watch_record(addr, jit_saved_pc, 0, 1);
}
// Register snapshot at the moment the watched FIELD itself is stored: the
// store gadget reads its value from cpu->regs, so regs[] shows both the value
// about to be written and the source pointers the guest derived it from.
uint64_t g_watch_field_regs[32];
volatile int g_watch_field_hit_count;
// Snapshot the LAST store to the watched field (not just the first): the store
// that leaves the value wrong is what we want, and it's usually the last one.
uint64_t g_watch_field_last_regs[32];
void jit_watch_write_hit(struct cpu_state *cpu, addr_t store_addr, uintptr_t *code_ptr) {
    (void)code_ptr;
    if (cpu && g_watch_field && store_addr == g_watch_field) {
        if (g_watch_field_hit_count++ == 0)
            for (int i = 0; i < 31; i++) g_watch_field_regs[i] = cpu->regs[i];
        for (int i = 0; i < 31; i++) g_watch_field_last_regs[i] = cpu->regs[i];
        g_watch_field_regs[31] = g_watch_field_last_regs[31] = cpu->pc;
    }
    // For the numCalleeLocals block (0x41eee2c), x9 is the value being stored
    // to [x0+0x10]. Capture it so the ring shows what actually got written.
    uint64_t stored = cpu ? cpu->regs[9] : 0;
    watch_record2(store_addr, jit_saved_pc, cpu ? cpu->pc : 0, stored, 0);
}
// Host-side write acquisition on the watched page (mem_ptr MEM_WRITE: syscall
// user_write, madvise zeroing, CoW copies...) — bypasses the guest store
// gadgets, so record it separately; not subject to the LO/HI window.
void watch_record_memptr(uint64_t addr) {
    watch_record(addr, jit_saved_pc, 0, 2);
}
void dump_watch_hits(uint64_t filter_lo, uint64_t filter_hi) {
    uint32_t total = atomic_load_explicit(&watch_ring_n, memory_order_relaxed);
    uint32_t kept = total < WATCH_RING ? total : WATCH_RING;
    fprintf(stderr, "[watch] %u total hits, showing last %u in [0x%llx,0x%llx)\n",
            total, kept, (unsigned long long)filter_lo, (unsigned long long)filter_hi);
    for (uint32_t k = 0; k < kept; k++) {
        uint32_t i = (total - kept + k) % WATCH_RING;
        struct watch_hit *h = &watch_ring[i];
        if (filter_hi && (h->addr < filter_lo || h->addr >= filter_hi))
            continue;
        fprintf(stderr, "[watch] #%u addr=0x%llx block_pc=0x%llx cpu_pc=0x%llx field=0x%x %s\n",
                total - kept + k, (unsigned long long)h->addr,
                (unsigned long long)h->block_pc, (unsigned long long)h->cpu_pc,
                h->field_val,
                h->c_path == 2 ? "(mem_ptr)" : h->c_path ? "(C)" : "(jit)");
    }
}
// Scan the whole ring for any store overlapping [addr, addr+8) — used at GPF to
// answer "was the crashing object's numCalleeLocals qword ever written?"
void dump_watch_hits_for(uint64_t addr) {
    uint32_t total = atomic_load_explicit(&watch_ring_n, memory_order_relaxed);
    uint32_t kept = total < WATCH_RING ? total : WATCH_RING;
    fprintf(stderr, "[watch-for] scanning %u hits for stores to [0x%llx,0x%llx)\n",
            kept, (unsigned long long)addr, (unsigned long long)(addr + 8));
    int found = 0;
    for (uint32_t k = 0; k < kept; k++) {
        uint32_t i = (total - kept + k) % WATCH_RING;
        struct watch_hit *h = &watch_ring[i];
        if (h->addr >= addr - 0x8 && h->addr < addr + 0x10) {
            fprintf(stderr, "[watch-for] #%u addr=0x%llx block_pc=0x%llx x9=0x%llx %s\n",
                    total - kept + k, (unsigned long long)h->addr,
                    (unsigned long long)h->block_pc, (unsigned long long)h->stored,
                    h->c_path == 2 ? "(mem_ptr)" : h->c_path ? "(C)" : "(jit)");
            found++;
        }
    }
    fprintf(stderr, "[watch-for] %d stores overlapping the qword\n", found);
}
void jit_highbit_alert(struct cpu_state *cpu) { (void)cpu; }

static void fiber_block_disconnect(struct asbestos *asbestos, struct fiber_block *block);
static void fiber_block_free(struct asbestos *asbestos, struct fiber_block *block);
static void fiber_free_jetsam(struct asbestos *asbestos);
static void fiber_resize_hash(struct asbestos *asbestos, size_t new_size);

#if defined(ISH_JIT) && ISH_JIT_FLUSH
#include <pthread.h>
#include <unistd.h>
// ---- flushing the JIT code region (jit_flush_pending())
//
// Threads count themselves in while they run guest code (cpu_run_to_interrupt).
// Once the region is full, new ones wait at the door and the last one out
// frees the blocks of every address space -- nothing can be running them --
// and resets the region; everything is compiled again from there.
static struct list all_asbestos = LIST_INITIALIZER(all_asbestos);
static pthread_mutex_t all_asbestos_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t flush_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int world_users;
static _Atomic uint64_t st_flushes;

static void world_enter(void) {
    for (;;) {
        while (jit_flush_pending())
            usleep(50);
        atomic_fetch_add(&world_users, 1);
        if (!jit_flush_pending())
            return;
        atomic_fetch_sub(&world_users, 1);
    }
}

static void fiber_block_free(struct asbestos *asbestos, struct fiber_block *block);
static void fiber_free_jetsam(struct asbestos *asbestos);

static void asbestos_drop_all_blocks(struct asbestos *asbestos) {
    lock(&asbestos->lock);
    for (size_t i = 0; i < asbestos->hash_size; i++) {
        struct fiber_block *block, *tmp;
        if (list_null(&asbestos->hash[i]))
            continue;
        list_for_each_entry_safe(&asbestos->hash[i], block, tmp, chain)
            fiber_block_free(asbestos, block);
    }
    fiber_free_jetsam(asbestos);
    asbestos->invalidate_gen++;   // the threads' block and return caches
    unlock(&asbestos->lock);
    jit_asbestos_free(asbestos);
}

// A thread in a native loop comes back to the run loop (and so out of the
// world) only when poked: with the fastmem polls it does not count cycles.
// Julia's threads spinning on a runtime mutex while the region filled never
// left, the flusher waited for them for good, and the thread that held the
// mutex waited at the door: everything hung. So the flusher pokes them.
static void world_poke(void) {
#ifdef GUEST_64BIT
    pthread_mutex_lock(&all_asbestos_lock);
    struct asbestos *a;
    list_for_each_entry(&all_asbestos, a, all_link) {
        struct mmu *mmu = a->mmu;
        mmu_tlbs_lock(mmu);
        struct tlb *tlb;
        list_for_each_entry(&mmu->tlbs, tlb, tlbs_link) {
            if (__atomic_load_n(&tlb->attached, __ATOMIC_ACQUIRE) == NULL)
                continue;   // not running guest code
            struct fiber_frame *frame = __atomic_load_n(&tlb->frame, __ATOMIC_ACQUIRE);   // once: tlb_refresh() frees it
            if (frame != NULL && frame->cpu.poked_ptr != NULL)
                cpu_poke(&frame->cpu);
        }
        mmu_tlbs_unlock(mmu);
    }
    pthread_mutex_unlock(&all_asbestos_lock);
#endif
}

static void world_leave(void) {
    atomic_fetch_sub(&world_users, 1);
    if (!jit_flush_pending())
        return;
    pthread_mutex_lock(&flush_lock);
    if (jit_flush_pending()) {
        for (unsigned spins = 0; atomic_load(&world_users) > 0; spins++) {
            if (spins % 20 == 0)   // about every millisecond
                world_poke();
            usleep(50);
        }
        pthread_mutex_lock(&all_asbestos_lock);
        struct asbestos *a;
        list_for_each_entry(&all_asbestos, a, all_link)
            asbestos_drop_all_blocks(a);
        pthread_mutex_unlock(&all_asbestos_lock);
        jit_region_reset();
        atomic_fetch_add(&st_flushes, 1);
    }
    pthread_mutex_unlock(&flush_lock);
}
#endif

// [T-ish-jit-flush-deadlock] Run guest code "in the world" from outside the
// address space's lock. task_run_current() enters before it read-locks
// mem->lock and leaves after it unlocks it. Waiting at the door (a flush
// pending) or for flush_lock while holding the read lock deadlocked: the
// flusher waits for every thread in the world to leave, one of those waits
// in mem_ptr() for the write lock, and the read lock is held by the threads
// waiting for the flush. T3 Code's server filled the code region during
// startup and hung there 3 times in 4.
static __thread bool world_in;

void cpu_world_enter(void) {
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    world_enter();
#endif
    world_in = true;
}

void cpu_world_leave(void) {
    world_in = false;
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    world_leave();
#endif
}

struct asbestos *asbestos_new(struct mmu *mmu) {
    struct asbestos *asbestos = calloc(1, sizeof(struct asbestos));
    asbestos->mmu = mmu;
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    pthread_mutex_lock(&all_asbestos_lock);
    list_add(&all_asbestos, &asbestos->all_link);
    pthread_mutex_unlock(&all_asbestos_lock);
#endif
    fiber_resize_hash(asbestos, FIBER_INITIAL_HASH_SIZE);
    asbestos->page_hash = calloc(FIBER_PAGE_HASH_SIZE, sizeof(*asbestos->page_hash));
    list_init(&asbestos->jetsam);
    pthread_mutex_init(&asbestos->block_lock, NULL);
    lock_init(&asbestos->lock);
    atomic_init(&asbestos->hash_spin, 0);
    wrlock_init(&asbestos->jetsam_lock);
    atomic_init(&asbestos->jit_active_threads, 0);
    atomic_init(&asbestos->jetsam_gen, 0);
    return asbestos;
}

#if ISH_HOST_VM
static void vm_mmu_gone(struct mmu *mmu);   // guest-x86_64/vm.c
#endif

// A block turned jetsam: native code still linked to it enters it through the
// slow path from now on, which looks at is_jetsam.
static inline void block_native_retire(struct fiber_block *block) {
#ifdef ISH_JIT
    __atomic_store_n(&block->native_entry, 0, __ATOMIC_RELEASE);
#else
    (void) block;
#endif
}

// === Block memory ===

#define BLOCK_CHUNK (256u << 10)
// Size classes: 64-byte steps to 4 KB (blocks), then 1 KB steps to 36 KB
// (a block's pending units: up to JIT_MAX_UNITS of 32 bytes).
#define BLOCK_CLASS_SHIFT 6
#define BLOCK_FINE_CLASSES 64
#define BLOCK_FINE_MAX (BLOCK_FINE_CLASSES << BLOCK_CLASS_SHIFT)   // 4 KB
#define BLOCK_COARSE_SHIFT 10
#define BLOCK_COARSE_CLASSES 32
#define BLOCK_CLASS_MAX (BLOCK_FINE_MAX + (BLOCK_COARSE_CLASSES << BLOCK_COARSE_SHIFT))   // 36 KB
#define BLOCK_CLASSES (BLOCK_FINE_CLASSES + BLOCK_COARSE_CLASSES)
static inline size_t arena_class_size(unsigned cls) {
    return cls <= BLOCK_FINE_CLASSES ? (size_t) cls << BLOCK_CLASS_SHIFT
        : BLOCK_FINE_MAX + ((size_t) (cls - BLOCK_FINE_CLASSES) << BLOCK_COARSE_SHIFT);
}
// Chunks a gone address space left, for the next one: the host's malloc
// returns allocations this big to the kernel, so a new process would fault
// every page of every chunk in again.
#define CHUNK_POOL_MAX 128   // 32 MB
_Static_assert(BLOCK_CLASSES == sizeof(((struct asbestos *) 0)->block_free) / sizeof(void *), "block_free[] size");
static struct block_chunk *chunk_pool;
static unsigned chunk_pool_n;
static pthread_mutex_t chunk_pool_lock = PTHREAD_MUTEX_INITIALIZER;
// Chunks are BLOCK_CHUNK-aligned, so a block finds its chunk, and with it
// its asbestos, from its own address: no pointer in the block.
struct block_chunk {
    struct asbestos *owner;
    struct block_chunk *next;
    char memory[];
};
// Windows has no posix_memalign, and its aligned memory a free() of its own.
static struct block_chunk *chunk_new(void) {
#if defined(_WIN32) || defined(PLATFORM_NT)
    return _aligned_malloc(BLOCK_CHUNK, BLOCK_CHUNK);
#elif defined(__ANDROID__)
    // What malloc returns has a tag in its top byte there, and the marks on
    // links between blocks are bits 63 and 62 (fiber_ret_chain).
    char *memory = mmap(NULL, 2 * BLOCK_CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return NULL;
    size_t before = -(uintptr_t) memory & (BLOCK_CHUNK - 1);
    if (before != 0)
        munmap(memory, before);
    munmap(memory + before + BLOCK_CHUNK, BLOCK_CHUNK - before);
    return (struct block_chunk *) (memory + before);
#else
    void *memory;
    return posix_memalign(&memory, BLOCK_CHUNK, BLOCK_CHUNK) == 0 ? memory : NULL;
#endif
}
static void chunk_delete(struct block_chunk *chunk) {
#if defined(_WIN32) || defined(PLATFORM_NT)
    _aligned_free(chunk);
#elif defined(__ANDROID__)
    munmap(chunk, BLOCK_CHUNK);
#else
    free(chunk);
#endif
}
static inline struct block_chunk *block_chunk_of(struct fiber_block *block) {
    return (struct block_chunk *) ((uintptr_t) block & ~(uintptr_t) (BLOCK_CHUNK - 1));
}
__thread struct asbestos *fiber_block_arena;

// Memory of size class cls (1..BLOCK_CLASSES) from asbestos's chunks, or NULL.
static void *arena_take(struct asbestos *asbestos, unsigned cls) {
    size_t rounded = arena_class_size(cls);
    pthread_mutex_lock(&asbestos->block_lock);
    void *p = asbestos->block_free[cls - 1];
    if (p != NULL) {
        asbestos->block_free[cls - 1] = *(void **) p;
    } else {
        if ((size_t) (asbestos->block_end - asbestos->block_cur) < rounded) {
            struct block_chunk *chunk = NULL;
            pthread_mutex_lock(&chunk_pool_lock);
            if (chunk_pool != NULL) {
                chunk = chunk_pool;
                chunk_pool = chunk->next;
                chunk_pool_n--;
            }
            pthread_mutex_unlock(&chunk_pool_lock);
            if (chunk == NULL) {
                chunk = chunk_new();
                if (chunk == NULL) {
                    pthread_mutex_unlock(&asbestos->block_lock);
                    return NULL;
                }
            }
            chunk->owner = asbestos;
            chunk->next = asbestos->block_chunks;
            asbestos->block_chunks = chunk;
            asbestos->block_cur = chunk->memory;
            asbestos->block_end = (char *) chunk + BLOCK_CHUNK;
        }
        p = asbestos->block_cur;
        asbestos->block_cur += rounded;
    }
    pthread_mutex_unlock(&asbestos->block_lock);
    return p;
}

static void arena_give(void *p, unsigned cls) {
    struct asbestos *asbestos = block_chunk_of(p)->owner;
    pthread_mutex_lock(&asbestos->block_lock);
    *(void **) p = asbestos->block_free[cls - 1];
    asbestos->block_free[cls - 1] = p;
    pthread_mutex_unlock(&asbestos->block_lock);
}

static inline unsigned arena_class(size_t size) {
    if (size <= BLOCK_FINE_MAX)
        return (unsigned) ((size + (1 << BLOCK_CLASS_SHIFT) - 1) >> BLOCK_CLASS_SHIFT);   // 1..64
    return BLOCK_FINE_CLASSES + (unsigned) ((size - BLOCK_FINE_MAX + (1 << BLOCK_COARSE_SHIFT) - 1) >> BLOCK_COARSE_SHIFT);
}

// Blocks with no chunk: throwaway ones, and those past the classes.
#ifdef __ANDROID__   // without a tag, like chunk_new()'s
struct lone_block {
    size_t mapped;
    char block[] __attribute__((aligned(16)));
};
static void *lone_alloc(size_t size) {
    size += sizeof(struct lone_block);
    struct lone_block *b = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED)
        return NULL;
    b->mapped = size;
    return b->block;
}
static void lone_free(void *block) {
    struct lone_block *b = container_of(block, struct lone_block, block);
    munmap(b, b->mapped);
}
static void *lone_realloc(void *block, size_t old_size, size_t size) {
    void *bigger = lone_alloc(size);
    if (bigger != NULL) {
        memcpy(bigger, block, old_size);
        lone_free(block);
    }
    return bigger;
}
#else
static void *lone_alloc(size_t size) { return malloc(size); }
static void lone_free(void *block) { free(block); }
static void *lone_realloc(void *block, size_t UNUSED(old_size), size_t size) { return realloc(block, size); }
#endif

struct fiber_block *fiber_block_alloc(struct asbestos *asbestos, size_t size) {
    struct fiber_block *block;
    if (asbestos == NULL || size > BLOCK_CLASS_MAX) {
        block = lone_alloc(size);
        if (block == NULL)
            return NULL;
        block->home_class = 0;
        return block;
    }
    unsigned cls = arena_class(size);
    block = arena_take(asbestos, cls);
    if (block == NULL)
        return NULL;
    block->home_class = (uint16_t) cls;
    return block;
}

void fiber_block_release(struct fiber_block *block) {
    if (block->home_class == 0)
        lone_free(block);
    else
        arena_give(block, block->home_class);
}

struct asbestos *fiber_block_home(struct fiber_block *block) {
    return block->home_class == 0 ? NULL : block_chunk_of(block)->owner;
}

// Other per-block memory (a block's pending units): the same chunks, with
// the class in a header word, so it too goes with the address space.
struct arena_hdr {
    uint64_t cls;
    uint64_t pad;
};
void *asbestos_mem_alloc(struct asbestos *asbestos, size_t size) {
    struct arena_hdr *h;
    size += sizeof(*h);
    if (asbestos == NULL || size > BLOCK_CLASS_MAX) {
        h = malloc(size);
        if (h == NULL)
            return NULL;
        h->cls = 0;
        return h + 1;
    }
    unsigned cls = arena_class(size);
    h = arena_take(asbestos, cls);
    if (h == NULL)
        return NULL;
    h->cls = cls;
    return h + 1;
}

void asbestos_mem_free(void *p) {
    if (p == NULL)
        return;
    struct arena_hdr *h = (struct arena_hdr *) p - 1;
    if (h->cls == 0)
        free(h);
    else
        arena_give(h, (unsigned) h->cls);
}

// Its address space is going (asbestos_free): only malloc'd memory needs freeing.
void asbestos_mem_drop(void *p) {
    if (p == NULL)
        return;
    struct arena_hdr *h = (struct arena_hdr *) p - 1;
    if (h->cls == 0)
        free(h);
}

struct fiber_block *fiber_block_realloc(struct fiber_block *block, size_t old_size, size_t new_size) {
    if (block->home_class == 0) {
        struct fiber_block *bigger = lone_realloc(block, old_size, new_size);
        if (bigger != NULL)
            bigger->home_class = 0;
        return bigger;
    }
    // (old_size is the block's own; its header lies within it)
    if (new_size <= arena_class_size(block->home_class))
        return block;   // room in its class already
    struct fiber_block *bigger = fiber_block_alloc(block_chunk_of(block)->owner, new_size);
    if (bigger == NULL)
        return NULL;
    uint16_t cls = bigger->home_class;
    memcpy(bigger, block, old_size);
    bigger->home_class = cls;
    fiber_block_release(block);
    return bigger;
}

static void block_chunks_free(struct asbestos *asbestos) {
    struct block_chunk *chunk = asbestos->block_chunks;
    while (chunk != NULL) {
        struct block_chunk *next = chunk->next;
        pthread_mutex_lock(&chunk_pool_lock);
        if (chunk_pool_n < CHUNK_POOL_MAX) {
            chunk->owner = NULL;
            chunk->next = chunk_pool;
            chunk_pool = chunk;
            chunk_pool_n++;
            chunk = NULL;
        }
        pthread_mutex_unlock(&chunk_pool_lock);
        if (chunk != NULL)
            chunk_delete(chunk);
        chunk = next;
    }
    asbestos->block_chunks = NULL;
    asbestos->block_cur = asbestos->block_end = NULL;
    pthread_mutex_destroy(&asbestos->block_lock);
}

void asbestos_free(struct asbestos *asbestos) {
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    pthread_mutex_lock(&all_asbestos_lock);
    list_remove(&asbestos->all_link);
    pthread_mutex_unlock(&all_asbestos_lock);
#endif
#if ISH_HOST_VM
    vm_mmu_gone(asbestos->mmu);
#endif
    // Every block goes, and the lists with them: no taking each out of its
    // hash chain, page lists and the jump lists of its predecessors
    // (fiber_block_disconnect), which was most of the cost of freeing.
    for (size_t i = 0; i < asbestos->hash_size; i++) {
        struct fiber_block *block, *tmp;
        if (list_null(&asbestos->hash[i]))
            continue;
        list_for_each_entry_safe(&asbestos->hash[i], block, tmp, chain) {
#ifdef ISH_JIT
            jit_block_drop(block);   // its contexts go below (jit_asbestos_free)
#endif
#ifdef ISH_XJIT
            xjit_block_free(block);
#endif
            if (block->home_class == 0)
                free(block);   // the rest go with the chunks
        }
    }
    struct fiber_block *block, *tmp;
    list_for_each_entry_safe(&asbestos->jetsam, block, tmp, jetsam) {
#ifdef ISH_JIT
        jit_block_drop(block);
#endif
#ifdef ISH_XJIT
        xjit_block_free(block);
#endif
        if (block->home_class == 0)
            free(block);
    }
#ifdef ISH_JIT
    jit_asbestos_free(asbestos);
#endif
    block_chunks_free(asbestos);
    free(asbestos->page_hash);
    free(asbestos->hash);
    free(asbestos);
}

static inline struct list *blocks_list(struct asbestos *asbestos, page_t page, int i) {
    // TODO is this a good hash function?
    return &asbestos->page_hash[page % FIBER_PAGE_HASH_SIZE].blocks[i];
}

void asbestos_invalidate_range(struct asbestos *absestos, page_t start, page_t end) {
    // [T-ish-mm-double-destroy-crash] Under CLONE_VM exit_group races the
    // second cleanup path may run pt_unmap_always after asbestos has already
    // been freed and nulled (see mem_destroy). Treat as no-op — the freed
    // asbestos had already been invalidated by the winning cleanup.
    if (absestos == NULL) return;
    lock(&absestos->lock);
    bool did_invalidate = false;
    struct fiber_block *block, *tmp;
    if (end - start >= FIBER_PAGE_HASH_SIZE) {
        // Every page of a large range maps onto some bucket, and each bucket
        // holds the blocks of *all* pages congruent to it: walking page by
        // page would rescan each bucket (end - start) / FIBER_PAGE_HASH_SIZE
        // times. Sweep every bucket once and keep the blocks whose page is in
        // range instead.
        for (size_t b = 0; b < FIBER_PAGE_HASH_SIZE; b++) {
            for (int i = 0; i <= 1; i++) {
                struct list *blocks = &absestos->page_hash[b].blocks[i];
                if (list_null(blocks))
                    continue;
                list_for_each_entry_safe(blocks, block, tmp, page[i]) {
                    page_t owner = i == 0 ? PAGE(block->addr) : PAGE(block->end_addr);
                    if (owner < start || owner >= end)
                        continue;
                    fiber_block_disconnect(absestos, block);
                    block->is_jetsam = true;
                    block_native_retire(block);
                    list_add(&absestos->jetsam, &block->jetsam);
                    ish_diag_add(DIAG_JETSAM_ADDED, 1);   // [FEAT-261027-15]
                    did_invalidate = true;
                }
            }
        }
        start = end;  // nothing left for the per-page walk
    }
    for (page_t page = start; page < end; page++) {
        for (int i = 0; i <= 1; i++) {
            struct list *blocks = blocks_list(absestos, page, i);
            if (list_null(blocks))
                continue;
            list_for_each_entry_safe(blocks, block, tmp, page[i]) {
                // blocks_list() is a hash bucket shared by every page with the
                // same page % FIBER_PAGE_HASH_SIZE. Only drop the blocks that
                // live on this page: invalidating a heap page must not throw
                // away unrelated code that happens to share its bucket.
                page_t owner = i == 0 ? PAGE(block->addr) : PAGE(block->end_addr);
                if (owner != page)
                    continue;
                fiber_block_disconnect(absestos, block);
                block->is_jetsam = true;
                block_native_retire(block);
                list_add(&absestos->jetsam, &block->jetsam);
                ish_diag_add(DIAG_JETSAM_ADDED, 1);   // [FEAT-261027-15]
                did_invalidate = true;
            }
        }
    }
    if (did_invalidate)
        absestos->invalidate_gen++;
    unlock(&absestos->lock);
}

void asbestos_invalidate_page(struct asbestos *asbestos, page_t page) {
    // [T-ish-mm-double-destroy-crash] See asbestos_invalidate_range —
    // a racing exit_group cleanup can reach this after asbestos was freed.
    if (asbestos == NULL) return;
    // Fast path: skip lock if no blocks exist on this page.
    // page_hash is only modified under asbestos->lock, and list_null is a
    // single pointer read, so a racy false-negative just means we take
    // the slow path unnecessarily (safe). A false-positive is impossible
    // because blocks are always added before being linked into page_hash.
    for (int i = 0; i <= 1; i++) {
        struct list *blocks = blocks_list(asbestos, page, i);
        if (!list_null(blocks))
            goto slow_path;
    }
    return;
slow_path:
    asbestos_invalidate_range(asbestos, page, page + 1);
}
void asbestos_invalidate_all(struct asbestos *asbestos) {
    // [T-ish-mm-double-destroy-crash] Safe no-op after cleanup race.
    if (asbestos == NULL) return;
    lock(&asbestos->lock);
    bool did_invalidate = false;
    struct fiber_block *block, *tmp;
    for (size_t bucket = 0; bucket < FIBER_PAGE_HASH_SIZE; bucket++) {
        for (int i = 0; i <= 1; i++) {
            struct list *blocks = &asbestos->page_hash[bucket].blocks[i];
            if (list_null(blocks))
                continue;
            list_for_each_entry_safe(blocks, block, tmp, page[i]) {
                fiber_block_disconnect(asbestos, block);
                block->is_jetsam = true;
                block_native_retire(block);
                list_add(&asbestos->jetsam, &block->jetsam);
                ish_diag_add(DIAG_JETSAM_ADDED, 1);   // [FEAT-261027-15]
                did_invalidate = true;
            }
        }
    }
    if (did_invalidate)
        asbestos->invalidate_gen++;
    unlock(&asbestos->lock);
}

// hash_size is a power of two. ARM64 code addresses are 4-byte aligned, so
// `addr % hash_size` left 3 of every 4 buckets empty; fold the address so the
// low bucket bits come from bits 2+ (x86 keeps its byte-granular low bits).
static inline size_t fiber_hash(addr_t addr, size_t size) {
    return (size_t) (addr ^ (addr >> 2) ^ (addr >> 19)) & (size - 1);
}

// The block hash is read on every block-cache miss by every thread of the
// address space, and written only when a block is compiled or dropped. It
// used to be read under asbestos->lock, which a compile holds for tens of
// microseconds: the other threads queued on the mutex and every unlock woke
// one with a syscall (a JVM with eight threads spent 40% of its host CPU in
// that handoff). A spinlock of its own around the few loads of a lookup
// keeps lookups off the compile lock; blocks found stay valid the way they
// always did (jetsam_lock, not asbestos->lock, governs their lifetime).
// Order: asbestos->lock, then hash_lock; never the other way.
static inline void hash_lock(struct asbestos *asbestos) {
    unsigned spins = 0;
    while (atomic_exchange_explicit(&asbestos->hash_spin, 1, memory_order_acquire)) {
        while (atomic_load_explicit(&asbestos->hash_spin, memory_order_relaxed)) {
            if (++spins < 256) {
#if defined(__aarch64__)
                __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
                __asm__ volatile("pause");
#endif
            } else {
                sched_yield();
            }
        }
    }
}
static inline void hash_unlock(struct asbestos *asbestos) {
    atomic_store_explicit(&asbestos->hash_spin, 0, memory_order_release);
}

static void fiber_resize_hash(struct asbestos *asbestos, size_t new_size) {
    TRACE_(verbose, "%d resizing hash to %lu, using %lu bytes for gadgets\n", current_pid(), new_size, asbestos->mem_used);
    struct list *new_hash = calloc(new_size, sizeof(struct list));
    for (size_t i = 0; i < asbestos->hash_size; i++) {
        if (list_null(&asbestos->hash[i]))
            continue;
        struct fiber_block *block, *tmp;
        list_for_each_entry_safe(&asbestos->hash[i], block, tmp, chain) {
            list_remove(&block->chain);
            list_init_add(&new_hash[fiber_hash(block->addr, new_size)], &block->chain);
        }
    }
    free(asbestos->hash);
    asbestos->hash = new_hash;
    asbestos->hash_size = new_size;
}

static void fiber_insert(struct asbestos *asbestos, struct fiber_block *block) {
    asbestos->mem_used += block->used;
    asbestos->num_blocks++;
    // target an average hash chain length of 1-2
    hash_lock(asbestos);
    if (asbestos->num_blocks >= asbestos->hash_size * 2)
        fiber_resize_hash(asbestos, asbestos->hash_size * 4);   // few rounds: each moves every block

    list_init_add(&asbestos->hash[fiber_hash(block->addr, asbestos->hash_size)], &block->chain);
    hash_unlock(asbestos);
    list_init_add(blocks_list(asbestos, PAGE(block->addr), 0), &block->page[0]);
    if (PAGE(block->addr) != PAGE(block->end_addr))
        list_init_add(blocks_list(asbestos, PAGE(block->end_addr), 1), &block->page[1]);
}

static struct fiber_block *fiber_lookup(struct asbestos *asbestos, addr_t addr) {
    hash_lock(asbestos);
    struct list *bucket = &asbestos->hash[fiber_hash(addr, asbestos->hash_size)];
    struct fiber_block *found = NULL;
    if (!list_null(bucket)) {
        struct fiber_block *block;
        list_for_each_entry(bucket, block, chain) {
            if (block->addr == addr) {
                found = block;
                break;
            }
        }
    }
    hash_unlock(asbestos);
    return found;
}

#if defined(ISH_XJIT) && defined(GUEST_X86_64)
// INT_XJIT_PROMOTE: compile block's code once more, the way
// fiber_block_compile() did, for the instruction log; then translate.
static void fiber_block_promote(struct fiber_block *block, struct tlb *tlb) {
    struct gen_state state;
    fiber_block_arena = NULL;   // a throwaway block: plain malloc
    if (!gen_start(block->addr, &state))
        return;
    while (true) {
        xjit_insn_begin(&state);
        bool more = gen_step(&state, tlb);
        xjit_insn_end(&state, tlb);
        if (!more || state.oom)
            break;
        if (state.ip - block->addr >= PAGE_SIZE - 15) {
            gen_exit(&state);
            break;
        }
    }
    if (!state.oom) {
        xjit_insns_done(&state);
        unsigned skip[FIBER_LINKS + 1];
        int nskip = 0;
        for (int i = 0; i < FIBER_LINKS; i++)
            if (state.jump_ip[i] != 0)
                skip[nskip++] = state.jump_ip[i];
        if (state.block_patch_ip != 0)
            skip[nskip++] = state.block_patch_ip;
        struct sct_mark sct_x;
        bool sct_on = sctimes_enabled();
        if (sct_on) sctimes_begin_wall(&sct_x);
        xjit_promote(block, state.block, skip, nskip);
        if (sct_on) sctimes_end(&sct_x, SCT_JIT_XLAT);
        // blocks chained to it while it had no translation: link them to it now
        if (block->xjit_entry != 0) {
            for (int i = 0; i < 2; i++) {
                struct fiber_block *prev;
                list_for_each_entry(&block->jumps_from[i], prev, jumps_from_links[i]) {
                    if (prev->jump_ip[i] != NULL && *prev->jump_ip[i] == (uintptr_t) block->code)
                        xjit_link(prev, i, block);
                }
            }
        }
    }
    fiber_block_release(state.block);
}
#endif

static struct fiber_block *fiber_block_compile_locked(addr_t ip, struct tlb *tlb);
// Compiling reads the guest's code under the compiler's lock: no reading in
// of window pages there (mmu_fill_lazy() did the block's own beforehand).
static struct fiber_block *fiber_block_compile(addr_t ip, struct tlb *tlb) {
#ifdef FASTMEM
    mem_no_fill++;
#endif
    struct fiber_block *block = fiber_block_compile_locked(ip, tlb);
#ifdef FASTMEM
    mem_no_fill--;
#endif
    return block;
}

static struct fiber_block *fiber_block_compile_locked(addr_t ip, struct tlb *tlb) {
    ISH_SIGNPOST_SCOPE_BEGIN(jit, "block_compile", _bc_spid);
    struct gen_state state;
    TRACE("%d %08x --- compiling:\n", current_pid(), ip);
    fiber_block_arena = tlb->mmu->asbestos;
#ifdef ISH_JIT
    struct jit_units *jit_units = jit_units_begin();
#ifdef GUEST_ARM64
    // An earlier process decoded this very code: its stream, no decoding (and
    // no block allocated to be thrown away). A prebuilt gadget comes first.
    if (jit_units && (!native_offload_prebuilt_active() || native_offload_prebuilt_lookup(ip) == NULL)) {
        struct fiber_block *kept = jit_stream_get(ip, tlb, jit_units);
        if (kept) {
            jit_block(kept, jit_units);
            ISH_SIGNPOST_SCOPE_END(jit, "block_compile", _bc_spid);
            return kept;
        }
    }
#endif
#endif
    if (!gen_start(ip, &state))
        return NULL;
#ifdef GUEST_ARM64
    // Pre-built gadget offload (ARM64 only): if a native spec_fn is registered for
    // this function entry, emit one prebuilt gadget covering the whole function
    // instead of the normal gadget stream. Lossless: no registration → normal
    // compile. State stays in guest semantics (spec_fn only touches cpu/tlb).
    if (native_offload_prebuilt_active()) {
        prebuilt_fn spec = native_offload_prebuilt_lookup(ip);
        if (spec != NULL) {
            gen_prebuilt_block(&state, (void *) spec);
            if (state.oom) {  // see the OOM note at the tail of this function
                fiber_block_release(state.block);
                ISH_SIGNPOST_SCOPE_END(jit, "block_compile", _bc_spid);
                return NULL;
            }
            gen_end(&state);
            state.block->used = state.capacity;
            ISH_SIGNPOST_SCOPE_END(jit, "block_compile", _bc_spid);
            return state.block;
        }
    }
#endif
#ifdef ISH_JIT
    state.units = jit_units != NULL;
    if (state.units)
        state.block->gen_how |= GEN_UNITS;
#endif
    while (true) {
#ifdef ISH_JIT
        struct jit_step jit_step = jit_step_begin(&state);
        bool more = gen_step(&state, tlb);
        jit_step_end(jit_units, &jit_step, &state, more, tlb);
        if (!more)
            break;
#elif defined(ISH_XJIT) && defined(GUEST_X86_64)
        // xjit translates instruction by instruction: tell it where each
        // one's gadgets start and end
        xjit_insn_begin(&state);
        bool more = gen_step(&state, tlb);
        xjit_insn_end(&state, tlb);
        if (!more)
            break;
#else
        if (!gen_step(&state, tlb))
            break;
#endif
        if (state.oom)  // buffer is stuck; decoding the rest of the page is wasted work
            break;
        // no block should span more than 2 pages
        // guarantee this by limiting total block size to 1 page
        // guarantee that by stopping as soon as there's less space left than
        // the maximum length of an x86 instruction
        // TODO refuse to decode instructions longer than 15 bytes
        if (state.ip - ip >= PAGE_SIZE - 15) {
            gen_exit(&state);
            break;
        }
    }
    // The gadget buffer could not grow: the emitted stream is truncated and must
    // never run. Discard it and report failure -- the caller raises INT_GPF,
    // which kills this guest process only. [T-ish-jit-oom-abort]
    //
    // Checked BEFORE gen_end(): that function writes through jump_ip[] and
    // block_patch_ip, which are offsets recorded on the assumption the buffer
    // would keep growing. After a failed realloc they can exceed the block's
    // real capacity, so running gen_end() here would overflow the heap.
    if (state.oom) {
        fiber_block_release(state.block);
        ISH_SIGNPOST_SCOPE_END(jit, "block_compile", _bc_spid);
        return NULL;
    }
#if defined(ISH_XJIT) && defined(GUEST_X86_64)
    xjit_insns_done(&state);
#endif
    gen_end(&state);
    assert(state.ip - ip <= PAGE_SIZE);
    state.block->used = state.capacity;
#ifdef ISH_JIT
#ifdef GUEST_ARM64
    jit_stream_put(state.block, jit_units, state.size, state.block_patch_ip);
#endif
    jit_block(state.block, jit_units);
#endif
#ifdef ISH_XJIT
    xjit_block(state.block);
#endif
    ISH_SIGNPOST_SCOPE_END(jit, "block_compile", _bc_spid);
    return state.block;
}

#ifdef GUEST_ARM64
// [T-ish-precise-fault-pc] cpu->pc only follows block boundaries: a gadget
// that faults leaves it at the start of the current block. A signal handler
// then saw the wrong pc (Go could not turn a nil dereference into a panic),
// and resuming -- after the handler, or after the kernel demand-maps a
// growsdown stack or heap page -- re-ran every instruction of the block
// before the fault (`sub sp, sp, #0x1000; str xzr, [sp]` dropped sp twice).
// fiber_exit records the code-stream pointer; decode the block again (same
// guest bytes, same gadget stream) to find the unit it points into. Only runs
// on a fault, so the stream needs no per-instruction pc table.
static void fiber_fix_fault_pc(struct asbestos *asbestos, struct fiber_frame *frame, struct tlb *tlb) {
    uintptr_t *stream = (uintptr_t *) frame->fault_stream;
    addr_t block_addr = frame->cpu.pc;
    size_t pos;
    lock(&asbestos->lock);
    struct fiber_block *block = fiber_lookup(asbestos, block_addr);
    bool inside = block != NULL && stream > block->code && stream <= block->code + block->used;
    pos = inside ? (size_t) (stream - block->code) : 0;
    uint8_t how = 0;
#ifdef ISH_JIT
    if (inside)
        how = block->gen_how;
#endif
    unlock(&asbestos->lock);
    if (!inside)
        return;

    // The faulting gadget's pointer is at code[pos - 1] or before it (a gadget
    // may have consumed some of its arguments); its unit spans the first unit
    // whose end reaches pos.
    struct gen_state state;
    fiber_block_arena = NULL;   // a throwaway block: plain malloc
    if (!gen_again(block_addr, how, &state))
        return;
    addr_t fault_pc = 0;
    while (true) {
        size_t before = state.size;
        addr_t unit_pc = state.ip;
        bool more = gen_step(&state, tlb);
        if (state.oom)
            break;
        if (state.size > before && state.size >= pos) {
            // A two-instruction unit (adrp+ldr, cmp+b.cond) restarts at its
            // first instruction, which is side-effect free.
            fault_pc = unit_pc;
            break;
        }
        if (!more || state.ip - block_addr >= PAGE_SIZE - 15)
            break;
    }
    fiber_block_release(state.block);
    frame->cpu.segfault_block_pc = block_addr;
    frame->cpu.segfault_precise_pc = fault_pc;
}
#endif

// W^X compile wrapper. Guest JITs (bun/JSC) patch their code pages in place
// (inline caches, repatched branches). Without protection, a block compiled
// while such a patch is mid-flight caches torn bytes and keeps executing them
// (root cause of the claude-cli crashes that ISH_NO_BLOCK_CACHE=2 made
// disappear). Protocol:
//   1. Mark the page P_CODE + bump mmu->changes BEFORE reading guest bytes.
//      Every thread's cached writable TLB entry for the page goes stale, so
//      any store now takes the mem_ptr write-miss path, which invalidates the
//      page's blocks, clears P_CODE, and bumps mmu->changes again.
//   2. Compile.
//   3. Verify (seqlock): if mmu->changes moved or P_CODE was cleared, a store
//      may have landed mid-read — discard the block and retry.
// Called under asbestos->lock (compile+insert are already serialized there).
_Atomic uint64_t st_wx_marks = 0, st_wx_retries = 0, st_wx_giveups = 0;
extern _Atomic uint64_t st_wx_clears;  // kernel/memory.c: stores that unprotected a code page
void dump_wx_stats(void) {
    const char *e = getenv("ISH_WX_STATS");
    if (!e || e[0] != '1') return;
    fprintf(stderr, "[wx] marks=%llu clears=%llu retries=%llu giveups=%llu\n",
            (unsigned long long)st_wx_marks, (unsigned long long)st_wx_clears,
            (unsigned long long)st_wx_retries, (unsigned long long)st_wx_giveups);
}
static struct fiber_block *fiber_block_compile_protected(struct asbestos *asbestos, addr_t ip, struct tlb *tlb) {
    struct mmu *mmu = asbestos->mmu;
    for (int attempt = 0; ; attempt++) {
        int marked = mmu_mark_code_page(mmu, PAGE(ip));
        if (marked < 0)
            return fiber_block_compile(ip, tlb);  // page unmapped: nothing to protect
        if (marked > 0)
            atomic_fetch_add_explicit(&st_wx_marks, 1, memory_order_relaxed);
        uint64_t gen = __atomic_load_n(&mmu->changes, __ATOMIC_ACQUIRE);
        struct fiber_block *block = fiber_block_compile(ip, tlb);
        if (block == NULL)
            return NULL;
        bool crossed = PAGE(ip) != PAGE(block->end_addr);
        if (crossed && mmu_mark_code_page(mmu, PAGE(block->end_addr)) > 0) {
            // Tail page was unprotected while we read it; now that it's
            // marked, recompile so both pages are covered by the seqlock.
            fiber_block_free(NULL, block);
            continue;
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&mmu->changes, __ATOMIC_ACQUIRE) == gen &&
                mmu_code_page_intact(mmu, PAGE(ip)) &&
                (!crossed || mmu_code_page_intact(mmu, PAGE(block->end_addr))))
            return block;
        if (attempt >= 16) {
            atomic_fetch_add_explicit(&st_wx_giveups, 1, memory_order_relaxed);
#if ISH_OPT
            // keep "a page with blocks is P_CODE" true: unmapping and stores
            // only look for blocks on P_CODE pages
            mmu_mark_code_page(mmu, PAGE(ip));
            if (crossed)
                mmu_mark_code_page(mmu, PAGE(block->end_addr));
#endif
            return block;  // pathological churn; accept (pre-W^X behavior)
        }
        atomic_fetch_add_explicit(&st_wx_retries, 1, memory_order_relaxed);
        fiber_block_free(NULL, block);
    }
}

// Remove all pointers to the block. It can't be freed yet because another
// thread may be executing it.
static void fiber_block_disconnect(struct asbestos *asbestos, struct fiber_block *block) {
    if (asbestos != NULL) {
        asbestos->mem_used -= block->used;
        asbestos->num_blocks--;
    }
    if (asbestos != NULL)
        hash_lock(asbestos);
    list_remove(&block->chain);
    if (asbestos != NULL)
        hash_unlock(asbestos);
    for (int i = 0; i < 2; i++)
        list_remove_safe(&block->page[i]);
    for (int i = 0; i < FIBER_LINKS; i++) {
        list_remove_safe(&block->jumps_from_links[i]);

        struct fiber_block *prev_block, *tmp;
        list_for_each_entry_safe(&block->jumps_from[i], prev_block, tmp, jumps_from_links[i]) {
#ifdef ISH_JIT
            jit_unlink(prev_block, i);   // first: its native code must not take the link once the slot is open
#endif
            if (prev_block->jump_ip[i] != NULL)
                *prev_block->jump_ip[i] = prev_block->old_jump_ip[i];
#ifdef ISH_XJIT
            if (i < 2)
                xjit_unlink(prev_block, i);
#endif
            list_remove(&prev_block->jumps_from_links[i]);
        }
    }
}

static void fiber_block_free(struct asbestos *asbestos, struct fiber_block *block) {
    fiber_block_disconnect(asbestos, block);
#ifdef ISH_JIT
    jit_block_free(block);
#endif
#ifdef ISH_XJIT
    xjit_block_free(block);
#endif
    fiber_block_release(block);
}

static void fiber_free_jetsam(struct asbestos *asbestos) {
    struct fiber_block *block, *tmp;
    uint64_t freed = 0;
    list_for_each_entry_safe(&asbestos->jetsam, block, tmp, jetsam) {
        list_remove(&block->jetsam);
#ifdef ISH_JIT
        jit_block_free(block);
#endif
#ifdef ISH_XJIT
        xjit_block_free(block);
#endif
        fiber_block_release(block);
        freed++;
    }
    ish_diag_add(DIAG_JETSAM_FREED, freed);   // [FEAT-261027-15]
}

#if defined(_WIN32) && defined(__x86_64__)
// the gadgets keep System V conventions (gadgets-x86_64/entry.S)
__attribute__((sysv_abi))
#endif
int fiber_enter(struct fiber_block *block, struct fiber_frame *frame, struct tlb *tlb);
static int cpu_single_step(struct cpu_state *cpu, struct tlb *tlb);

static inline size_t fiber_cache_hash(addr_t ip) {
    return (ip ^ (ip >> 12)) & (FIBER_CACHE_SIZE - 1);
}

// Is link slot value v the not yet linked address `addr`? Unlinked slots hold
// the guest address with bit 63 set (and bit 62: jit_chain_refused()). All 48
// bits count: V8 puts its code above 4 GB, and comparing the low 32 only left
// every branch of it unlinked, a trip through the run loop each.
static inline bool link_waits_for(uint64_t v, addr_t addr) {
#ifdef GUEST_64BIT
    return v >> 63 && (v & 0xffffffffffffull) == addr;
#else
    return (v & 0xffffffff) == addr;
#endif
}

static int cpu_step_to_interrupt(struct cpu_state *cpu, struct tlb *tlb) {
    struct asbestos *asbestos = cpu->mmu->asbestos;

    // Hold jetsam_lock read during JIT execution.
    // This prevents jetsam cleanup from freeing blocks while we're executing them.
    read_wrlock(&asbestos->jetsam_lock);

    // Use persistent block cache and frame from TLB; invalidate when blocks are jetsam'd
    bool caches_stale = (tlb->block_cache_gen != asbestos->invalidate_gen);
    struct fiber_block **cache = tlb->block_cache;
    if (caches_stale) {
        memset(cache, 0, sizeof(tlb->block_cache));
        tlb->block_cache_gen = asbestos->invalidate_gen;
    }

    // Use persistent frame from TLB (avoids malloc/free + ret_cache zeroing)
    struct fiber_frame *frame = tlb->frame;
    if (frame == NULL) {
        frame = calloc(1, sizeof(struct fiber_frame));
        if (frame == NULL) {
            // Out of memory. fiber_frame is ~48KB; under heavy Node/npm
            // workloads with many worker threads each needing their own
            // TLB+frame, allocation can fail. Release jetsam_lock and
            // surface this as INT_GPF so the guest sees a crash rather
            // than the host deref'ing a NULL frame pointer below.
            read_wrunlock(&asbestos->jetsam_lock);
            return INT_GPF;
        }
        __atomic_store_n(&tlb->frame, frame, __ATOMIC_RELEASE);   // pokers read it (world_poke)
    } else if (caches_stale) {
        // ret_cache holds pointers into block->code; must clear on invalidation
        memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
    }
    frame->last_block = NULL;
    frame->cpu = *cpu;
    assert(asbestos->mmu == cpu->mmu);

    int interrupt = INT_NONE;
    int crash_retry_count = 0;
    while (interrupt == INT_NONE) {
        // Check if blocks were invalidated since last check (e.g. CoW by another thread).
        // This must be inside the loop, not just at function entry, because invalidation
        // can happen while we're in the JIT cycle (between fiber_enter calls).
        if (tlb->block_cache_gen != asbestos->invalidate_gen) {
            memset(cache, 0, sizeof(tlb->block_cache));
            tlb->block_cache_gen = asbestos->invalidate_gen;
            memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
        }

        addr_t ip = CPU_IP(&frame->cpu);
        pc_trace_record(ip);
        // Diagnostic: fake_ip leaked into cpu->pc (bit 63 set). This
        // indicates a gadget wrote a tagged pointer without masking.
        // Trace the first occurrence per task with the frame's LR /
        // previous block so we can locate the culprit gadget.
        // Guest PC with bit 63 set indicates corrupted state — BLR/RET
        // landed on a fake_ip tag or a sentinel pointer leaked through
        // guest memory (e.g. a zero-initialized V8 heap slot combined
        // with pointer tagging). Convert to an INT_GPF at a canonical
        // NULL fault so handle_interrupt's V8 zone recovery can try to
        // unwind instead of looping on fiber_block_compile at the
        // tagged address (which reads unmapped memory forever).
        if (ip & 0xffff000000000000ULL) {
            read_wrunlock(&asbestos->jetsam_lock);
            { bool live_poked = cpu->_poked; *cpu = frame->cpu; cpu->_poked = live_poked; }
            cpu->segfault_addr = ip;
            cpu->segfault_was_write = 0;
            cpu->pc = ip & 0xffffffffffffULL;
            return INT_GPF;
        }
        // Guard: null guest PC means corrupted state (e.g., RET with LR=0
        // after a BL return-address got clobbered, or BR to NULL). Native
        // Linux would deliver SIGSEGV and terminate. In iSH the fault
        // address resolves to the guard-page zeros we map at 0x0-0x1MB,
        // so no SIGSEGV fires from the JIT; instead handle_interrupt
        // re-enters the loop forever. Force-exit with 139 (128+SIGSEGV) so
        // the shell reports "Segmentation fault" and userspace sees a
        // non-zero exit status.
        if (ip == 0) {
            {
                extern char *getenv(const char *);
                static int ndbg = -1;
                if (ndbg == -1) { const char *e = getenv("ISH_NULLPC_DBG"); ndbg = (e && e[0]=='1') ? 1 : 0; }
                if (ndbg) {
                    struct cpu_state *c = &frame->cpu;
                    fprintf(stderr, "[NULLPC] lr(x30)=0x%llx sp=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x16=0x%llx x17=0x%llx\n",
                            (unsigned long long)c->regs[30], (unsigned long long)c->sp,
                            (unsigned long long)c->regs[0], (unsigned long long)c->regs[1],
                            (unsigned long long)c->regs[2], (unsigned long long)c->regs[16],
                            (unsigned long long)c->regs[17]);
                }
            }
            // Release asbestos jetsam_lock held by cpu_step_to_interrupt
            // before calling do_exit_group (which may synchronously reap).
            read_wrunlock(&asbestos->jetsam_lock);
            { bool live_poked = cpu->_poked; *cpu = frame->cpu; cpu->_poked = live_poked; }
            // Fall through to cpu_run_to_interrupt — return INT_GPF with
            // a canonical write=0 so handle_interrupt delivers SIGSEGV.
            cpu->segfault_addr = 0;
            cpu->segfault_was_write = 0;
            cpu->pc = 0;
            return INT_GPF;
        }
#ifdef GUEST_ARM64
        // --- Mixed execution: return from a nested prebuilt-gadget call ---
        // A prebuilt spec_fn that hit a guest bl/blr set LR to PREBUILT_SENTINEL
        // and re-entered the dispatch loop to run the callee. When the callee
        // returns (guest PC == sentinel), unwind back to prebuilt_call so the
        // spec_fn can continue from where the call was.
        if (ip == PREBUILT_SENTINEL) {
            read_wrunlock(&asbestos->jetsam_lock);
            { bool live_poked = cpu->_poked; *cpu = frame->cpu; cpu->_poked = live_poked; }
            return INT_PREBUILT_RET;
        }
        // --- Pluggable native offload (ARM64 guest only) ---
        // If a native handler is registered for this guest PC, run it instead
        // of compiling/dispatching the guest function. Lossless: when nothing
        // is registered, no target matches, or a handler declines, we fall
        // through to the normal gadget path below. No env gate — the scan is
        // skipped entirely unless a target is registered (native_offload_sym_active).
        if (native_offload_sym_active()) {
            // Refresh TLB before any bypass translation: after fork/mmap the
            // page table may have changed and stale entries point into the
            // parent's CoW pages. Handlers do value-copy that needs fresh TLB.
            if (tlb->mem_changes != __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE)) {
                tlb_flush(tlb);
                memset(cache, 0, sizeof(tlb->block_cache));
                tlb->block_cache_gen = asbestos->invalidate_gen;
                memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
                frame->last_block = NULL;
            }
            if (native_offload_sym_dispatch(ip, &frame->cpu, tlb)) {
                // Handler advanced cpu->pc. Keep dispatch-loop state consistent
                // (poke/timer checks the gadget path would do) and re-enter.
                frame->last_block = NULL;
                interrupt = INT_NONE;
#if defined(ISH_JIT) && defined(GUEST_ARM64)
                jit_poll_arm(&frame->cpu);
#endif
                if (__atomic_exchange_n(frame->cpu.poked_ptr, false, __ATOMIC_ACQUIRE))
                    interrupt = INT_TIMER;
                else if ((++frame->cpu.cycle & ((1 << 10) - 1)) == 0)
                    interrupt = INT_TIMER;
                continue;
            }
        }
#endif
        // Trace-JIT bypass: if a native translation already exists for
        // this PC (in the dispatch table), skip the gadget block compile
        // and run native instead. If no translation exists yet, kick off
        // an async translation attempt — but DON'T call into native this
        // iteration; let the gadget run once, future iterations get the
        // native fast path.
        struct fiber_block *block = NULL;
        {
            // ISH_NO_BLOCK_CACHE=2: never reuse a translated block — compile a
            // fresh one on every dispatch (diagnostic tool for stale-translation
            // hypotheses; the old blocks pile up in the hash until jetsam).
            static int no_block_cache = -1;
            if (no_block_cache == -1) {
                const char *e = getenv("ISH_NO_BLOCK_CACHE");
                no_block_cache = e ? atoi(e) : 0;
            }
            // ISH_NO_JIT_REUSE=1: compile fresh for guest-JIT-pool addresses
            // only (diagnostic: localizes stale-translation suspects).
            static int no_jit_reuse = -1;
            if (no_jit_reuse == -1) {
                const char *e = getenv("ISH_NO_JIT_REUSE");
                no_jit_reuse = (e && e[0] == '1') ? 1 : 0;
            }
            size_t cache_index = fiber_cache_hash(ip);
            block = cache[cache_index];
            if (no_block_cache >= 2 ||
                    (no_jit_reuse && ip >= 0xc0000000ULL && ip < 0xe0000000ULL)) {
#ifdef FASTMEM
                mmu_fill_lazy(asbestos->mmu, ip);
#endif
                lock(&asbestos->lock);
                block = fiber_block_compile(ip, tlb);
                if (block == NULL) {
                    unlock(&asbestos->lock);
                    interrupt = INT_GPF;
                    frame->cpu.segfault_addr = 0;
                    frame->cpu.segfault_was_write = 0;
                    break;
                }
                fiber_insert(asbestos, block);
                unlock(&asbestos->lock);
            } else
            if (block == NULL || block->addr != ip) {
                extern int stage_trace_on(void);
                extern _Atomic uint64_t st_block_cache_miss, st_block_compile;
                if (stage_trace_on())
                    atomic_fetch_add_explicit(&st_block_cache_miss, 1, memory_order_relaxed);
#ifdef FASTMEM
                mmu_fill_lazy(asbestos->mmu, ip);
#endif
                // Compiled already by this or another thread: no need for the
                // compile lock, which another thread's compile may hold.
                block = fiber_lookup(asbestos, ip);
                if (block == NULL) {
                lock(&asbestos->lock);
                block = fiber_lookup(asbestos, ip);
                if (block == NULL) {
                    struct sct_mark sct_c;
                    bool sct_on = sctimes_enabled();
                    if (sct_on) sctimes_begin_wall(&sct_c);
                    block = fiber_block_compile_protected(asbestos, ip, tlb);
                    if (sct_on) sctimes_end(&sct_c, SCT_JIT_COMPILE);
                    if (block == NULL) {
                        unlock(&asbestos->lock);
                        interrupt = INT_GPF;
                        frame->cpu.segfault_addr = 0;
                        frame->cpu.segfault_was_write = 0;
                        break;
                    }
                    fiber_insert(asbestos, block);
                    if (stage_trace_on())
                        atomic_fetch_add_explicit(&st_block_compile, 1, memory_order_relaxed);
                } else {
                    TRACE("%d %08x --- missed cache\n", current_pid(), ip);
                }
                unlock(&asbestos->lock);
                }
                cache[cache_index] = block;
            }
        }
        // ISH_NO_CHAIN=1: never patch direct-jump chains between blocks, so
        // every block exit returns to this dispatch loop (diagnostic).
        static int no_chain = -1;
        if (no_chain == -1) {
            const char *e = getenv("ISH_NO_CHAIN");
            no_chain = (e && e[0] == '1') ? 1 : 0;
        }
        // ISH_NO_RETCACHE=1: flush the per-frame return-target cache before
        // every dispatch so `ret` gadgets can never jump via a cached entry
        // (diagnostic).
        static int no_retcache = -1;
        if (no_retcache == -1) {
            const char *e = getenv("ISH_NO_RETCACHE");
            no_retcache = (e && e[0] == '1') ? 1 : 0;
        }
        if (no_retcache)
            memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
#ifdef ISH_JIT
        // Not translated yet: count this entry (jit_block_heat). A block keeps
        // coming back here until it is translated: neither it nor a block
        // leading into it is chained meanwhile.
        if (block != NULL && block->jit_pending != NULL && jit_block_heat_due(block)) {
            lock(&asbestos->lock);
            if (block->jit_pending != NULL && !block->is_jetsam) {
                // The edge profile it gathered as gadgets has it go on past a
                // branch the other way (gen_cond_end()): compile it again, the
                // old one goes the way of invalidated blocks.
                if (jit_block_regen_wanted(block)) {
                    struct fiber_block *nb = fiber_block_compile_protected(asbestos, block->addr, tlb);
                    if (nb != NULL) {
                        fiber_block_disconnect(asbestos, block);
                        block->is_jetsam = true;
                        block_native_retire(block);
                        list_add(&asbestos->jetsam, &block->jetsam);
                        asbestos->invalidate_gen++;
                        fiber_insert(asbestos, nb);
                        cache[fiber_cache_hash(ip)] = nb;
                        block = nb;
                    }
                }
                jit_block_heat(block, tlb);
            }
            unlock(&asbestos->lock);
        }
#endif
        struct fiber_block *last_block = no_chain ? NULL : frame->last_block;
        if (block != NULL && last_block != NULL &&
                !last_block->is_jetsam && !block->is_jetsam &&
#ifdef ISH_JIT
                last_block->jit_pending == NULL && block->jit_pending == NULL &&
#endif
                (last_block->jump_ip[0] != NULL ||
                 last_block->jump_ip[1] != NULL ||
                 last_block->jump_ip[FIBER_LINKS - 2] != NULL ||
                 last_block->jump_ip[FIBER_LINKS - 1] != NULL)) {
            {
                extern int stage_trace_on(void);
                extern _Atomic uint64_t st_chain_attempts;
                if (stage_trace_on())
                    atomic_fetch_add_explicit(&st_chain_attempts, 1, memory_order_relaxed);
            }
            // [T-ish-chain-precheck] Take the lock only when a link slot of
            // last_block still holds this block's address. Most transitions
            // that come back here match none (a ret or br, or a slot already
            // linked elsewhere), and every one paid a trylock/unlock: 7% of
            // the host CPU of a gadget-only Chromium render. A slot read
            // racing with its linking is harmless: the check under the lock
            // decides.
            bool chain_wanted = false;
            for (int i = 0; i < FIBER_LINKS && !chain_wanted; i++) {
                uintptr_t *slot = last_block->jump_ip[i];
                if (slot == NULL)
                    continue;
                uint64_t v = __atomic_load_n(slot, __ATOMIC_RELAXED);
                chain_wanted = link_waits_for(v, block->addr);
            }
            if (chain_wanted && trylock(&asbestos->lock) == 0) {
                // can't mint new pointers to a block that has been marked jetsam
                // and is thus assumed to have no pointers left
                if (!last_block->is_jetsam && !block->is_jetsam) {
                    for (int i = 0; i < FIBER_LINKS; i++) {
                        if (last_block->jump_ip[i] == NULL ||
                                !link_waits_for(*last_block->jump_ip[i], block->addr))
                            continue;
#ifdef ISH_JIT
                        if (!jit_chain_ok(last_block, i, block)) {
                            // still unchained, but its native code may enter block
                            // directly; block leaving the cache undoes that
                            if (jit_chain_refused(last_block, i, block)) {
                                list_remove_safe(&last_block->jumps_from_links[i]);
                                list_add(&block->jumps_from[i], &last_block->jumps_from_links[i]);
                            }
                            continue;
                        }
                        list_remove_safe(&last_block->jumps_from_links[i]);
#endif
                        *last_block->jump_ip[i] = (uintptr_t) block->code;
                        list_add(&block->jumps_from[i], &last_block->jumps_from_links[i]);
#ifdef ISH_JIT
                        jit_link(last_block, i, block);
#endif
#ifdef ISH_XJIT
                        if (i < 2)
                            xjit_link(last_block, i, block);
#endif
                    }
                }
                unlock(&asbestos->lock);
            }
        }
#ifdef ISH_JIT
        if (block != NULL && frame->last_block != NULL && frame->last_block->jit_pending != NULL)
            jit_edge_record(frame->last_block, block->addr);
#endif
        if (block != NULL) frame->last_block = block;

        // block may be jetsam, but that's ok, because it can't be freed until
        // every thread on this asbestos is not executing anything

        TRACE("%d %08x --- cycle %ld\n", current_pid(), ip, frame->cpu.cycle);

        // Save block start PC to thread-local for crash recovery.
        // The signal handler reads this to restore cpu->pc on SIGSEGV.
        jit_saved_pc = frame->cpu.pc;

        if (blk_prof_on() && block != NULL)
            blk_prof_record(blk_prof_key(tlb, block->addr), (block->end_addr - block->addr) >> 2);

        // Count dispatch-loop iterations (gated). Cached env check.
        {
            static int g_dispatch_count = -1;
            extern _Atomic uint64_t s_dispatch_iterations;
            if (g_dispatch_count == -1) {
                const char *e = getenv("ISH_DISPATCH_COUNT");
                extern int stage_trace_on(void);
                g_dispatch_count = ((e && e[0] == '1') || stage_trace_on()) ? 1 : 0;
            }
            if (g_dispatch_count)
                atomic_fetch_add_explicit(&s_dispatch_iterations, 1, memory_order_relaxed);
        }

#ifdef GUEST_ARM64
        frame->fault_stream = 0;    // no C is called yet (save_c)
#endif
        jit_frame = frame;
        in_jit = 1;
#ifdef ISH_JIT
        jit_exec_ready();
#ifdef GUEST_ARM64
        jit_poll_ready(&frame->cpu);
#endif
#endif
#if defined(ISH_JIT) && defined(GUEST_ARM64)
        // cpu_poke() sets the flag and then looks whether this thread is in
        // guest code; here it is the other way round, so one of the two sees
        // the other. A poke between two runs then costs no fault.
        bool *in_code = frame->cpu.poked_ptr + 1;
        __atomic_store_n(in_code, true, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(frame->cpu.poked_ptr, __ATOMIC_SEQ_CST))
            interrupt = INT_NONE;   // seen to below
        else
            interrupt = fiber_enter(block, frame, tlb);
        __atomic_store_n(in_code, false, __ATOMIC_RELEASE);
#else
        interrupt = fiber_enter(block, frame, tlb);
#endif
        in_jit = 0;
        jit_frame = NULL;
#if defined(ISH_JIT) && defined(GUEST_ARM64)
        // A poll fault brought us here: the page is readable again before the
        // poke is looked at below, so a poke after that look faults the next poll.
        jit_poll_arm(&frame->cpu);
#endif
#if defined(ISH_XJIT) && defined(GUEST_X86_64)
        if (interrupt == INT_XJIT_PROMOTE) {
            struct fiber_block *hot = frame->xjit_promote;
            frame->xjit_promote = NULL;
            lock(&asbestos->lock);
            if (hot != NULL && !hot->is_jetsam) {
                struct sct_mark sct_p;
                bool sct_on = sctimes_enabled();
                if (sct_on) sctimes_begin_wall(&sct_p);
                fiber_block_promote(hot, tlb);
                if (sct_on) sctimes_end(&sct_p, SCT_JIT_PROMOTE);
            }
            unlock(&asbestos->lock);
            interrupt = INT_NONE;
        }
#endif
#ifdef GUEST_ARM64
        frame->cpu.segfault_precise_pc = 0;
        if (interrupt == INT_GPF)
            fiber_fix_fault_pc(asbestos, frame, tlb);
#endif


        // Check if fiber_enter returned due to a JIT crash (signal handler
        // redirected PC to jit_crash_trampoline which returns INT_JIT_CRASH).
        // The signal handler already set cpu->segfault_addr, cpu->pc, etc.
        if (interrupt == INT_JIT_CRASH) {
#ifdef GUEST_ARM64
            // The handler had to guess the guest's address from registers. It
            // is sure of the host's, and the TLB knows whose that is, or else
            // the page table (which this thread has locked).
            struct mem *mem = container_of(tlb->mmu, struct mem, mmu);
            addr_t fault_addr;
            bool known = tlb_find_host_addr(tlb, jit_last_host_fault, &fault_addr) ||
                    mem_find_host_addr(mem, jit_last_host_fault, &fault_addr);
            if (known)
                frame->cpu.segfault_addr = fault_addr;
            // All that is in front of the instruction is done, and nothing of
            // it: it is to be tried again, not the block, which would add to a
            // register or move the stack once more each time.
            fiber_fix_fault_pc(asbestos, frame, tlb);
            if (frame->cpu.segfault_precise_pc != 0) {
                frame->cpu.pc = frame->cpu.segfault_precise_pc;
                frame->cpu.segfault_precise_pc = 0;
            }
            // Of a file that was cut there is nothing to try again.
            if (known && mem_page_is_lost_locked(mem, fault_addr))
                crash_retry_count = 16;
#endif
            // Flush all caches to get fresh host pointers.
            tlb_flush(tlb);
            memset(cache, 0, sizeof(tlb->block_cache));
            tlb->block_cache_gen = asbestos->invalidate_gen;
            memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
            frame->last_block = NULL;

            crash_retry_count++;
            if (crash_retry_count >= 16) {
                // Too many consecutive crashes — escalate to INT_GPF for handle_interrupt
                interrupt = INT_GPF;
                crash_retry_count = 0;
            } else {
                // Retry: convert to INT_NONE so the loop continues
                interrupt = INT_NONE;
            }
        } else {
            crash_retry_count = 0;
        }

        // (debug trace removed)

        // Check if page table changed (mmap/munmap by another thread) EVERY BLOCK.
#if ISH_OPT
        // The block and return caches only hold blocks, which a change that
        // invalidates them takes out through invalidate_gen (checked at the
        // top of the loop); the TLB drops what the changes touched.
        uint64_t changes = __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE);
        if (tlb->mem_changes != (unsigned) changes) {
            tlb_sync(tlb, changes);
            frame->last_block = NULL;
        }
#else
        if (tlb->mem_changes != __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE)) {
            tlb_flush(tlb);
            memset(cache, 0, sizeof(tlb->block_cache));
            tlb->block_cache_gen = asbestos->invalidate_gen;
            memset(frame->ret_cache, 0, sizeof(frame->ret_cache));
            frame->last_block = NULL;
        }
#endif

        if (interrupt == INT_NONE && __atomic_exchange_n(frame->cpu.poked_ptr, false, __ATOMIC_ACQUIRE)) {
            interrupt = INT_TIMER;
#if defined(ISH_XJIT) && defined(GUEST_X86_64)
            xjit_poked(asbestos);
#endif
            {
                extern int stage_trace_on(void);
                extern _Atomic uint64_t st_int_poke, st_int_poke_foreign;
                if (stage_trace_on()) {
                    atomic_fetch_add_explicit(&st_int_poke, 1, memory_order_relaxed);
                    if (frame->cpu.poked_ptr != &cpu->_poked)
                        atomic_fetch_add_explicit(&st_int_poke_foreign, 1, memory_order_relaxed);
                }
            }
        }
#if ISH_OPT
        // Leave the loop, and so let go of mem->lock (task_run_current() takes
        // it for reading around this whole loop), while a writer waits for it:
        // mmap, munmap, mprotect, the stack of a new thread. Native code comes
        // back here when its cycle count wraps, but leaves it at a multiple of
        // 1024 that the increment below steps past, so a thread spinning in a
        // native loop never left and another thread's pthread_create waited
        // until it finished: CoreMark's 4 threads ran two at a time.
        if (interrupt == INT_NONE &&
                atomic_load_explicit(&container_of(tlb->mmu, struct mem, mmu)->lock.writers, memory_order_relaxed))
            interrupt = INT_TIMER;
#endif
        // A tick every 1024 cycles counted here. JIT code chains blocks
        // natively and counts its back edges in the same field, coming back
        // here rarely and with the count at a multiple of 1024: that is a
        // tick too, or the count here alone would take ~1M of its exits per
        // tick. (Not for gadgets: their chained exits come back that way every
        // 1024 blocks, and a tick there costs ~12% of an import httpx.) The
        // count moves on either way, so the next pass does not tick again.
        // Windows only: the Mac line gets threads out of native loops with the
        // mm-writer check above instead, and the extra ticks cost it ~5% of
        // CoreMark (every native return at a multiple of 1024 went through
        // handle_interrupt).
        bool tick_due = false;
        if (interrupt == INT_NONE) {
#if defined(ISH_JIT) && defined(_WIN32)
            static int jit_ticks = -1;
            if (jit_ticks < 0)
                jit_ticks = jit_enabled();
            tick_due = jit_ticks && (frame->cpu.cycle & ((1 << 10) - 1)) == 0;
#endif
            tick_due |= (++frame->cpu.cycle & ((1 << 10) - 1)) == 0;
        }
        if (tick_due) {
            interrupt = INT_TIMER;
#if defined(ISH_XJIT) && defined(GUEST_X86_64)
            xjit_tick(asbestos);
#endif
            {
                extern int stage_trace_on(void);
                extern _Atomic uint64_t st_int_cycle;
                if (stage_trace_on())
                    atomic_fetch_add_explicit(&st_int_cycle, 1, memory_order_relaxed);
            }
        }
        // PC histogram: sample on every block exit (not just timer ticks).
        // Weight by guest insn count of the block just executed; this gives
        // the per-insn share rather than per-block-dispatch share.
        // Chained blocks skip this loop entirely — but V8 jitless interp
        // dispatch ends in computed-goto (gret, unchainable) so V8 ranges
        // remain fully visible. Other code (loops with direct jumps) gets
        // chained and becomes invisible, biasing the histogram TOWARD V8.
        // Therefore the V8 share measured here is a lower bound on V8's
        // true insn-level share.
        if (pc_hist_on() && frame->last_block != NULL) {
            struct fiber_block *b = frame->last_block;
            uint64_t pc = b->addr;
            uint64_t weight = (b->end_addr - b->addr) >> 2;  // insns
            if (weight == 0) weight = 1;
            if (pc < ((uint64_t)PC_HIST_BUCKETS << PC_HIST_SHIFT))
                atomic_fetch_add_explicit(&pc_hist[pc >> PC_HIST_SHIFT], weight, memory_order_relaxed);
            if (pc_fine_on() && pc >= PC_HIST_FINE_BASE) {
                uint64_t fi = (pc - PC_HIST_FINE_BASE) >> PC_HIST_FINE_SHIFT;
                if (fi < PC_HIST_FINE_N)
                    atomic_fetch_add_explicit(&pc_hist_fine[fi], weight, memory_order_relaxed);
            }
        }
    }
    // _poked is owned by the poked_ptr channel (cpu_poke / the exchange above),
    // never by struct copy. Copying frame->cpu._poked back would resurrect a
    // stale 'true' snapshot taken at loop entry: the exchange cleared the live
    // byte and returned INT_TIMER, then the copy-back re-arms it, making every
    // block dispatch interrupt forever (and fork inherits the storm).
    { bool live_poked = cpu->_poked; *cpu = frame->cpu; cpu->_poked = live_poked; }

    // Release jetsam_lock read. Jetsam cleanup can now proceed.
    read_wrunlock(&asbestos->jetsam_lock);

    return interrupt;
}

static int cpu_single_step(struct cpu_state *cpu, struct tlb *tlb) {
    struct gen_state state;
    fiber_block_arena = NULL;   // a throwaway block: plain malloc
    if (!gen_start(CPU_IP(cpu), &state))
        return INT_GPF;
    gen_step(&state, tlb);
    gen_exit(&state);
    gen_end(&state);

    struct fiber_block *block = state.block;
    struct fiber_frame frame = {.cpu = *cpu};
#ifdef ISH_JIT
    jit_exec_ready();
#endif
    int interrupt = fiber_enter(block, &frame, tlb);
    *cpu = frame.cpu;
    fiber_block_free(NULL, block);
    if (interrupt == INT_NONE)
        interrupt = INT_DEBUG;
    return interrupt;
}

#ifdef GUEST_ARM64
// Mixed execution: run guest function `target_pc` to completion as threaded-
// code and return its result (guest x0). Called from a prebuilt spec_fn at a
// bl/blr site. The callee runs through the normal dispatch loop; we point its
// return address at PREBUILT_SENTINEL so cpu_step_to_interrupt hands control
// back (INT_PREBUILT_RET) exactly when the callee returns. PC/LR are saved and
// restored so the spec_fn resumes cleanly.
uint64_t prebuilt_call(struct cpu_state *cpu, struct tlb *tlb, addr_t target_pc) {
    // The caller (a prebuilt spec_fn) runs on tlb->frame->cpu, driven by the
    // gadget inside an *outer* cpu_step_to_interrupt. We must run the callee
    // WITHOUT disturbing that outer frame: cpu_step_to_interrupt copies the
    // passed cpu into tlb->frame->cpu and mutates frame->last_block / ret_cache
    // / block_cache_gen as it runs. Reusing the same frame corrupts the outer
    // spec_fn's execution context (observed: PyUnicode_New re-enters itself
    // forever after calling PyMem_RawMalloc). So we swap in a private frame for
    // the duration of the nested call and restore the outer one afterwards.
    struct fiber_frame *outer_frame = tlb->frame;
    tlb->frame = NULL;                   // force a fresh frame to be allocated

    struct cpu_state nested = *cpu;      // callee runs on its own cpu copy
    nested.pc = target_pc;
    nested.regs[30] = PREBUILT_SENTINEL; // callee returns here

    for (;;) {
        int interrupt = cpu_step_to_interrupt(&nested, tlb);
        if (interrupt == INT_PREBUILT_RET)
            break;
        // A syscall/timer/etc. fired inside the callee. Service it the same way
        // the kernel's run loop would, then continue the nested call.
        extern void handle_interrupt(int interrupt);
        nested.trapno = interrupt;
        handle_interrupt(interrupt);
    }

    // Copy back the callee's observable effects (result reg + any caller-saved
    // state the ABI lets a callee clobber). The outer cpu keeps its own pc/lr.
    uint64_t ret = nested.regs[0];
    for (int i = 0; i < 18; i++) cpu->regs[i] = nested.regs[i];  // x0..x17 caller-saved
    cpu->sp = nested.sp;

    // Restore the outer frame, then free the nested one once no poker
    // (world_poke, mem_poke_readers) can still be looking at it.
    struct fiber_frame *nested_frame = tlb->frame;
    __atomic_store_n(&tlb->frame, outer_frame, __ATOMIC_RELEASE);
    if (nested_frame != NULL && nested_frame != outer_frame) {
        if (tlb->listed != NULL) {
            mmu_tlbs_lock(tlb->listed);
            mmu_tlbs_unlock(tlb->listed);
        }
        free(nested_frame);
    }
    return ret;
}
#endif

#ifdef GUEST_X86_64
// ISH_X64_TRACE=<file>: run one instruction per block and log rip, the
// registers and the flags before each, for bring-up of the x86_64 guest.
// ISH_X64_TRACE_RANGE=<lo>-<hi> (hex) logs only rip in [lo, hi). Slow.
static addr_t x64_trace_lo, x64_trace_hi = ~(addr_t) 0;
static volatile sig_atomic_t x64_trace_armed = 1;
static void x64_trace_arm(int sig) {
    (void) sig;
    x64_trace_armed = 1;
}
static FILE *x64_trace_file(void) {
    static FILE *f;
    static int init;
    if (!init) {
        init = 1;
        const char *path = getenv("ISH_X64_TRACE");
        if (path != NULL)
            f = fopen(path, "w");
        const char *on_usr2 = getenv("ISH_X64_TRACE_ON_USR2");
        if (f != NULL && on_usr2 != NULL && on_usr2[0] == '1') {
            x64_trace_armed = 0;
            signal(SIGUSR2, x64_trace_arm);
        }
        const char *range = getenv("ISH_X64_TRACE_RANGE");
        unsigned long long lo, hi;
        if (range != NULL && sscanf(range, "%llx-%llx", &lo, &hi) == 2) {
            x64_trace_lo = lo;
            x64_trace_hi = hi;
        }
    }
    return f;
}

// ISH_X64_TRACE_RING=<n>: keep only the last n steps (of all threads) in
// memory and write them to the trace file when ish gets SIGTERM (a hang
// killed by timeout). With ISH_X64_TRACE_ON_USR2=1 the guest runs at full
// speed until ish gets SIGUSR2 (ish uses SIGUSR1 itself), and only then starts single-stepping.
struct x64_trace_rec {
    int tid;
    uint64_t rip, regs[16];
};
static struct x64_trace_rec *x64_ring;
static unsigned x64_ring_size;
static _Atomic unsigned x64_ring_next;
static FILE *x64_ring_file;
static void x64_ring_dump(int sig) {
    unsigned end = x64_ring_next, n = end < x64_ring_size ? end : x64_ring_size;
    for (unsigned i = end - n; i != end; i++) {
        struct x64_trace_rec *r = &x64_ring[i % x64_ring_size];
        fprintf(x64_ring_file, "%d %llx", r->tid, (unsigned long long) r->rip);
        for (int j = 0; j < 16; j++)
            fprintf(x64_ring_file, " %llx", (unsigned long long) r->regs[j]);
        fprintf(x64_ring_file, "\n");
    }
    fclose(x64_ring_file);
    _exit(128 + sig);
}

static int x64_trace_steps(struct cpu_state *cpu, struct tlb *tlb, FILE *f) {
    int interrupt;
    static int ring_init;
    if (!ring_init) {
        ring_init = 1;
        const char *n = getenv("ISH_X64_TRACE_RING");
        if (n != NULL && atoi(n) > 0) {
            x64_ring_size = atoi(n);
            x64_ring = calloc(x64_ring_size, sizeof(*x64_ring));
            x64_ring_file = f;
            signal(SIGTERM, x64_ring_dump);
        }
    }
    if (x64_ring != NULL) {
        do {
            struct x64_trace_rec *r = &x64_ring[x64_ring_next++ % x64_ring_size];
            r->tid = current_pid();
            r->rip = cpu->rip;
            memcpy(r->regs, cpu->regs, sizeof(r->regs));
            interrupt = cpu_single_step(cpu, tlb);
        } while (interrupt == INT_DEBUG && !cpu->tf);
        return interrupt;
    }
    do {
        if (cpu->rip < x64_trace_lo || cpu->rip >= x64_trace_hi)
            goto step;
        struct cpu_state flags = *cpu;
        collapse_flags(&flags);
        fprintf(f, "%llx fl=%x a=%llx c=%llx d=%llx b=%llx sp=%llx bp=%llx si=%llx di=%llx"
                " 8=%llx 9=%llx 10=%llx 11=%llx 12=%llx 13=%llx 14=%llx 15=%llx\n",
                (unsigned long long) cpu->rip, flags.eflags & 0x8d5,
                (unsigned long long) cpu->rax, (unsigned long long) cpu->rcx,
                (unsigned long long) cpu->rdx, (unsigned long long) cpu->rbx,
                (unsigned long long) cpu->rsp, (unsigned long long) cpu->rbp,
                (unsigned long long) cpu->rsi, (unsigned long long) cpu->rdi,
                (unsigned long long) cpu->r8, (unsigned long long) cpu->r9,
                (unsigned long long) cpu->r10, (unsigned long long) cpu->r11,
                (unsigned long long) cpu->r12, (unsigned long long) cpu->r13,
                (unsigned long long) cpu->r14, (unsigned long long) cpu->r15);
    step:
        interrupt = cpu_single_step(cpu, tlb);
    } while (interrupt == INT_DEBUG && !cpu->tf);
    fflush(f);
    return interrupt;
}
#endif

#if ISH_HOST_VM
#include "asbestos/guest-x86_64/vm.c"
#define VM_BACKEND 1
#endif

int cpu_run_to_interrupt(struct cpu_state *cpu, struct tlb *tlb) {
    ish_thread_marker = 1;
    if (cpu->poked_ptr == NULL)
        cpu->poked_ptr = &cpu->_poked;
#ifdef GUEST_ARM64
    // NOTE: Do NOT invalidate exclusive monitor here.
    // This function is called once, but the inner loop (cpu_step_to_interrupt)
    // calls fiber_enter repeatedly. The LDXR/STXR pair may span multiple
    // fiber_enter calls (unchained blocks). Invalidating here would break
    // LDXR/STXR atomicity across block boundaries.
    // The exclusive monitor is invalidated by STXR itself (success or fail)
    // and by context switches / signal delivery.
#endif
    struct asbestos *asbestos = cpu->mmu->asbestos;
    // the caller may have entered already, outside its lock (cpu_world_enter())
    bool enter = !world_in;
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    if (enter)
        world_enter();
#endif
    __atomic_add_fetch(&asbestos->active_threads, 1, __ATOMIC_RELAXED);
#ifdef GUEST_X86_64
    FILE *trace = x64_trace_file();
    int interrupt;
#ifdef VM_BACKEND
    if (vm_ready(cpu)) {
        interrupt = vm_run(cpu);   // no TLB in a VM
    } else
#endif
    {
        tlb_refresh(tlb, cpu->mmu);
        interrupt = trace != NULL && x64_trace_armed ? x64_trace_steps(cpu, tlb, trace) :
            (CPU_HAS_SINGLE_STEP ? cpu_single_step : cpu_step_to_interrupt)(cpu, tlb);
    }
#else
    tlb_refresh(tlb, cpu->mmu);
    int interrupt = (CPU_HAS_SINGLE_STEP ? cpu_single_step : cpu_step_to_interrupt)(cpu, tlb);
#endif
    cpu->trapno = interrupt;
    __atomic_sub_fetch(&asbestos->active_threads, 1, __ATOMIC_RELAXED);
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    if (enter)
        world_leave();
#else
    (void) enter;
#endif

    // A look at the list without the lock first: every thread comes here at
    // every quantum (after each system call), and taking the lock to find
    // the list empty, which it nearly always is, had a dozen threads
    // sleeping on it (an eighth of typst's mutex waits). A block put on the
    // list meanwhile is seen at a later quantum.
    if (__atomic_load_n(&asbestos->jetsam.next, __ATOMIC_RELAXED) != &asbestos->jetsam) {
        lock(&asbestos->lock);
        bool any = !list_empty(&asbestos->jetsam);
        unlock(&asbestos->lock);

        // Write lock ensures all JIT threads have exited (they hold read lock).
        // Use trylock so only ONE cleaner thread runs at a time; others skip
        // and let the winner handle the jetsam list. This avoids a
        // multi-writer contention pattern that can wedge macOS psynch rwlock
        // when many node/npm worker threads all try to clean jetsam at once.
        // (The jetsam list will still get drained by whichever thread wins.)
        if (any && write_wrtrylock(&asbestos->jetsam_lock)) {
            lock(&asbestos->lock);
            fiber_free_jetsam(asbestos);
            unlock(&asbestos->lock);
            write_wrunlock(&asbestos->jetsam_lock);
        }
    }

    return interrupt;
}

void cpu_poke(struct cpu_state *cpu) {
    {
        extern int stage_trace_on(void);
        extern _Atomic uint64_t st_poke_calls;
        if (stage_trace_on())
            atomic_fetch_add_explicit(&st_poke_calls, 1, memory_order_relaxed);
    }
    __atomic_store_n(cpu->poked_ptr, true, __ATOMIC_SEQ_CST);
#ifdef VM_BACKEND
    vm_poke(cpu);
#endif
#if defined(ISH_JIT) && defined(GUEST_ARM64)
    if (__atomic_load_n(cpu->poked_ptr + 1, __ATOMIC_SEQ_CST))
        jit_poll_disarm(cpu);   // native code polls instead of counting: make its next poll fault
#endif
}

void cpu_poll_init(struct cpu_state *cpu) {
#if defined(ISH_JIT) && defined(GUEST_ARM64)
    cpu->poll_page = jit_poll_alloc();
    cpu->poll_dis = false;
#else
    (void) cpu;
#endif
}

void cpu_poll_release(struct cpu_state *cpu) {
#if defined(ISH_JIT) && defined(GUEST_ARM64)
    jit_poll_free(cpu->poll_page);
    cpu->poll_page = NULL;
#else
    (void) cpu;
#endif
}
