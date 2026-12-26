#ifndef EMU_CPU_MEM_H
#define EMU_CPU_MEM_H

#include "misc.h"
#include "util/macopt.h"
#ifdef GUEST_64BIT
#include "util/list.h"
#include "util/sync.h"
#endif

// Page number type: bits of address above PAGE_BITS
#ifdef GUEST_64BIT
// ARM64: 48-bit address space → 36-bit page numbers
typedef uint64_t page_t;
typedef uint64_t pages_t;
#define BAD_PAGE 0x1000000000ULL  // Invalid page marker (beyond 36-bit page range)
#define MEM_PAGES BAD_PAGE        // Upper bound for iteration (not allocated as array)
#else
// x86: 32-bit address space → 20-bit page numbers
typedef dword_t page_t;
typedef dword_t pages_t;
#define BAD_PAGE 0x100000       // Invalid page marker (beyond 20-bit page range)
#define MEM_PAGES (1 << 20)     // 4GB address space (page numbers 0 to 0xFFFFF)
#endif

#ifndef __KERNEL__
#define PAGE_BITS 12
#undef PAGE_SIZE // defined in system headers somewhere
#define PAGE_SIZE (1 << PAGE_BITS)
#define PAGE(addr) ((addr) >> PAGE_BITS)
#define PGOFFSET(addr) ((addr) & (PAGE_SIZE - 1))
// bytes MUST be unsigned if you would like this to overflow to zero
#define PAGE_ROUND_UP(bytes) (PAGE((bytes) + PAGE_SIZE - 1))
#endif

struct mmu {
    struct mmu_ops *ops;
    struct asbestos *asbestos;
    uint64_t changes;
#ifdef GUEST_X86_64
    // The guest window (kernel/memory.c FASTMEM): guest address a below 4 GB
    // is host address fm_base + a, for the pages placed there. NULL: none.
    char *fm_base;
    // how long it has run without one (ticks of the run loop), and whether
    // it should get one now (mem_window_migrate())
    unsigned fm_ticks;
    bool fm_want;
    // the hypervisor VM running it (asbestos/guest-x86_64/vm.c), if any
    void *vm;
    // window pages unmapped but kept, to be zeroed and used again
    // (kernel/memory.c fm_recycle): a bit each, and how many
    uint64_t *fm_recycled;
    unsigned fm_recycled_pages;
#endif
#ifdef GUEST_64BIT
    // The TLBs of the threads running guest code in this address space
    // (tlb_attach()); a change to the mappings marks them stale.
    lock_t tlbs_lock;
    struct list tlbs;
#if ISH_OPT
    // Shadow-backed address space (kernel/sba.h), NULL when off: guest
    // address A at sba_base + A where sba_map[A >> 12] allows it.
    char *sba_base;
    uint8_t *sba_map;
    char *sba_xbase;   // fastmem: the alias of the window (sba_region), NULL if off
    // What the last changes changed: change number `gen` (mmu->changes after
    // it) touched pages [start, start + pages) -- ~0 pages: anything. A TLB
    // catching up with a few changes drops just those pages (tlb_sync()).
#define MMU_LOG 64
    struct mmu_change {
        uint64_t gen;   // __atomic_* accessed
        uint64_t start, pages;
    } log[MMU_LOG];
#endif
    int tlbs_spin;   // mmu_tlbs_lock(); tlbs_lock above is no longer used
#endif
};

#ifdef GUEST_64BIT
#include <sched.h>
// The list of TLBs attached to this address space (tlb_attach(),
// mmu_tlbs_stale(), the pokes). Its critical sections are a list operation
// or a walk of a dozen entries, and every syscall's entry and exit took the
// lock once each: as a pthread mutex, contention put threads to sleep in the
// kernel, and half of the mutex waits of a 12-thread typst compile were
// here. A spin lock keeps them on the CPU for the few ns it takes.
static inline void mmu_tlbs_lock(struct mmu *mmu) {
    while (__atomic_exchange_n(&mmu->tlbs_spin, 1, __ATOMIC_ACQUIRE)) {
        unsigned spins = 0;
        while (__atomic_load_n(&mmu->tlbs_spin, __ATOMIC_RELAXED)) {
            if (++spins >= 2000) {
                sched_yield();
                spins = 0;
            } else {
#if defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
                __asm__ volatile("pause" ::: "memory");
#endif
            }
        }
    }
}
static inline void mmu_tlbs_unlock(struct mmu *mmu) {
    __atomic_store_n(&mmu->tlbs_spin, 0, __ATOMIC_RELEASE);
}
#endif
#if defined(GUEST_ARM64) && ISH_OPT
void sba_populate(struct mmu *mmu, addr_t addr);
#endif

#define MEM_READ 0
#define MEM_WRITE 1
#define MEM_WRITE_PTRACE 2

struct mmu_ops {
    // type is MEM_READ or MEM_WRITE
    void *(*translate)(struct mmu *mmu, addr_t addr, int type);
    // Like translate(MEM_WRITE) but returns NULL instead of triggering CoW/GROWSDOWN.
    // Used by TLB to speculatively populate write permission on read miss.
    void *(*translate_write_nofault)(struct mmu *mmu, addr_t addr);
};

static inline void *mmu_translate(struct mmu *mmu, addr_t addr, int type) {
    return mmu->ops->translate(mmu, addr, type);
}

#endif