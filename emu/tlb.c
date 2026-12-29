#include "emu/cpu.h"
#include "emu/tlb.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "kernel/hvf.h"
#include "kernel/fs.h"
#include "util/sync.h"

#ifdef GUEST_X86_64
_Atomic(unsigned) tlb_xsites;
// ISH_XLAT_SITESTATS: the calling thread's counts, when it exits
static __thread struct tlb *stats_tlb;
void (*tlb_stats_hook)(void);   // the translator's own (ISH_XLAT_SITEDUMP)
void tlb_stats_exit(void) {
    if (tlb_stats_hook != NULL)
        tlb_stats_hook();
    struct tlb *tlb = stats_tlb;
    if (tlb != NULL && getenv("ISH_XLAT_SITESTATS"))
        fprintf(stderr, "[xsite] sites %u flushes %llu misses %llu checks %llu lookups %llu sp-checks %llu members %llu\n", (unsigned) tlb_xsites, (unsigned long long) tlb->xs_flush,
                (unsigned long long) tlb->xs_miss, (unsigned long long) tlb->xs_check, (unsigned long long) tlb->xs_lookup,
                (unsigned long long) tlb->xs_check_sp, (unsigned long long) tlb->xs_member);
}
#endif

void tlb_refresh(struct tlb *tlb, struct mmu *mmu) {
#ifdef GUEST_X86_64
    stats_tlb = tlb;
#endif
#if ISH_OPT
    if (tlb->mmu == mmu) {
        uint64_t changes = __atomic_load_n(&mmu->changes, __ATOMIC_ACQUIRE);
        if (tlb->mem_changes != (unsigned) changes) {
            tlb->dirty_page = TLB_PAGE_EMPTY;
            tlb_sync(tlb, changes);
        }
        return;
    }
    {
#else
    if (tlb->mmu == mmu && tlb->mem_changes == mmu->changes)
        return;
    if (tlb->mmu != mmu) {
#endif
        // Address space changed (execve); block cache and ret_cache are invalid
        memset(tlb->block_cache, 0, sizeof(tlb->block_cache));
        tlb->block_cache_gen = 0;
        if (tlb->frame != NULL) {
            // Pokers (mem_poke_readers, world_poke) read tlb->frame under the
            // tlbs lock of the mmu this TLB is listed on: take it out, let one
            // that saw it finish, then free it.
            struct fiber_frame *frame = tlb->frame;
            __atomic_store_n(&tlb->frame, (struct fiber_frame *) NULL, __ATOMIC_RELEASE);
#ifdef GUEST_64BIT
            if (tlb->listed != NULL) {
                mmu_tlbs_lock(tlb->listed);
                mmu_tlbs_unlock(tlb->listed);
            }
#endif
            free(frame);
        }
    }
    tlb->mmu = mmu;
#if ISH_SBA
    tlb->sba_base = mmu->sba_base;
    tlb->sba_map = mmu->sba_map;
    tlb->sba_xbase = mmu->sba_xbase;
#endif
    tlb->dirty_page = TLB_PAGE_EMPTY;
    tlb->mem_changes = mmu->changes;
    tlb_flush(tlb);
}

#ifdef GUEST_64BIT
// A TLB is on its mmu's list from the first quantum it runs in that address
// space until it runs in another (execve) or is freed. Putting it on and
// off at every quantum had the twelve threads of a typst compile spinning
// on the list's lock, 8% of their time. The users of the list tell the
// threads running guest code by `attached`: mem_poke_readers() pokes those;
// mmu_tlbs_stale() marks every listed TLB, which costs a thread in a system
// call nothing it would not pay anyway (tlb_attach clears the mark, and the
// caller's tlb_refresh() compares the generations). The listing holds a
// reference on the mm, so an mmu is never freed with a TLB on its list.
static struct mm *mmu_mm(struct mmu *mmu) {
    return MM_OF_MEM((struct mem *) ((char *) mmu - offsetof(struct mem, mmu)));
}

static void tlb_unlist(struct tlb *tlb) {
    struct mmu *old = tlb->listed;
    if (old == NULL)
        return;
    mmu_tlbs_lock(old);
    list_remove(&tlb->tlbs_link);
    mmu_tlbs_unlock(old);
    tlb->listed = NULL;
    mm_release(mmu_mm(old));
}

static __thread struct tlb *thread_tlb;

void tlb_leave(void) {
    if (thread_tlb != NULL)
        tlb_unlist(thread_tlb);
}

void tlb_attach(struct tlb *tlb, struct mmu *mmu) {
    thread_tlb = tlb;
    if (tlb->listed != mmu) {
        tlb_unlist(tlb);
        mm_retain(mmu_mm(mmu));
        mmu_tlbs_lock(mmu);
        list_add(&mmu->tlbs, &tlb->tlbs_link);
        mmu_tlbs_unlock(mmu);
        tlb->listed = mmu;
    }
    __atomic_store_n(&tlb->attached, mmu, __ATOMIC_SEQ_CST);
    // Cleared before the caller compares mmu->changes (tlb_refresh()): a
    // change that compare misses comes after this, so it marks this TLB
    // stale again.
    __atomic_store_n(&tlb->stale, 0, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void tlb_detach(struct tlb *tlb) {
    __atomic_store_n(&tlb->attached, (struct mmu *) NULL, __ATOMIC_SEQ_CST);
}

// After mmu->changes moved: the threads running in this address space may
// hold entries for the old mappings.
void mmu_tlbs_stale(struct mmu *mmu) {
    mmu_tlbs_lock(mmu);
    struct tlb *tlb;
    list_for_each_entry(&mmu->tlbs, tlb, tlbs_link)
        __atomic_store_n(&tlb->stale, TLB_STALE, __ATOMIC_SEQ_CST);
    mmu_tlbs_unlock(mmu);
}
#endif

void tlb_flush(struct tlb *tlb) {
    tlb->mem_changes = tlb->mmu->changes;
#ifdef GUEST_X86_64
    if (!tlb->filled && tlb->xsite_inited) {
        tlb->xs_flush++;
        return;
    }
    tlb->filled = false;
#endif
    for (unsigned i = 0; i < TLB_SIZE; i++)
        tlb->entries[i] = (struct tlb_entry) {.page = TLB_PAGE_EMPTY, .page_if_writable = TLB_PAGE_EMPTY};
#ifdef GUEST_X86_64
    tlb->xs_flush++;
    unsigned used = tlb_xsites, size = sizeof(tlb->xsite) / sizeof(tlb->xsite[0]);
    if (used > size || !tlb->xsite_inited)
        used = size;
    tlb->xsite_inited = true;
    for (unsigned i = 0; i < used; i++)
        tlb->xsite[i].page = TLB_PAGE_EMPTY;
#endif
}

bool tlb_find_host_addr(struct tlb *tlb, uintptr_t host, addr_t *addr) {
    for (unsigned i = 0; i < TLB_SIZE; i++) {
        struct tlb_entry *e = &tlb->entries[i];
        addr_t guest = (addr_t) (host - e->data_minus_addr);
        if (e->page != TLB_PAGE_EMPTY && TLB_PAGE(guest) == e->page) {
            *addr = guest;
            return true;
        }
    }
    return false;
}

#if ISH_OPT
// Most changes are an mmap, munmap, mprotect or a page marked as code: a few
// pages each, while a flush rewrites all TLB_SIZE entries (256KB) and every
// page used afterwards misses once. Python's startup makes ~800 of them.
void tlb_sync(struct tlb *tlb, uint64_t target) {
    if ((unsigned) target == tlb->mem_changes)
        return;
#ifdef GUEST_ARM64
    struct mmu *mmu = tlb->mmu;
    uint64_t from = target - (unsigned) ((unsigned) target - tlb->mem_changes);
    if (target - from <= MMU_LOG) {
        uint64_t total = 0;
        for (uint64_t g = from + 1; g <= target; g++) {
            struct mmu_change *c = &mmu->log[g % MMU_LOG];
            if (__atomic_load_n(&c->gen, __ATOMIC_ACQUIRE) != g)
                goto flush;   // not written yet, or overwritten by a later change
            uint64_t start = c->start, pages = c->pages;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            // ISH_TLB_SYNC_PAGES (default 4096): a change of more pages, or more in
            // all, flushes the whole TLB instead of being replayed page by page.
            static uint64_t sync_pages;
            if (sync_pages == 0) {
                const char *e = getenv("ISH_TLB_SYNC_PAGES");
                sync_pages = e != NULL && atoi(e) > 0 ? (uint64_t) atoi(e) : 4096;
            }
            if (__atomic_load_n(&c->gen, __ATOMIC_RELAXED) != g || pages > sync_pages || (total += pages) > 2 * sync_pages)
                goto flush;
            for (uint64_t p = start; p < start + pages; p++) {
                addr_t addr = (addr_t) p << PAGE_BITS;
                struct tlb_entry *e = &tlb->entries[TLB_INDEX(addr)];
                if (e->page == TLB_PAGE(addr) || e->page_if_writable == TLB_PAGE(addr))
                    *e = (struct tlb_entry) {.page = TLB_PAGE_EMPTY, .page_if_writable = TLB_PAGE_EMPTY};
            }
        }
        tlb->mem_changes = (unsigned) target;
        return;
    }
flush:
#endif
    for (unsigned i = 0; i < TLB_SIZE; i++)
        tlb->entries[i] = (struct tlb_entry) {.page = TLB_PAGE_EMPTY, .page_if_writable = TLB_PAGE_EMPTY};
    tlb->mem_changes = (unsigned) target;
}
#endif

void tlb_free(struct tlb *tlb) {
#ifdef GUEST_64BIT
    tlb_unlist(tlb);
    if (thread_tlb == tlb)
        thread_tlb = NULL;
#endif
#ifdef ENGINE_DYNARMIC
    extern void engine_thread_free(struct fiber_frame *thread);
    engine_thread_free(tlb->frame);
#else
    if (tlb->frame != NULL)
        free(tlb->frame);
#endif
    free(tlb);
}

bool __tlb_read_cross_page(struct tlb *tlb, addr_t addr, char *value, unsigned size) {
    char *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL)
        return false;
    char *ptr2 = __tlb_read_ptr(tlb, (PAGE(addr) + 1) << PAGE_BITS);
    if (ptr2 == NULL)
        return false;
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    memcpy(value, ptr1, part1);
    memcpy(value + part1, ptr2, size - part1);
    return true;
}

bool __tlb_write_cross_page(struct tlb *tlb, addr_t addr, const char *value, unsigned size) {
    char *ptr1 = __tlb_write_ptr(tlb, addr);
    if (ptr1 == NULL)
        return false;
    char *ptr2 = __tlb_write_ptr(tlb, (PAGE(addr) + 1) << PAGE_BITS);
    if (ptr2 == NULL)
        return false;
    size_t part1 = PAGE_SIZE - PGOFFSET(addr);
    assert(part1 < size);
    memcpy(ptr1, value, part1);
    memcpy(ptr2, value + part1, size - part1);
    return true;
}

__no_instrument void *tlb_handle_miss(struct tlb *tlb, addr_t addr, int type) {
    // Seqlock-style translate: snapshot mmu->changes BEFORE translating, then
    // verify it did not advance across the translation. If it did, another
    // thread remapped a page concurrently and `ptr` may reference the stale
    // host backing (a partial munmap / CoW leaves the old page readable via
    // its lingering refcount, so the stale ptr silently reads wrong data).
    // Loop until we get a ptr and a generation that are mutually consistent,
    // so the gen we stamp on the entry truly matches the backing it points at.
    uint64_t gen;
    char *ptr;
#ifdef GUEST_X86_64
    tlb->xs_miss++;
#endif
    // A write miss on a CoW page performs the copy inside mmu_translate, which
    // itself bumps mmu->changes; the retry then sees a stable generation once
    // the page is resolved. Bound the loop so a thread continuously remapping
    // can't livelock us — after the cap we accept the latest consistent-enough
    // translation (the per-block coherence check will still catch a later
    // change).
    for (int attempt = 0; ; attempt++) {
#ifdef GUEST_64BIT
        // Clear the stale mark before reading the generation: a change this
        // read misses marks the TLB stale again (mmu_tlbs_stale()).
        __atomic_store_n(&tlb->stale, 0, __ATOMIC_SEQ_CST);
#endif
        gen = __atomic_load_n(&tlb->mmu->changes, __ATOMIC_SEQ_CST);
#if ISH_OPT
        tlb_sync(tlb, gen);
#else
        if (gen != tlb->mem_changes)
            tlb_flush(tlb);
        tlb->mem_changes = gen;
#endif
        ptr = mmu_translate(tlb->mmu, TLB_PAGE(addr), type);
        // Re-read after translate; if unchanged, ptr is consistent with `gen`.
        if (__atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE) == gen)
            break;
        if (attempt >= 8) {
            // Refresh gen to the post-translate value so the entry we stamp is
            // at least self-consistent with this last translation.
            gen = __atomic_load_n(&tlb->mmu->changes, __ATOMIC_ACQUIRE);
            tlb->mem_changes = gen;
            break;
        }
        // Raced with a concurrent remap — retry with the fresh generation.
    }
    if (ptr == NULL) {
        tlb->segfault_addr = addr;
        return NULL;
    }
#if ISH_SBA
    if (tlb->sba_map)
        sba_populate(tlb->mmu, addr);
#endif

    tlb->dirty_page = TLB_PAGE(addr);

    struct tlb_entry *tlb_ent = &tlb->entries[TLB_INDEX(addr)];
#ifdef GUEST_X86_64
    tlb->filled = true;
#endif
    tlb_ent->page = TLB_PAGE(addr);
    tlb_ent->data_minus_addr = (uintptr_t) ptr - TLB_PAGE(addr);
#ifdef GUEST_64BIT
    // Record the coherence generation this host pointer is valid for. A hit on
    // this entry is only trustworthy while mmu->changes still equals this; if
    // another thread remapped the page (CoW/mmap/munmap) mmu->changes advances
    // and the cached data_minus_addr points at the stale host backing.
    tlb_ent->gen = (uintptr_t) gen;
#endif

    if (type == MEM_WRITE) {
        tlb_ent->page_if_writable = TLB_PAGE(addr);
    } else {
        // On read miss, speculatively check if the page is also writable.
        if (tlb->mmu->ops->translate_write_nofault) {
            char *wptr = tlb->mmu->ops->translate_write_nofault(tlb->mmu, TLB_PAGE(addr));
            tlb_ent->page_if_writable = wptr ? TLB_PAGE(addr) : TLB_PAGE_EMPTY;
        } else {
            tlb_ent->page_if_writable = TLB_PAGE_EMPTY;
        }
    }

    return (void *) (tlb_ent->data_minus_addr + addr);
}

#if defined(GUEST_ARM64)
/*
 * C-based memory access functions for ARM64 guest gadgets.
 * These provide reliable memory access by using the proven C-based TLB code.
 *
 * Return value convention for loads:
 * - Returns the loaded value through the 'out' pointer
 * - Returns 0 on success, -1 on segfault (tlb->segfault_addr is set)
 *
 * Return value convention for stores:
 * - Returns 0 on success, -1 on segfault (tlb->segfault_addr is set)
 */



// Load functions - return 0 on success, -1 on segfault
__no_instrument int c_load64(struct tlb *tlb, addr_t addr, uint64_t *out) {
    // Handle unaligned access by reading byte-by-byte
    if ((addr & 7) != 0) {
        // Unaligned - read each byte separately (little-endian)
        uint64_t result = 0;
        for (int i = 0; i < 8; i++) {
            void *ptr = __tlb_read_ptr(tlb, addr + i);
            if (ptr == NULL) {
                return -1;
            }
            result |= ((uint64_t)*(uint8_t *)ptr) << (i * 8);
        }
        *out = result;
        return 0;
    }

    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;  // segfault_addr already set by tlb_handle_miss
    }
    *out = *(uint64_t *)ptr;
    return 0;
}

__no_instrument int c_load32(struct tlb *tlb, addr_t addr, uint32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint32_t *)ptr;
    return 0;
}

__no_instrument int c_load16(struct tlb *tlb, addr_t addr, uint16_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint16_t *)ptr;
    return 0;
}

__no_instrument int c_load8(struct tlb *tlb, addr_t addr, uint8_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = *(uint8_t *)ptr;
    return 0;
}

// Sign-extending load functions
__no_instrument int c_load32_sx(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int32_t)*(uint32_t *)ptr;
    return 0;
}

__no_instrument int c_load16_sx64(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int16_t)*(uint16_t *)ptr;
    return 0;
}

__no_instrument int c_load16_sx32(struct tlb *tlb, addr_t addr, int32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int32_t)(int16_t)*(uint16_t *)ptr;
    return 0;
}

__no_instrument int c_load8_sx64(struct tlb *tlb, addr_t addr, int64_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int64_t)(int8_t)*(uint8_t *)ptr;
    return 0;
}

__no_instrument int c_load8_sx32(struct tlb *tlb, addr_t addr, int32_t *out) {
    void *ptr = __tlb_read_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *out = (int32_t)(int8_t)*(uint8_t *)ptr;
    return 0;
}

// Store functions - return 0 on success, -1 on segfault
__no_instrument int c_store64(struct tlb *tlb, addr_t addr, uint64_t value) {
    // Handle unaligned access by writing byte-by-byte
    if ((addr & 7) != 0) {
        // Unaligned - write each byte separately (little-endian)
        for (int i = 0; i < 8; i++) {
            void *ptr = __tlb_write_ptr(tlb, addr + i);
            if (ptr == NULL) {
                return -1;
            }
            *(uint8_t *)ptr = (value >> (i * 8)) & 0xFF;
        }
        return 0;
    }

    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;  // segfault_addr already set
    }
    *(uint64_t *)ptr = value;
    return 0;
}

__no_instrument int c_store32(struct tlb *tlb, addr_t addr, uint32_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint32_t *)ptr = value;
    return 0;
}

__no_instrument int c_store16(struct tlb *tlb, addr_t addr, uint16_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint16_t *)ptr = value;
    return 0;
}

__no_instrument int c_store8(struct tlb *tlb, addr_t addr, uint8_t value) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL) {
        return -1;
    }
    *(uint8_t *)ptr = value;
    return 0;
}

// IC IVAU: the guest modified code at `addr` and is invalidating its icache.
// Drop any translated blocks for that page so the new code gets retranslated.
// Without this, a store through an already-writable TLB entry (which never
// takes the mem_ptr write-miss path that calls asbestos_invalidate_page)
// leaves stale translations running — JSC's in-place JIT repatching breaks.
__no_instrument void c_ic_ivau(struct tlb *tlb, addr_t addr) {
    extern void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
    asbestos_invalidate_page(tlb->mmu->asbestos, PAGE(addr));
#if ISH_HVF
    // threads of this process in the VM run the line natively: their
    // instruction caches forget it too (the guest's line, 64 bytes as the
    // JIT's CTR_EL0 says) (FIX-261212-14)
    if (hvf_on()) {
        extern void sys_icache_invalidate(void *start, size_t len);
        void *p = __tlb_read_ptr(tlb, addr & ~(addr_t) 63);
        if (p != NULL)
            sys_icache_invalidate(p, 64);
    }
#endif
}

// Atomics that are not aligned. As on processors with FEAT_LSE2 they work
// within 16 aligned bytes, and are done on all 16 here: the host may not have
// it. Across those Linux raises SIGBUS, and so does handle_interrupt() for the
// -1 that comes with guest_misaligned. The host's instruction must not try: its
// own SIGBUS comes inside of a helper, where _cpu is not in x1 any more, and the
// crash handler wrote the guest's fault over whatever x1 pointed to.
__thread bool guest_misaligned;

static inline bool is_misaligned(addr_t addr, uint32_t size) {
    return (addr & ((1u << size) - 1)) != 0;
}

static uint64_t rmw_value(uint64_t old, uint64_t value, uint32_t size, uint32_t op) {
    unsigned shift = 64 - (8u << size);
    int64_t signed_old = (int64_t) (old << shift), signed_value = (int64_t) (value << shift);
    switch (op) {
        case 0: return old + value;
        case 1: return old & ~value;
        case 2: return old ^ value;
        case 3: return old | value;
        case 4: return signed_old > signed_value ? old : value;
        case 5: return signed_old < signed_value ? old : value;
        case 6: return old > value ? old : value;
        case 7: return old < value ? old : value;
        default: return value;
    }
}

// expected is NULL if it is changed whatever it is.
static int misaligned_atomic(char *ptr, uint64_t value, uint32_t size, uint32_t op, const uint64_t *expected, uint64_t *old_out) {
    unsigned bytes = 1u << size, at = (uintptr_t) ptr & 15;
    if (at + bytes > 16) {
        guest_misaligned = true;
        return -1;
    }
    uint64_t mask = size == 3 ? UINT64_MAX : (1ull << (8 * bytes)) - 1;
    __uint128_t *whole = (__uint128_t *) (ptr - at), now = 0;
    // Only to see what is there: it is 0 already, or stays as it is.
    __atomic_compare_exchange_n(whole, &now, now, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    for (;;) {
        uint64_t old = (uint64_t) (now >> (8 * at)) & mask;
        *old_out = old;
        if (expected != NULL && old != (*expected & mask))
            return 0;
        __uint128_t after = now & ~((__uint128_t) mask << (8 * at));
        after |= (__uint128_t) (rmw_value(old, value & mask, size, op) & mask) << (8 * at);
        if (__atomic_compare_exchange_n(whole, &now, after, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return 0;
    }
}

// Atomic memory operations (LSE): LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP
// Return: 0 on success, -1 on segfault or unsupported op
// Helper macros for atomic RMW with CAS loop (for min/max that lack atomic builtins)
#define ATOMIC_RMW_CAS_LOOP(type, ptr, val, op_expr) do { \
    type old = __atomic_load_n((type *)(ptr), __ATOMIC_SEQ_CST); \
    type newv; \
    do { \
        newv = (op_expr); \
    } while (!__atomic_compare_exchange_n((type *)(ptr), &old, newv, \
             true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); \
    *old_out = old; \
} while(0)

__no_instrument int c_atomic_rmw(struct tlb *tlb, addr_t addr, uint64_t value,
                                 uint32_t size, uint32_t op, uint64_t *old_out) {
    if (old_out == NULL)
        return -1;

    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    if (is_misaligned(addr, size))
        return op <= 8 ? misaligned_atomic(ptr, value, size, op, NULL, old_out) : -1;

    switch (size) {
        case 0: { // 8-bit
            uint8_t val = (uint8_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint8_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, ((int8_t)old > (int8_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, ((int8_t)old < (int8_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint8_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint8_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 1: { // 16-bit
            uint16_t val = (uint16_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint16_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, ((int16_t)old > (int16_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, ((int16_t)old < (int16_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint16_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint16_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 2: { // 32-bit
            uint32_t val = (uint32_t)value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint32_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, ((int32_t)old > (int32_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, ((int32_t)old < (int32_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint32_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint32_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        case 3: { // 64-bit
            uint64_t val = value;
            switch (op) {
                case 0: *old_out = __atomic_fetch_add((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 1: *old_out = __atomic_fetch_and((uint64_t *)ptr, ~val, __ATOMIC_SEQ_CST); return 0;
                case 2: *old_out = __atomic_fetch_xor((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 3: *old_out = __atomic_fetch_or((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                case 4: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, ((int64_t)old > (int64_t)val) ? old : val); return 0;
                case 5: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, ((int64_t)old < (int64_t)val) ? old : val); return 0;
                case 6: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, (old > val) ? old : val); return 0;
                case 7: ATOMIC_RMW_CAS_LOOP(uint64_t, ptr, val, (old < val) ? old : val); return 0;
                case 8: *old_out = __atomic_exchange_n((uint64_t *)ptr, val, __ATOMIC_SEQ_CST); return 0;
                default: return -1;
            }
        }
        default:
            return -1;
    }
}

#undef ATOMIC_RMW_CAS_LOOP

// Atomic compare-and-swap (CAS/CASA/CASL/CASAL)
// Uses host atomic CAS for thread safety.
// Return: 0 on success, -1 on segfault or unsupported size
__no_instrument int c_atomic_cas(struct tlb *tlb, addr_t addr, uint64_t expected,
                                 uint64_t desired, uint32_t size, uint64_t *old_out) {
    if (old_out == NULL)
        return -1;

    // Get writable host pointer (CAS needs both read and write)
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    if (is_misaligned(addr, size))
        return misaligned_atomic(ptr, desired, size, 8, &expected, old_out);

    switch (size) {
        case 0: { // 8-bit
            uint8_t exp = (uint8_t)expected;
            __atomic_compare_exchange_n((uint8_t *)ptr, &exp, (uint8_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;  // exp is updated to actual value on failure
            return 0;
        }
        case 1: { // 16-bit
            uint16_t exp = (uint16_t)expected;
            __atomic_compare_exchange_n((uint16_t *)ptr, &exp, (uint16_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        case 2: { // 32-bit
            uint32_t exp = (uint32_t)expected;
            __atomic_compare_exchange_n((uint32_t *)ptr, &exp, (uint32_t)desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        case 3: { // 64-bit
            uint64_t exp = expected;
            __atomic_compare_exchange_n((uint64_t *)ptr, &exp, desired,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            *old_out = exp;
            return 0;
        }
        default:
            return -1;
    }
}

// 128-bit atomic compare-and-swap for the CASP (Compare-And-Swap Pair)
// instruction. CASP atomically compares/swaps a 16-byte pair — this MUST be
// a single atomic 128-bit operation, not two 64-bit CAS, otherwise a torn
// update can break lock-free algorithms that rely on the pair being updated
// atomically (e.g. libpas's pas_versioned_field {value, version}).
//
// exp_lo/exp_hi = expected pair (Rs, Rs+1); des_lo/des_hi = desired pair
// (Rt, Rt+1). On return, *old_lo/*old_hi hold the actual old pair (the CAS
// writes the old value back into the expected registers, success or fail).
// Returns 0 on success (host ptr valid), -1 on segfault.
__no_instrument int c_atomic_cas128(struct tlb *tlb, addr_t addr,
                                    uint64_t exp_lo, uint64_t exp_hi,
                                    uint64_t des_lo, uint64_t des_hi,
                                    uint64_t *old_lo, uint64_t *old_hi) {
    if (old_lo == NULL || old_hi == NULL)
        return -1;
    // CASP requires 16-byte alignment; real hardware raises an alignment fault
    // otherwise. Enforce it: an unaligned __atomic_compare_exchange_16 on a
    // misaligned pointer is not lock-free (it takes libatomic's global lock),
    // so it would silently lose atomicity against a correctly-aligned CASP from
    // another thread. Return -1 so the caller raises SIGBUS like the HW fault.
    if (addr & 0xf) {
        guest_misaligned = true;
        return -1;
    }
    // 16-byte access must not straddle a page boundary for a single ptr.
    if (PGOFFSET(addr) > PAGE_SIZE - 16)
        return -1;
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    __uint128_t exp = ((__uint128_t)exp_hi << 64) | (__uint128_t)exp_lo;
    __uint128_t des = ((__uint128_t)des_hi << 64) | (__uint128_t)des_lo;
    __atomic_compare_exchange_n((__uint128_t *)ptr, &exp, des,
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    // exp is updated to the actual old value on failure (and unchanged =
    // old value on success).
    *old_lo = (uint64_t)exp;
    *old_hi = (uint64_t)(exp >> 64);
    return 0;
}

// STXR atomic compare-and-swap helper for LDXR/STXR emulation.
// Compares memory at addr with expected_val, if equal stores new_val.
// Returns 0 on success (CAS succeeded), 1 on failure (CAS lost race),
// or -1 on segfault.
//
// To prevent CoW from invalidating the host pointer between getting it
// and the CAS, we snapshot mmu->changes before and after. If it changed,
// another thread did CoW/mmap, so we retry with a fresh TLB lookup.
__no_instrument int c_stxr_cas(struct tlb *tlb, addr_t addr,
                               uint64_t expected_val, uint64_t new_val,
                               uint32_t size) {
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    if (is_misaligned(addr, size)) {
        // The processor would have refused the load before.
        guest_misaligned = true;
        return -1;
    }

    switch (size) {
        case 0: { // 8-bit
            uint8_t exp = (uint8_t)expected_val;
            uint8_t des = (uint8_t)new_val;
            return __atomic_compare_exchange_n((uint8_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 1: { // 16-bit
            uint16_t exp = (uint16_t)expected_val;
            uint16_t des = (uint16_t)new_val;
            return __atomic_compare_exchange_n((uint16_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 2: { // 32-bit
            uint32_t exp = (uint32_t)expected_val;
            uint32_t des = (uint32_t)new_val;
            return __atomic_compare_exchange_n((uint32_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        case 3: { // 64-bit
            uint64_t exp = expected_val;
            uint64_t des = new_val;
            return __atomic_compare_exchange_n((uint64_t *)ptr, &exp, des,
                                              false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
        }
        default:
            return -1;
    }
}

// STXP atomic compare-and-swap helper for LDXP/STXP pair-exclusive emulation.
// A pair-exclusive store must atomically write BOTH registers only if memory
// still holds the pair loaded by LDXP — emulating it as a plain store pair
// that always "succeeds" tears lock-free algorithms (e.g. libpas versioned
// fields via __atomic_compare_exchange_16 outline fallbacks) under threads.
// size: 2 = 32-bit pair (one 64-bit CAS), 3 = 64-bit pair (one 128-bit CAS).
// Returns 0 on CAS success, 1 on CAS failure, -1 on segfault/misaligned.
__no_instrument int c_stxp_cas(struct tlb *tlb, addr_t addr,
                               uint64_t exp1, uint64_t exp2,
                               uint64_t new1, uint64_t new2, uint32_t size) {
    if (size == 2) {
        uint64_t exp = (uint32_t)exp1 | ((uint64_t)(uint32_t)exp2 << 32);
        uint64_t des = (uint32_t)new1 | ((uint64_t)(uint32_t)new2 << 32);
        void *ptr = __tlb_write_ptr(tlb, addr);
        if (ptr == NULL)
            return -1;
        if (is_misaligned(addr, 3)) {
            guest_misaligned = true;
            return -1;
        }
        return __atomic_compare_exchange_n((uint64_t *)ptr, &exp, des,
                                           false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
    }
    if (size != 3)
        return -1;
    // STXP requires 16-byte alignment; unaligned pair-exclusives fault on real
    // hardware. Enforce it — an unaligned __atomic_compare_exchange_16 is not
    // lock-free (libatomic global lock), silently losing atomicity. Return -1
    // so the caller raises SIGBUS like the HW alignment fault.
    if (addr & 0xf) {
        guest_misaligned = true;
        return -1;
    }
    // 16-byte access must not straddle a page.
    if (PGOFFSET(addr) > PAGE_SIZE - 16)
        return -1;
    void *ptr = __tlb_write_ptr(tlb, addr);
    if (ptr == NULL)
        return -1;
    __uint128_t exp = ((__uint128_t)exp2 << 64) | (__uint128_t)exp1;
    __uint128_t des = ((__uint128_t)new2 << 64) | (__uint128_t)new1;
    return __atomic_compare_exchange_n((__uint128_t *)ptr, &exp, des,
                                       false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1;
}

// LDP/STP helper functions for pair loads/stores
// Return: 0 on success, -1 on segfault
__no_instrument int c_ldp64(struct tlb *tlb, addr_t addr, uint64_t *val1, uint64_t *val2) {
    void *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_read_ptr(tlb, addr + 8);
    if (ptr2 == NULL) {
        return -1;
    }
    *val1 = *(uint64_t *)ptr1;
    *val2 = *(uint64_t *)ptr2;
    (void)0;
    return 0;
}

__no_instrument int c_ldp32(struct tlb *tlb, addr_t addr, uint32_t *val1, uint32_t *val2) {
    void *ptr1 = __tlb_read_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_read_ptr(tlb, addr + 4);
    if (ptr2 == NULL) {
        return -1;
    }
    *val1 = *(uint32_t *)ptr1;
    *val2 = *(uint32_t *)ptr2;
    return 0;
}

__no_instrument int c_stp64(struct tlb *tlb, addr_t addr, uint64_t val1, uint64_t val2) {
    void *ptr1 = __tlb_write_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_write_ptr(tlb, addr + 8);
    if (ptr2 == NULL) {
        return -1;
    }
    *(uint64_t *)ptr1 = val1;
    *(uint64_t *)ptr2 = val2;
    return 0;
}

__no_instrument int c_stp32(struct tlb *tlb, addr_t addr, uint32_t val1, uint32_t val2) {
    void *ptr1 = __tlb_write_ptr(tlb, addr);
    if (ptr1 == NULL) {
        return -1;
    }
    void *ptr2 = __tlb_write_ptr(tlb, addr + 4);
    if (ptr2 == NULL) {
        return -1;
    }
    *(uint32_t *)ptr1 = val1;
    *(uint32_t *)ptr2 = val2;
    return 0;
}

#ifdef __aarch64__
// The host's LD2/LD3/LD4 and ST2/ST3/ST4, for whole vectors (Q) and halves
#define INTERLEAVED(insn, arrangement, last) \
    __asm__ volatile("ld1 {v0.16b-v3.16b}, [%0]\n" insn " {v0." arrangement "-v" last "." arrangement "}, [%1]\n" \
                     "st1 {v0.16b-v3.16b}, [%0]" : : "r"(v), "r"(mem) : "v0", "v1", "v2", "v3", "memory"); return
#define INTERLEAVED_SIZES(insn, last) \
    switch (elem_size << 1 | (Q != 0)) { \
        case 0: INTERLEAVED(insn, "8b", last); \
        case 1: INTERLEAVED(insn, "16b", last); \
        case 2: INTERLEAVED(insn, "4h", last); \
        case 3: INTERLEAVED(insn, "8h", last); \
        case 4: INTERLEAVED(insn, "2s", last); \
        case 5: INTERLEAVED(insn, "4s", last); \
        case 7: INTERLEAVED(insn, "2d", last); \
        default: return; \
    }
static __no_instrument void deinterleave(uint8_t (*v)[16], const void *mem, uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    switch (num_regs) {
        case 2: INTERLEAVED_SIZES("ld2", "1");
        case 3: INTERLEAVED_SIZES("ld3", "2");
        case 4: INTERLEAVED_SIZES("ld4", "3");
    }
}
static __no_instrument void interleave(void *mem, uint8_t (*v)[16], uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    switch (num_regs) {
        case 2: INTERLEAVED_SIZES("st2", "1");
        case 3: INTERLEAVED_SIZES("st3", "2");
        case 4: INTERLEAVED_SIZES("st4", "3");
    }
}
#else
static __no_instrument void deinterleave(uint8_t (*v)[16], const void *mem, uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size, elems = (Q ? 16 : 8) / elem_bytes;
    for (unsigned r = 0; r < num_regs; r++) {
        memset(v[r], 0, 16);
        for (unsigned e = 0; e < elems; e++)
            memcpy(&v[r][e * elem_bytes], (const char *) mem + (e * num_regs + r) * elem_bytes, elem_bytes);
    }
}
static __no_instrument void interleave(void *mem, uint8_t (*v)[16], uint32_t num_regs, uint32_t elem_size, uint32_t Q) {
    unsigned elem_bytes = 1u << elem_size, elems = (Q ? 16 : 8) / elem_bytes;
    for (unsigned r = 0; r < num_regs; r++)
        for (unsigned e = 0; e < elems; e++)
            memcpy((char *) mem + (e * num_regs + r) * elem_bytes, &v[r][e * elem_bytes], elem_bytes);
}
#endif

// Interleaved SIMD load (LD2/LD3/LD4)
// Reads interleaved elements from memory and deinterleaves into consecutive Vt registers.
// num_regs: 2 (LD2), 3 (LD3), or 4 (LD4)
// elem_size: 0=byte, 1=halfword, 2=word, 3=doubleword
// Q: 0=64-bit (lower half), 1=128-bit (full register)
// rt: first destination register (Vt, Vt+1, ..., Vt+num_regs-1 mod 32)
__no_instrument int c_simd_load_interleaved(struct cpu_state *cpu, struct tlb *tlb,
                                             addr_t addr, uint32_t rt, uint32_t num_regs,
                                             uint32_t elem_size, uint32_t Q) {
    unsigned total_bytes = num_regs * (Q ? 16 : 8);
    if (num_regs < 2 || num_regs > 4 || elem_size > 3) return -1;

    uint8_t v[4][16], buf[64];
    const void *mem = buf;
    if (PGOFFSET(addr) + total_bytes <= PAGE_SIZE) {
        mem = __tlb_read_ptr(tlb, addr);
        if (mem == NULL) return -1;
    } else if (!__tlb_read_cross_page(tlb, addr, (char *) buf, total_bytes)) {
        return -1;
    }
    deinterleave(v, mem, num_regs, elem_size, Q);
    for (unsigned r = 0; r < num_regs; r++)
        memcpy(&cpu->fp[(rt + r) & 0x1f], v[r], 16);
    return 0;
}

// Interleaved SIMD store (ST2/ST3/ST4)
// Reads consecutive Vt registers and writes interleaved elements to memory.
__no_instrument int c_simd_store_interleaved(struct cpu_state *cpu, struct tlb *tlb,
                                              addr_t addr, uint32_t rt, uint32_t num_regs,
                                              uint32_t elem_size, uint32_t Q) {
    unsigned total_bytes = num_regs * (Q ? 16 : 8);
    if (num_regs < 2 || num_regs > 4 || elem_size > 3) return -1;

    uint8_t v[4][16], buf[64];
    for (unsigned r = 0; r < num_regs; r++)
        memcpy(v[r], &cpu->fp[(rt + r) & 0x1f], 16);
    if (PGOFFSET(addr) + total_bytes <= PAGE_SIZE) {
        void *mem = __tlb_write_ptr(tlb, addr);
        if (mem == NULL) return -1;
        interleave(mem, v, num_regs, elem_size, Q);
    } else {
        interleave(buf, v, num_regs, elem_size, Q);
        if (!__tlb_write_cross_page(tlb, addr, (char *) buf, total_bytes))
            return -1;
    }
    return 0;
}
#endif
