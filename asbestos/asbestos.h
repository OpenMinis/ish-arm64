#ifndef ASBESTOS_H
#define ASBESTOS_H
#include "misc.h"
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"
#include "util/macopt.h"

#define FIBER_INITIAL_HASH_SIZE (1 << 12)   // a python start makes 24k blocks: two resizes, not five
#define FIBER_CACHE_SIZE (1 << 12)  // 4096 entries
#define FIBER_PAGE_HASH_SIZE (1 << 14)  // ~4-5 blocks per bucket on big programs; invalidation walks a bucket

#ifndef ENGINE_DYNARMIC   // dynarmic/engine.c has its own
struct asbestos {
    // there is one asbestos per address space
    struct mmu *mmu;
    size_t mem_used;
    size_t num_blocks;

    struct list *hash;
    size_t hash_size;

    // list of fiber_blocks that should be freed soon (at the next RCU grace
    // period, if we had such a thing)
    struct list jetsam;

    // A way to look up blocks in a page
    struct {
        struct list blocks[2];
    } *page_hash;

    // Incremented on every block invalidation; used to invalidate persistent
    // per-thread block caches (which may hold pointers to jetsam'd blocks)
    unsigned invalidate_gen;

    // Number of threads currently inside cpu_run_to_interrupt.
    // When 1, we can skip jetsam_lock (no other thread to synchronize with).
    unsigned active_threads;

    // === RCU-like Optimization ===
    // Atomic counter: number of threads currently executing JIT code.
    // Jetsam cleanup waits until this reaches 0 before freeing blocks.
    // This avoids read lock overhead on every JIT enter/exit.
    _Atomic unsigned jit_active_threads;

    // Generation number for jetsam cleanup. Incremented when jetsam list
    // becomes non-empty. Threads check this to know when cleanup is needed.
    _Atomic unsigned jetsam_gen;

    lock_t lock;
    wrlock_t jetsam_lock;
    // guards `hash` (fiber_lookup/fiber_insert/fiber_block_disconnect); taken
    // after `lock` when both are needed. Not hashed by jit_abi() (that is
    // invalidate_gen above).
    _Atomic int hash_spin;

    // Blocks come from here (after invalidate_gen: jit_abi() hashes its offset) (fiber_block_alloc): chunks of a bump allocator,
    // a freed block kept by size class for the next of its size. A process's
    // thousands of blocks are then a few mallocs, and asbestos_free() lets
    // the chunks go whole instead of freeing each one (a fifth of python's
    // exit was free()). Blocks over BLOCK_CLASS_MAX bytes are malloc'd.
    struct block_chunk *block_chunks;
    char *block_cur, *block_end;
    void *block_free[96];       // one free list per size class (BLOCK_CLASSES)
    pthread_mutex_t block_lock;
#ifdef ISH_JIT
    void *jit_ctxs;             // guest-arm64/jit.c: per-module contexts of this address space
#endif
#if defined(ISH_JIT) && ISH_JIT_FLUSH
    // Every asbestos, for a flush of the JIT code region. Last on purpose:
    // jit_abi() hashes offsetof(struct asbestos, invalidate_gen), and a field
    // that only a runtime-JIT build has would move it, giving that build
    // another abi than the AOT-only one, so every AOT image recorded for one
    // was rejected by the other (OpenMinis#675: the sideload *-jit IPAs ran
    // gadgets only). Nothing hashed may follow a build-dependent field.
    struct list all_link;
#endif
};
#endif

// this is roughly the average number of instructions in a basic block according to anonymous sources
// times 4, roughly the average number of gadgets/parameters in an instruction, according to anonymous sources
#define FIBER_BLOCK_INITIAL_CAPACITY 16

// Chained exits (jump_ip slots) a block may have. The arm64 JIT lets a block
// go on past a forward conditional branch (guest-arm64/gen.c gen_cond_end()),
// so it may end with the slots of three branches; the gadgets alone use two.
#if defined(ISH_JIT) && defined(GUEST_ARM64)
#define FIBER_LINKS 6
#else
#define FIBER_LINKS 2
#endif

struct fiber_block {
    // (Fields the gadgets and native code reach from `code` with a 9-bit
    // offset -- addr, is_jetsam, native_entry, jit_ctx -- stay in the last
    // 256 bytes: the lists and link bookkeeping come first.)
    size_t used;
    // original values of *jump_ip[]
    uintptr_t old_jump_ip[FIBER_LINKS];
    // blocks that jump to this block
    struct list jumps_from[FIBER_LINKS];
    // hashtable bucket links
    struct list chain;
    // list of blocks in a page
    struct list page[2];
    // links for jumps_from
    struct list jumps_from_links[FIBER_LINKS];
    // links for free list
    struct list jetsam;
#ifdef ISH_JIT
    // Native code (guest-arm64/jit.c). native_link[i]: the patchable
    // instruction in the native exit for jump_ip[i] (nop, or a direct branch
    // into the chained successor); native_link_orig[i]: what a link replaced.
    uint32_t *native_link[FIBER_LINKS];
    uint32_t native_link_orig[FIBER_LINKS];
    uint32_t *native_loop;      // self-loop block: head of the promoted loop body
    void *jit_pending;          // units kept until the block has run ISH_JIT_HOT times (jit_heat), or NULL
    addr_t prof_pc, prof_target; // its first conditional branch and where it goes (0: none): the run
                                 // loop counts which way it went while the block ran as gadgets (jit_edge_record)
#endif

    addr_t addr;
    addr_t end_addr;
    // pointers to the ip values in the last gadget
    uintptr_t *jump_ip[FIBER_LINKS];
    bool is_jetsam;
#ifdef ISH_JIT
    // How gen_step() generated it, to do that again (gen_again()): GEN_UNITS,
    // and bit k: it went on with the taken side of the k-th branch it passed.
    uint8_t gen_how;
#define GEN_UNITS 0x80
    // times the run loop entered it while jit_pending (in is_jetsam's padding).
    // AOT images count here too, at the offset they were generated with.
    uint16_t jit_heat;
#endif
    // Its size class in its asbestos's chunks (fiber_block_alloc), 0 when
    // malloc'd. In the padding that is left, on purpose: the fields above and
    // below are where native code, AOT images included, expects them.
    uint16_t home_class;
#ifdef ISH_JIT
    uintptr_t native_entry;     // hot entry of the native code at code[0], 0 if none
    void *jit_ctx;              // PIC: module context the native code runs with (x29)
    unsigned jit_idx;           // PIC: its translation's slot in that context
#endif
#ifdef ISH_XJIT
    void *xjit_code;            // native runs of this block (guest-x86/xjit.c)
    void *xjit_data;            // what they write (guest-x86_64/xlat.c), or NULL
    uintptr_t xjit_entry;       // translation of code[0], or 0
    uint8_t *xjit_link[2];      // rel32 of the native exit through jump_ip[i], or NULL
    uintptr_t xjit_link_orig[2]; // where it points while unchained
    void *xjit_stub;            // counting entry while it runs as gadgets, or NULL
    uint8_t *xjit_counter;      // its count (data region)
    void *xjit_faults;          // where its accesses' faults go (xlat.c FASTMEM), or NULL
    uintptr_t xjit_gadget0;     // the gadget code[0] held before the stub
#endif

    uintptr_t code[];
};

// High-bit tracing: detect emulation bugs that leave bits 32+ dirty in guest regs
extern volatile bool g_trace_highbits;

// Create a new asbestos
struct asbestos *asbestos_new(struct mmu *mmu);
void asbestos_free(struct asbestos *asbestos);

// Memory for a block of size bytes from asbestos's chunks (malloc when NULL
// or too big), the same again longer, and back. The thread's current one for
// the generator, which allocates without being told whose block it makes.
struct fiber_block *fiber_block_alloc(struct asbestos *asbestos, size_t size);
struct fiber_block *fiber_block_realloc(struct fiber_block *block, size_t old_size, size_t new_size);
void fiber_block_release(struct fiber_block *block);
struct asbestos *fiber_block_home(struct fiber_block *block);
extern __thread struct asbestos *fiber_block_arena;
// Other memory that lives as long as a block: from the same chunks.
void *asbestos_mem_alloc(struct asbestos *asbestos, size_t size);
void asbestos_mem_free(void *p);
void asbestos_mem_drop(void *p);   // at asbestos_free: the chunks take the rest

// Invalidate all fiber blocks in pages start (inclusive) to end (exclusive).
// Locks the asbestos. Should only be called by memory.c in conjunction with
// mem_changed.
void asbestos_invalidate_range(struct asbestos *asbestos, page_t start, page_t end);
void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
void asbestos_invalidate_all(struct asbestos *asbestos);

#ifdef ENGINE_DYNARMIC
// The mappings of these pages changed; pages 0 means any may have.
void asbestos_mapping_changed(struct asbestos *asbestos, page_t start, pages_t pages);
// Pages that held nothing hold something now.
void asbestos_pages_mapped(struct asbestos *asbestos, page_t start, pages_t pages);
// Before the whole address space is unmapped for good.
void asbestos_detach_threads(struct asbestos *asbestos);
#endif

#endif
