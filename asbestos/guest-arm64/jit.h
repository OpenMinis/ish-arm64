#ifndef ASBESTOS_ARM64_JIT_H
#define ASBESTOS_ARM64_JIT_H

// Native JIT for the ARM64 guest (build option -Djit=true, defines ISH_JIT).
//
// A layer on top of the threaded-code blocks: after a block's gadget stream is
// generated, runs of supported guest instructions are translated to host code
// in a MAP_JIT region and the first gadget pointer of each run is replaced by
// a pointer to that code. Anything else still runs as gadgets, so block
// chaining, ret_cache and the fallback paths are those of the gadget engine.
//
// - The hottest guest registers live in fixed host registers across native
//   code and are stored back whenever control leaves it.
// - Loads/stores inline the TLB lookup; a miss resumes the unit's gadget.
// - Block ends (b/bl/b.cond/cbz/tbz/ret/br/blr) are translated; chained
//   successors are reached through patched direct branches.
//
// Without ISH_JIT none of this is compiled and every hook below is absent, so
// the default build is the plain gadget engine. With it, ISH_JIT=0 in the
// environment turns the translator off at run time (the BLR code stream keeps
// its JIT layout). Tuning / diagnostics: ISH_JIT_PIN=0, ISH_JIT_LINK=0,
// ISH_JIT_LOOP=0, ISH_JIT_SIMD=0, ISH_JIT_STATS=1, ISH_JIT_DUMP=<file>,
// ISH_JIT_MAP=<file> (native code -> guest module and file offset).
//
// ISH_JIT_PIC=1 emits position-independent code (jit.c, "PIC"): nothing in it
// depends on where the guest module or its blocks live, and a registry reuses
// a translation for every block with the same key, across processes.
//
// AOT: in PIC mode ISH_JIT_RECORD=<file> writes the translations of one module
// (ISH_JIT_RECORD_MOD, default ld-musl) at exit, and tools/jit_aot turns them
// into an image that a target links in (aot.h). A build with -Djit_emit=false
// runs only such images and never maps executable memory; ISH_JIT_AOT_ONLY=1
// does the same in a JIT build.

#ifdef ISH_JIT

#include <stdbool.h>
#include <stdint.h>
#include "asbestos/gen.h"
#include "util/macopt.h"

#define JIT_MAX_UNITS 1100

// One gen_step() worth of code-stream words and the guest code it covers.
struct jit_unit {
    unsigned start, end;   // [start, end) in block->code
    uint64_t pc;           // guest address of the first instruction
    uint8_t n;             // guest instructions consumed (0..2)
    bool follow;           // a forward `b` that was followed inline
    bool last;             // the block-ending unit
    bool inv;              // not `last`: the block goes on at the taken side; the fall-through is the side exit
    int8_t slot[2];        // jump_ip[] indices its branch took (taken, fall-through; -1 none):
                           // set on a unit that is not `last`, the block goes on at the fall-through
    uint32_t w[2];         // instruction words
};

struct jit_units {
    unsigned n;            // > JIT_MAX_UNITS: overflowed, block is not translated
    // conditional branches the block went on past at the fall-through: the
    // edge profile may later say to go on with the taken side instead
    // (jit_block_regen_wanted(): the block is compiled again when it gets hot)
    unsigned ncand;
    addr_t cand_pc[2], cand_target[2];
    struct jit_unit u[JIT_MAX_UNITS];
};

struct fiber_block;
struct tlb;

// Compile-side hooks (fiber_block_compile).
struct jit_units *jit_units_begin(void);   // NULL when the JIT is off
struct jit_step { unsigned size; addr_t ip; unsigned follow_depth; unsigned njump, ninv, ncont; };
static inline struct jit_step jit_step_begin(const struct gen_state *state) {
    return (struct jit_step) {state->size, state->ip, state->b_follow_depth, state->njump, state->ninv, state->ncont};
}
// Edge profile: which way a block's first conditional branch (block->prof_pc)
// went, counted by the run loop while the block ran as gadgets.
void jit_edge_record(struct fiber_block *last, addr_t next);
// Hot now: would the profile have the block compiled differently (gen_cond_end())?
bool jit_block_regen_wanted(struct fiber_block *b);
bool jit_edge_taken_biased(addr_t br_pc);
// gen_cond_end(): may a block go on past a forward conditional branch?
bool jit_cont_enabled(void);
void jit_step_end(struct jit_units *units, const struct jit_step *step,
                  const struct gen_state *state, bool more, struct tlb *tlb);
// A copy of the block an earlier process made of the same code at ip (its
// units in *units), or NULL: decode it. After compiling, keep the block's
// stream for the next process (before jit_block() writes into it).
struct fiber_block *jit_stream_get(addr_t ip, struct tlb *tlb, struct jit_units *units);
void jit_stream_put(const struct fiber_block *block, const struct jit_units *units, unsigned words, unsigned patch);
void jit_block(struct fiber_block *block, struct jit_units *units);
// A block whose translation waits for it to get hot (jit_block() kept its
// units, block->jit_pending) runs as gadgets and is not chained, so every
// entry comes back to the run loop: jit_block_heat_due() counts it, true on the
// ISH_JIT_HOT-th time, and then jit_block_heat() translates it (asbestos lock
// held by the caller).
bool jit_block_heat_due(struct fiber_block *block);
void jit_block_heat(struct fiber_block *block, struct tlb *tlb);

// Per-block state, set up by gen_start().
void jit_block_init(struct fiber_block *block);
// The block is about to be freed (no thread runs it): its translation's slot
// is free for another block. A slot has one owner at a time, so a direct link
// into its translation, made while the owner was the successor, always finds
// the owner there.
void jit_block_free(struct fiber_block *block);
void jit_block_drop(struct fiber_block *block);   // asbestos_free(): the contexts go with the address space
struct asbestos;
// The address space is going away: release its module contexts.
void jit_asbestos_free(struct asbestos *asbestos);

// Block chaining (asbestos lock held): patch / restore the direct branch in
// `from`'s native exit for jump_ip[i]. No-ops for blocks without one.
void jit_link(struct fiber_block *from, int i, struct fiber_block *to);
void jit_unlink(struct fiber_block *from, int i);
// May jump_ip[i] of `from` be chained to `to`? PIC code branches directly to
// the successor it was linked to first (an AOT image: when it was recorded),
// so its slot may only ever hold that. A refused successor is marked in the
// slot instead (jit_chain_refused()): from's native code then enters it the
// generic way, through the block cache, rather than leaving to the run loop.
bool jit_chain_ok(struct fiber_block *from, int i, struct fiber_block *to);
// true: from's native code now enters `to` itself; the caller records the
// relation so that `to` leaving the cache unlinks it (jit_unlink()).
bool jit_chain_refused(struct fiber_block *from, int i, struct fiber_block *to);

// The translator is on (ISH_JIT unset or not 0, and it could map its code region).
bool jit_enabled(void);

// Leave the thread's JIT write mode (if a compile or link entered it) before
// running guest code.
void jit_exec_ready(void);

// [FEAT-261213-04] iOS 26+ with a debugger attached at launch: have it
// prepare the code region now (StikDebug universal protocol), before the
// translator starts. Defined only in iOS builds with the runtime JIT. Call it
// early, with CS_DEBUGGED and P_TRACED set, once.
bool jit_prepare_debugger_region(void);
const char *jit_prepare_note(void);

// -1: the translator has not started yet; 0: it runs without a code region
// (jit_exec_note() says why); 1: it translates into a code region.
int jit_code_region_state(void);
const char *jit_exec_note(void);

// The code region filled up: once no thread runs guest code, every block
// of every address space goes (asbestos.c) and jit_region_reset() starts the
// region and the translation registry over.
bool jit_flush_pending(void);
void jit_region_reset(void);

// Module and file offset of guest address pc in the address space of tlb, the
// same in every process (-1: not in a module), and a module's path: the block
// profiler (ISH_BLOCK_PROF_FILE) counts by these.
int jit_prof_locate(struct tlb *tlb, addr_t pc, uint64_t *off);
void jit_module_path(int mod, char *buf, size_t size);

// Host fault in native code: sync pinned guest registers into cpu_state.
bool jit_is_native(uintptr_t pc);       // whether it is in code made here (or in an image)
bool jit_crash_sync(void *ucontext);   // Apple, Linux: from a signal's ucontext
// The same from the faulting pc and x0..x30 (Windows: a vectored handler's CONTEXT).
bool jit_crash_sync_regs(uintptr_t pc, const uint64_t *x, uint64_t pstate);   // pstate: NZCV, when the ABI keeps the guest flags there
#if ISH_SBA
// fastmem (kernel/sba.h): a host fault of native code in the window's alias.
// true: handled (the page opened, or pc moved to the access's slow path).
bool jit_fastmem_fault(void *ucontext);

#endif

// Poll pages (ISH_JIT_POLL, with fastmem; declared without ISH_SBA too:
// the run loop calls them whenever the arm64 JIT is built, and they do
// nothing while poll_on is off - iOS, which has no fastmem): instead of counting its back edges
// to look for a poke every 1024, native code reads the thread's poll page at
// each of them; cpu_poke() makes the page unreadable (jit_poll_disarm()), the
// read faults, and jit_fastmem_fault() sends it down the edge's slow path to
// the run loop, which makes the page readable again (jit_poll_arm()).
struct cpu_state;
void *jit_poll_alloc(void);
void jit_poll_free(void *page);
void jit_poll_ready(struct cpu_state *cpu);    // before native code runs: it has a page
void jit_poll_disarm(struct cpu_state *cpu);
void jit_poll_arm(struct cpu_state *cpu);

// Guest init is exiting: ISH_JIT_STATS=1 prints counters, ISH_JIT_DUMP=<file>
// writes the code region.
void jit_report(void);

// Human-readable state for /proc/ish/jit (mode, AOT images, hits per module).
size_t jit_describe(char *buf, size_t size);
// Writes to /proc/ish/jit: "off" / "on" stop / resume installing AOT images
// in blocks compiled afterwards (for A/B timing on a device). -1: unknown.
int jit_control(const char *cmd, size_t len);

#endif
#endif
