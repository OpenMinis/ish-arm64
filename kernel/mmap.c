#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/diag.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "kernel/memory.h"
#include "kernel/sba.h"
#include "util/verbosetrace.h"
#include "kernel/mm.h"
#include "kernel/cgroup.h"

#if ANON_MMAP_LIMIT_PAGES > 0
_Atomic long anon_page_count;

// [T-ish-anon-cap-dynamic] Effective limit, host-tunable at boot. Defaults to
// the compile-time ceiling so builds that never call the setter keep the old
// fixed-cap behaviour.
_Atomic long anon_page_limit = ANON_MMAP_LIMIT_PAGES;

static void anon_count_check(long count);

void ish_set_anon_page_limit(long pages) {
    if (pages <= 0)
        return; // host couldn't measure (e.g. unlimited) — keep the default
    if (pages > ANON_MMAP_LIMIT_PAGES)
        pages = ANON_MMAP_LIMIT_PAGES;
    atomic_store(&anon_page_limit, pages);
}

// [T-ish-footprint-brake] Live memory status. stamp==0 means the host never
// fed us — legacy ledger mode. See the design note in mm.h.
static _Atomic int ish_mem_state_v = ISH_MEM_OK;
static _Atomic uint64_t ish_mem_limit_v;
static _Atomic uint64_t ish_mem_avail_v;
static _Atomic uint64_t ish_mem_stamp_ms;

// Feed staleness window. A sampler that stops updating for this long is
// treated as dead and the brake engages — the governor must fail closed.
#define ISH_MEM_STALE_MS 2000

static uint64_t ish_monotonic_ms(void) {
#ifdef _WIN32
    // asked on every anonymous mmap: the tick count is enough for seconds,
    // and QueryPerformanceCounter costs ~4us in a nested VM
    return px_uptime_ms();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

bool ish_footprint_mode(void) {
    return atomic_load(&ish_mem_stamp_ms) != 0;
}

void ish_set_memory_status(uint64_t limit_bytes, uint64_t avail_bytes, bool pressure_critical) {
    if (limit_bytes == 0)
        return; // host couldn't measure — don't flip modes on garbage
    int prev = atomic_load(&ish_mem_state_v);
    int next;
    if (pressure_critical) {
        // The OS itself says memory is critical — believe it over our math.
        next = ISH_MEM_BRAKE;
    } else if (avail_bytes * 10 < limit_bytes) {
        next = ISH_MEM_BRAKE;                       // < 10% headroom
    } else if (prev == ISH_MEM_BRAKE && avail_bytes * 100 < limit_bytes * 15) {
        next = ISH_MEM_BRAKE;                       // hysteresis: exit above 15%
    } else {
        next = ISH_MEM_OK;
    }
    atomic_store(&ish_mem_limit_v, limit_bytes);
    atomic_store(&ish_mem_avail_v, avail_bytes);
    atomic_store(&ish_mem_state_v, next);
    atomic_store(&ish_mem_stamp_ms, ish_monotonic_ms());
    if (next != prev)
        printk("mem: brake %s — footprint %lu MB / limit %lu MB (avail %lu MB)%s\n",
               next == ISH_MEM_BRAKE ? "ENGAGED" : "released",
               (unsigned long)((limit_bytes - avail_bytes) >> 20),
               (unsigned long)(limit_bytes >> 20),
               (unsigned long)(avail_bytes >> 20),
               pressure_critical ? " [OS pressure critical]" : "");
}

void (*ish_mem_braked_hook)(void) = NULL;
void (*ish_mem_refresh_hook)(void) = NULL;

uint64_t ish_mem_limit_bytes(void) {
    return ish_footprint_mode() ? atomic_load(&ish_mem_limit_v) : 0;
}
uint64_t ish_mem_avail_bytes(void) {
    return ish_footprint_mode() ? atomic_load(&ish_mem_avail_v) : 0;
}

bool ish_mem_commit_ok(uint64_t bytes) {
    uint64_t stamp = atomic_load(&ish_mem_stamp_ms);
    if (stamp == 0)
        return true;   // legacy mode: the ledger check in anon_pages_reserve decides
    uint64_t limit = atomic_load(&ish_mem_limit_v);
    // Sanity gate: one request larger than the entire allowance can never be
    // dirtied safely — give it a clean upfront ENOMEM (malloc returns NULL)
    // instead of admitting it and killing the process mid-memset later.
    if (limit != 0 && bytes > limit)
        return false;
    if (ish_monotonic_ms() - stamp > ISH_MEM_STALE_MS) {
        // The sampler thread can be starved for seconds on a loaded host
        // (uv building twelve sdists at once: cc1 died of ENOMEM after
        // 200KB). Take the reading here when the host left us a way to;
        // only a feed that still cannot be refreshed fails closed.
        if (ish_mem_refresh_hook != NULL) {
            ish_mem_refresh_hook();
            stamp = atomic_load(&ish_mem_stamp_ms);
        }
        if (ish_monotonic_ms() - stamp > ISH_MEM_STALE_MS)
            return false;  // dead sampler fails closed
    }
    if (atomic_load(&ish_mem_state_v) == ISH_MEM_OK)
        return true;
    if (ish_mem_braked_hook != NULL)
        ish_mem_braked_hook();
    return false;
}

// Check-and-add under the runtime limit. CAS loop rather than fetch_add so a
// refusal adds nothing — the old blind fetch_add sites both leaked count on
// the failure path and (worse) let paths that "only account" sail past the
// limit entirely, which is how the 2026-08-25 jsonnet compile grew a 2GB+
// footprint with the cap nominally in place.
//
// [T-ish-footprint-brake] Two admission regimes share this single choke
// point. In footprint mode the decision comes from ish_mem_commit_ok()
// (live jetsam headroom) and the counter is accounting only — a plain add,
// no limit comparison, because the whole point of the redesign is that
// COMMITMENT is not what kills the app, dirty footprint is. Legacy mode
// (host never installed a feed: tests, Linux CLI) keeps the ledger check
// bit-for-bit as before.
bool anon_pages_reserve(long pages) {
    if (ish_footprint_mode()) {
        if (!ish_mem_commit_ok((uint64_t)pages * PAGE_SIZE))
            return false;
        atomic_fetch_add(&anon_page_count, pages);
        anon_pages_precharged(pages);
        return true;
    }
    long limit = atomic_load(&anon_page_limit);
    long count = atomic_load(&anon_page_count);
    anon_count_check(count);
    do {
        if (count + pages > limit)
            return false;
    } while (!atomic_compare_exchange_weak(&anon_page_count, &count, count + pages));
    // Tell pt_map_nothing this much is already accounted for, so the pages it
    // is about to map are not charged a second time.
    anon_pages_precharged(pages);
    return true;
}

void anon_pages_unreserve(long pages) {
    atomic_fetch_sub(&anon_page_count, pages);
}

// [T-ish-anon-count-negative] Handoff between "reserved by a caller enforcing
// the cap" and "charged because pages were actually mapped".
//
// pt_map_nothing charges every page it maps. Callers that reserve FIRST (to
// refuse the allocation before doing any work) would otherwise be counted
// twice, so they park the reservation here and pt_map_nothing consumes it.
// Thread-local because the reserve and the map always happen on the same
// thread, back to back, under mem->lock — a global would let two concurrent
// mappers steal each other's credit.
static __thread long anon_precharged_pages;

void anon_pages_precharged(long pages) {
    anon_precharged_pages = pages;
}

long anon_pages_precharge_peek(void) {
    return anon_precharged_pages;
}

void anon_pages_charge_mapped(long pages) {
    long credit = anon_precharged_pages;
    anon_precharged_pages = 0;
    if (credit >= pages)
        return;              // fully covered by the caller's reservation
    atomic_fetch_add(&anon_page_count, pages - credit);
}

// Fail loudly when the invariant breaks instead of silently granting memory.
// Called from the cap check, which is the point where a negative count would
// start handing out free headroom.
static void anon_count_check(long count) {
    if (count >= 0)
        return;
    static _Atomic bool reported;
    bool expected = false;
    if (atomic_compare_exchange_strong(&reported, &expected, true)) {
        printk("mmap: BUG anon_page_count went NEGATIVE (%ld pages) — "
               "charge/uncharge asymmetry; the cap is now granting free "
               "headroom. Clamping to 0.\n", count);
        assert(count >= 0);
    }
    // Release builds (NDEBUG) keep running: clamp so the cap still holds a
    // line rather than authorising unbounded memory.
    long expected_count = count;
    atomic_compare_exchange_strong(&anon_page_count, &expected_count, 0);
}

// [T-ish-anon-cap-above-jetsam] Announce the moment the cap actually bites.
//
// Without this the guest just sees ENOMEM and the app log says nothing, so a
// runaway allocation is indistinguishable from a bug in the user's script —
// which is exactly how the 2026-08-24 report was first misread. Rate-limited
// because a process hitting the ceiling typically retries in a tight loop.
static void anon_limit_report(const char *where, long requested_pages) {
    // [T-ish-footprint-brake] In footprint mode the refusal has nothing to do
    // with the ledger, so the "cap/ceiling" line below would be misinformation
    // — report the actual reason (brake / stale feed / oversized ask), rate
    // limited by time since the counter no longer tracks the trigger.
    if (ish_footprint_mode()) {
        static _Atomic uint64_t last_ms;
        uint64_t now = ish_monotonic_ms();
        uint64_t prev_ms = atomic_load(&last_ms);
        if (now - prev_ms < 2000)
            return;
        atomic_store(&last_ms, now);
        uint64_t limit = atomic_load(&ish_mem_limit_v);
        uint64_t avail = atomic_load(&ish_mem_avail_v);
        bool stale = now - atomic_load(&ish_mem_stamp_ms) > ISH_MEM_STALE_MS;
        ish_printk_notice("mmap: memory brake refused %s — requested %ld pages, app footprint "
               "%lu MB / limit %lu MB (avail %lu MB)%s. Failing the guest allocation "
               "to keep the app below the jetsam line.\n",
               where, requested_pages,
               (unsigned long)((limit - avail) >> 20), (unsigned long)(limit >> 20),
               (unsigned long)(avail >> 20),
               stale ? " [sampler stale — failing closed]" : "");
        return;
    }
    static _Atomic long last_report_pages;
    long count = atomic_load(&anon_page_count);
    long prev = atomic_load(&last_report_pages);
    // One line per 16MB of movement in the high-water mark, so a retry storm
    // does not itself become the thing that floods the log.
    if (count > prev - 4096 && count < prev + 4096)
        return;
    atomic_store(&last_report_pages, count);
    long limit = atomic_load(&anon_page_limit);
    // [T-ish-anon-cap-page-units] Report HOST megabytes: each counted guest
    // page occupies a full host page, so `pages / 256` (pages x 4KB) understates
    // the real footprint by 4x on a 16KB-page device and made the previous log
    // line agree with a cap that was itself wrong.
    long kb_per_page = (long)getpagesize() / 1024;
    ish_printk_notice("mmap: anonymous page cap reached in %s — in use %ld pages (%ld MB host), "
           "requested %ld pages (%ld MB host), cap %ld pages (%ld MB host, "
           "ceiling %ld MB host). Failing the guest allocation instead of "
           "letting the host app be killed by jetsam.\n",
           where, count, count * kb_per_page / 1024,
           requested_pages, requested_pages * kb_per_page / 1024,
           limit, limit * kb_per_page / 1024,
           (long)ANON_MMAP_LIMIT_PAGES * kb_per_page / 1024);
}
#endif

// [T-ish-mm-diag] Source of `struct mm` identities. Starts at 1 so that 0 is
// never a live seq — a log line with seq=0 means the object was already
// released (mm_release_from zeroes it) or never initialised.
static _Atomic uint64_t g_mm_seq = 1;

struct mm *mm_new() {
    // Zeroed: /proc reads the argv and environ ranges of a program that exec
    // has not given them yet (a garbage start made a huge size, ENOMEM).
    struct mm *mm = calloc(1, sizeof(struct mm));
    if (mm == NULL)
        return NULL;
    mm->seq = atomic_fetch_add(&g_mm_seq, 1);
    mem_init(&mm->mem);
    cgroup_mem_begin(&mm->mem, NULL);
    mm->start_brk = mm->brk = 0; // should get overwritten by exec
    mm->exefile = NULL;
    mm->refcount = 1;
    mm->forked = false;
    return mm;
}

struct mm *mm_copy(struct mm *mm) {
    struct mm *new_mm = malloc(sizeof(struct mm));
    if (new_mm == NULL)
        return NULL;
    *new_mm = *mm;
    // Fix wrlock_init failing because it thinks it's reinitializing the same lock
    memset(&new_mm->mem.lock, 0, sizeof(new_mm->mem.lock));
    new_mm->refcount = 1;
    new_mm->forked = true;
    // [T-ish-mm-diag] A COW clone is its own object: it must NOT inherit the
    // parent's seq, or a fork would make two live mms share one identity and
    // the "same seq twice" rule would fire on every fork+exit pair.
    new_mm->seq = atomic_fetch_add(&g_mm_seq, 1);
    mem_init(&new_mm->mem);
    cgroup_mem_begin(&new_mm->mem, &mm->mem);
    fd_retain(new_mm->exefile);
    write_wrlock(&mm->mem.lock);
#if ISH_HOST_VM
    // the parent's threads in a hypervisor VM don't hold the lock: they stop
    // too, for the child to get the memory of one moment
    extern void vm_hold(struct mmu *mmu, bool hold);   // asbestos/guest-x86_64/vm.c
    vm_hold(&mm->mem.mmu, true);
#endif
    pt_copy_on_write(&mm->mem, &new_mm->mem, 0, MEM_PAGES);
#if ISH_HOST_VM
    vm_hold(&mm->mem.mmu, false);
#endif
    write_wrunlock(&mm->mem.lock);
    return new_mm;
}

void mm_retain(struct mm *mm) {
    mm->refcount++;
}

#if ISH_MAC_OPT
static void mm_destroy_enqueue(struct mm *mm);
#endif

// [T-ish-mm-diag] Same as mm_release, but names the release path so the
// log can tell do_exit / exec / cleanup_handler apart when two of them race
// on one mm (the mem_destroy brk #1 investigation, analysis §10).
void mm_release_from(struct mm *mm, const char *caller) {
    // [T-ish-mm-diag] Unconditional entry line, BEFORE the decrement, so a
    // second release on an already-freed object is visible without waiting
    // for a crash: it shows up as the same seq twice, the second with
    // refcount_before=0 (or a wrapped UINT_MAX after the unsigned decrement).
    uint64_t seq = mm->seq;
    unsigned before = atomic_load(&mm->refcount);
    // [T-ios-log-verbose-tier] 3 lines per process exit is too much for the
    // logger under a fork storm (LoggingManager dropped chunks and ish_vprintk
    // showed up as a mutex waiter); the rare SAFETY-VALVE/DEFERRED-RELEASE
    // lines stay unconditional.
    if (ish_verbose_trace_enabled)
    printk("[iSH][MM-RELEASE-ENTER] pid=%d mm=%p seq=%llu refcount_before=%u, caller=%s\n",
           current ? current->pid : -1, (void *) mm,
           (unsigned long long) seq, before, caller);
    unsigned left = --mm->refcount;
    if (left == 0) {
        ish_diag_add(DIAG_MM_DESTROYED, 1);   // [FEAT-261027-15]
        ish_diag_event(DIAG_EV_MM_DESTROY, (int64_t) seq, 0);
        if (ish_verbose_trace_enabled)
        printk("[iSH][MM-RELEASE] pid=%d mm=%p seq=%llu refcount→0, caller=%s\n",
               current ? current->pid : -1, (void *) mm,
               (unsigned long long) seq, caller);
        cgroup_mem_end(&mm->mem);
        if (mm->exefile != NULL)
            fd_close(mm->exefile);
#if ISH_MAC_OPT
        mm_destroy_enqueue(mm);
#else
        mem_destroy(&mm->mem);
        mm->seq = 0;
        free(mm);
#endif
    }
}

void mm_release(struct mm *mm) {
    mm_release_from(mm, "unknown");
}

#define MMAP_HINT_REDIRECT_BUDGET 512   // > Go's 128 arena hints, < tcmalloc's 1000 attempts
static addr_t do_mmap(addr_t addr, uint64_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    int err;
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!pages) return _EINVAL;
    extern bool ish_exec_trace(void);
    if (ish_exec_trace() && len >= 0x200000ULL) {
        fprintf(stderr, "MMAP: pid=%d addr=0x%llx len=0x%llx prot=0x%x flags=0x%x fd=%d\n",
                current->pid,
                (unsigned long long)addr,
                (unsigned long long)len,
                prot, flags, fd_no);
    }
    page_t page;
    if (addr != 0) {
        if (PGOFFSET(addr) != 0) {
            // Only MAP_FIXED needs an aligned address. Otherwise it's a hint,
            // and Linux rounds it up to a page (the Dart VM passes an
            // unaligned one for its code pages).
            if (flags & MMAP_FIXED)
                return _EINVAL;
            addr = (addr_t) PAGE_ROUND_UP(addr) << PAGE_BITS;
        }
        page = PAGE(addr);
#ifdef GUEST_64BIT
        // Reject hints that would overlap the stack region in low 4GB
        // or exceed the 48-bit user address limit.
        // Hints within low 4GB (up to the stack) are unchanged — V8
        // Wasm guard regions use those. Hints above 4GB are now
        // honoured (Go's arena hints at 0x4000000000, 0x14000000000…
        // need to be placed where asked so the runtime's scavengeIndex
        // metadata is consistent with the actual arena layout).
        bool low_hint = (page < 0x100000);  // < 4GB
        if (low_hint) {
            if (page + pages > STACK_TOP_PAGE) {
                if (flags & MMAP_FIXED)
                    return _ENOMEM;
                addr = 0;
                page = 0;
            }
        } else {
            if (page + pages > USER_ADDR_MAX_PAGE) {
                if (flags & MMAP_FIXED)
                    return _ENOMEM;
                addr = 0;
                page = 0;
            }
        }
#endif
        if (addr != 0 && !(flags & MMAP_FIXED) && !pt_is_hole(current->mem, page, pages))
            addr = 0;
#if ISH_SBA
        // Shadow window (kernel/sba.h): V8 asks for its heap pages at random
        // 48-bit addresses (NORESERVE, never MAP_FIXED), out of the window's
        // reach; the hint is only a hint, so they go in the window instead.
        // [T-ish-go-heap-in-window] Go's too: its arena hints start at
        // 0xc000000000, so every heap access of a Go program took the TLB
        // path (36% of the samples in native code of go's compiler, which
        // ran 12x native). A hint not honored is one Go gives back and tries
        // the next of; when none is, it takes what mmap(NULL) gives, which
        // is where this puts it anyway. Go gives up after its 128 arena
        // hints; tcmalloc (MongoDB, Envoy, Abseil-based servers) never does:
        // MmapAligned() tries 1000 random hints and aborts the process when
        // none comes back as asked ("unable to allocate with tag"). So the
        // redirection has a budget per address space: past it, a free hint
        // is honoured even out of the window (slower, TLB path, but correct).
        if (addr != 0 && !(flags & MMAP_FIXED) &&
                page >= 0x100000 && ((uint64_t) page + pages) << PAGE_BITS > SBA_SPAN &&
                current->mem->hint_redirects < MMAP_HINT_REDIRECT_BUDGET) {
            page_t in_window = sba_find_hole(current->mem, pages);
            if (in_window != BAD_PAGE) {
                page = in_window;
                current->mem->hint_redirects++;
            }
        }
#endif
    }
    if (addr == 0) {
#ifdef GUEST_64BIT
        // V8 reserves its heap cage with:
        //     mmap(NULL, chunk_size, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0)
        //     (typical chunk_size: 128MB, reserved before mprotect'ing
        //      sub-regions RW as it allocates).
        // Node 22 is built without pointer compression, so V8 stores
        // full 64-bit tagged pointers into heap slots. If the cage
        // lives in low 4GB (0xc0000000..0xd0000000), a slot that
        // accidentally holds a small integer 0x00c36a73 looks like a
        // valid heap pointer and V8 derefs it into unmapped memory.
        // Placing the cage above 4GB makes such stray values obviously
        // non-canonical so V8's own `ptr & kHeapObjectTagMask` checks
        // catch them before deref.
        //
        // Match criteria (conservative, only V8-cage shape):
        //  * PROT_NONE reservation
        //  * private + anonymous
        //  * ≥ 128MB (0x8000 pages). V8 reserves 128MB+ chunks; Go
        //    arenas default to 64MB and need to stay in low 4GB
        //    because the Go runtime's arenaIndex / scavengeIndex
        //    metadata is laid out with that assumption.
        bool is_v8_cage_reservation =
            prot == 0 &&
            (flags & (MMAP_PRIVATE | MMAP_ANONYMOUS))
                == (MMAP_PRIVATE | MMAP_ANONYMOUS) &&
            !(flags & MMAP_SHARED) &&
            pages >= 0x8000;  // 128MB
        if (is_v8_cage_reservation)
            page = pt_find_hole_for_reservation(current->mem, pages);
        else
            page = pt_find_hole(current->mem, pages);
#else
        page = pt_find_hole(current->mem, pages);
#endif
        if (page == BAD_PAGE)
            return _ENOMEM;
    }

    if (flags & MMAP_SHARED)
        prot |= P_SHARED;

    if (flags & MMAP_ANONYMOUS) {
        // PROT_NONE mappings (guard regions) don't consume real memory,
        // so don't count them against the anonymous page limit.
        bool is_prot_none = !(prot & P_READ) && !(prot & P_WRITE) && !(prot & P_EXEC);
#ifdef GUEST_64BIT
        if ((flags & MMAP_NORESERVE) && pages > 0x10000) {
            pages_t align_pages = pages;
            if (align_pages > 0x40000) align_pages = 0x40000;
            page_t aligned = (page / align_pages) * align_pages;
            if (aligned >= MMAP_HOLE_END && pt_is_hole(current->mem, aligned, pages))
                page = aligned;
            if ((err = pt_map_lazy(current->mem, page, pages, prot)) < 0)
                return err;
            return page << PAGE_BITS;
        }
        // Large PROT_NONE reservations (V8 heap cage chunks) use lazy
        // mapping even without MAP_NORESERVE. V8 reserves 128MB
        // chunks with PROT_NONE then mprotect's sub-regions RW as it
        // allocates. Allocating all 128MB of host memory up front
        // would waste ~640MB per node process; track the region as a
        // mem_reservation instead and demand-map each page on first
        // mprotect/touch. The INT_GPF write-fault demand-map path
        // uses mem_find_reservation to detect cage pages.
        if (is_prot_none && pages >= 0x8000) {
            if ((err = pt_map_lazy(current->mem, page, pages, prot)) < 0)
                return err;
            return page << PAGE_BITS;
        }
#endif
#if ANON_MMAP_LIMIT_PAGES > 0
        if (!is_prot_none && !anon_pages_reserve((long)pages)) {
            anon_limit_report("mmap", (long)pages);
            return _ENOMEM;
        }
#endif
        if ((err = pt_map_nothing(current->mem, page, pages, prot)) < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
            if (!is_prot_none)
                anon_pages_unreserve((long)pages);
#endif
#ifdef GUEST_ARM64
            // A PROT_NONE reservation needs no host memory, only host address
            // space for the backing mmap, and that can run out first: threads
            // the exit safety valve leaked keep their whole guest address
            // space mapped in the host. Go's runtime dies at startup with
            // "failed to reserve page summary memory" when one of its 1/8/64
            // MB PROT_NONE reservations is refused (seen on a phone after
            // several crashed JVMs; host address space is the likely, not a
            // confirmed, cause). Fall back to a lazy reservation, which
            // only gets host backing for what is later mprotect'ed or mapped
            // over. Only on failure: a lazy page differs from a mapped
            // PROT_NONE one on a stray write (see the V8 cage demand-map in
            // handle_interrupt), so the normal path stays as it was. A
            // MAP_FIXED one replaces what was there, as pt_map would have.
            if (is_prot_none && err == _ENOMEM) {
                if (!pt_is_hole(current->mem, page, pages))
                    pt_unmap_always(current->mem, page, pages);
                if (pt_map_lazy(current->mem, page, pages, prot) == 0)
                    return page << PAGE_BITS;
            }
#endif
            return err;
        }
    } else {
        // fd must be valid
        FD_HELD fd = f_get_io_retained(fd_no);
        if (fd == NULL)
            return _EBADF;
        if (fd->ops->mmap == NULL)
            return _ENODEV;
        if ((err = fd->ops->mmap(fd, current->mem, page, pages, offset, prot, flags)) < 0)
            return err;
        struct pt_entry *first = mem_pt(current->mem, page);
        if (first != NULL)   // a lazy file mapping (realfs_mmap) set its own
            mem_mapped_file(current->mem, page, fd, offset);
        user_expect_lost_pages();
    }
    return page << PAGE_BITS;
}

#if ISH_SBA && defined(GUEST_ARM64)
#define MMAP_FAST 1
// [T-ish-mmap-no-stop] A private anonymous mapping of a hole, and the
// unmapping of such a mapping (pt_unmap_fast), are done without stopping the
// threads that run guest code. Nothing such a thread caches (TLB entries,
// the shadow map and alias pages, compiled code) refers to pages that were
// not mapped, the page table is published to its readers in order (mem_pt),
// and what an unmapping takes from them is made to miss: so they go under
// the read lock, serialized among themselves by map_lock, and everything
// else (replacing, protecting, files, pages of a fork) takes the write lock
// as before. musl's allocator maps and unmaps tens of thousands of times a
// second under load, and each stop cost every other thread of the process
// tens of microseconds (mmstorm: 312 us a mapping with 11 threads, which
// ran at a tenth of their speed meanwhile; typst's 12 workers were stopped
// most of the time). ISH_MMAP_FAST=0 turns it off.
#define MMAP_FAST_NO 1   // not taken: the write lock's way
static bool mmap_fast_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ISH_MMAP_FAST");
        on = e == NULL || e[0] != '0';
    }
    return on;
}
static addr_t mmap_fast(addr_t addr, uint64_t len, dword_t prot, dword_t flags, fd_t fd_no) {
    if (!mmap_fast_on() || addr != 0 || fd_no != -1 || prot != (P_READ | P_WRITE) ||
            (flags & (MMAP_SHARED | MMAP_PRIVATE | MMAP_FIXED | MMAP_ANONYMOUS)) != (MMAP_PRIVATE | MMAP_ANONYMOUS))
        return MMAP_FAST_NO;
    pages_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages == 0 || pages > 0x1000)   // 16 MB: do_mmap has a say about larger ones
        return MMAP_FAST_NO;
    struct mem *mem = current->mem;
    if (mem->sba == NULL)
        return MMAP_FAST_NO;
#if ISH_HVF
    if (mem->hvf != NULL)   // a hypervisor VM's page tables (kernel/hvf.c)
        return MMAP_FAST_NO;
#endif
    addr_t res = MMAP_FAST_NO;
    read_wrlock_behind_writer(&mem->lock);
    lock(&mem->map_lock);
    page_t page = pt_find_hole(mem, pages);
    if (page != BAD_PAGE && ((uint64_t) page + pages) << PAGE_BITS <= SBA_SPAN) {
#if ANON_MMAP_LIMIT_PAGES > 0
        if (!anon_pages_reserve((long) pages)) {
            anon_limit_report("mmap", (long) pages);
            res = _ENOMEM;
        } else
#endif
        {
            // shadow memory (sba_anon), as the range is eligible
            int err = pt_map_nothing(mem, page, pages, prot);
            if (err < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
                anon_pages_unreserve((long) pages);
#endif
                res = err;
            } else {
                res = page << PAGE_BITS;
            }
        }
    }
    unlock(&mem->map_lock);
    read_wrunlock(&mem->lock);
    return res;
}
#else
#define MMAP_FAST 0
#endif

static addr_t mmap_common(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    STRACE("mmap(0x%x, 0x%x, 0x%x, 0x%x, %d, %lld)", addr, len, prot, flags, fd_no, (long long) offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

#if MMAP_FAST
    addr_t fast = mmap_fast(addr, len, prot, flags, fd_no);
    if (fast != MMAP_FAST_NO)
        return fast;
#endif
    write_wrlock(&current->mem->lock);
    mem_retired_release(current->mem);
    addr_t res = do_mmap(addr, len, prot, flags, fd_no, offset);
    write_wrunlock(&current->mem->lock);
    return res;
}

addr_t sys_mmap2(addr_t addr, dword_t len, dword_t prot, dword_t flags, fd_t fd_no, dword_t offset) {
    return mmap_common(addr, len, prot, flags, fd_no, (qword_t) offset << PAGE_BITS);
}

#if defined(GUEST_64BIT)
// ARM64 mmap syscall: offset is passed directly (not shifted like mmap2)
// and takes 6 direct arguments (not a pointer to a struct like x86 mmap)
addr_t sys_mmap64(addr_t addr, addr_t len, dword_t prot, dword_t flags, fd_t fd_no, qword_t offset) {
    STRACE("mmap64(0x%llx, 0x%llx, 0x%x, 0x%x, %d, 0x%llx)", (unsigned long long)addr, (unsigned long long)len, prot, flags, fd_no, (unsigned long long)offset);
    if (len == 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    if ((flags & MMAP_PRIVATE) && (flags & MMAP_SHARED))
        return _EINVAL;

    if (PGOFFSET(offset) != 0)
        return _EINVAL;

#if MMAP_FAST
    addr_t fast = mmap_fast(addr, len, prot, flags, fd_no);
    if (fast != MMAP_FAST_NO)
        return fast;
#endif
    write_wrlock(&current->mem->lock);
    mem_retired_release(current->mem);
    addr_t res = do_mmap(addr, len, prot, flags, fd_no, offset);
    write_wrunlock(&current->mem->lock);
    return res;
}
#endif

struct mmap_arg_struct {
    dword_t addr, len, prot, flags, fd, offset;
};

addr_t sys_mmap(addr_t args_addr) {
    struct mmap_arg_struct args;
    if (user_get(args_addr, args))
        return _EFAULT;
    return mmap_common(args.addr, args.len, args.prot, args.flags, args.fd, args.offset);
}

// Diagnostic (ISH_VMA_TRACE=1): log munmap/madvise/mprotect that touch a
// file-backed mapping. Used to track how guest runtimes reclaim file-backed
// regions (e.g. bun MADV_DONTNEED'ing its embedded bytecode cache).
// the tracing switches, looked up once: getenv is slow on Windows, and these
// are asked on every munmap, mprotect and madvise
static bool trace_env(const char *name, int *cached) {
    if (*cached < 0)
        *cached = getenv(name) != NULL;
    return *cached;
}
static int vma_trace_on = -1, prot_trace_on = -1;

static int vma_trace_hits_file(addr_t addr, addr_t len) {
    if (!trace_env("ISH_VMA_TRACE", &vma_trace_on)) return 0;
    addr_t end = addr + len;
    int found = 0;
    read_wrlock(&current->mem->lock);
    for (addr_t p = addr; p < end && !found; p += PAGE_SIZE) {
        struct pt_entry *pt = mem_pt(current->mem, PAGE(p));
        struct data *d = pt_data(pt);
        if (pt != NULL && !(pt->flags & P_ANONYMOUS) && d != NULL && d->fd != NULL)
            found = 1;
    }
    read_wrunlock(&current->mem->lock);
    return found;
}

// How many pages `len` bytes from `addr` on are; false if they go past the end of the
// address space.
static bool pages_of(addr_t addr, addr_t len, pages_t *pages) {
    *pages = PAGE(len) + (PGOFFSET(len) != 0);
    return PAGE(addr) < MEM_PAGES && *pages <= MEM_PAGES - PAGE(addr);
}

int_t sys_munmap(addr_t addr, addr_t len) {
    STRACE("munmap(0x%llx, 0x%llx)", (unsigned long long)addr, (unsigned long long)len);
    if (vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] munmap(0x%llx, 0x%llx) [file-backed] pid=%d\n",
                (unsigned long long)addr, (unsigned long long)len, current->pid);
    if (trace_env("ISH_PROT_TRACE", &prot_trace_on)) {
        addr_t end = addr + len;
        if (end > 0xed000000ULL && addr < 0xf0000000ULL) {
            fprintf(stderr, "[PROT_TRACE] munmap(0x%llx, 0x%llx)\n",
                    (unsigned long long)addr, (unsigned long long)len);
        }
    }
    pages_t pages;
    if (PGOFFSET(addr) != 0 || len == 0 || !pages_of(addr, len, &pages))
        return _EINVAL;
#if MMAP_FAST
    if (mmap_fast_on() && pages <= 0x1000) {
        struct mem *mem = current->mem;
        read_wrlock_behind_writer(&mem->lock);
        lock(&mem->map_lock);
        int fast = pt_unmap_fast(mem, PAGE(addr), pages);
        unlock(&mem->map_lock);
        read_wrunlock(&mem->lock);
        if (fast == 0)
            return 0;
    }
#endif
    write_wrlock(&current->mem->lock);
    mem_retired_release(current->mem);
    int err = pt_unmap_always(current->mem, PAGE(addr), pages);
    write_wrunlock(&current->mem->lock);
    if (err < 0)
        return _EINVAL;
    return 0;
}

#define MREMAP_MAYMOVE_ 1
#define MREMAP_FIXED_ 2

// Map `pages` pages at `start` as the continuation of the shared file mapping
// `data`, from `offset` in the file.
static int mremap_map_file(struct data *data, page_t start, pages_t pages, uint64_t offset, dword_t prot) {
    struct fd *fd = data->fd;
    int err = fd->ops->mmap(fd, current->mem, start, pages, (off_t) offset, prot, MMAP_SHARED);
    if (err < 0)
        return err;
    struct data *mapped = mem_pt(current->mem, start)->data;
    mapped->fd = fd_retain(fd);
    mapped->file_offset = offset;
    return 0;
}

// Whether the pages of a private anonymous mapping can be moved by copying:
// all there, with one protection, and readable here (a PROT_NONE one may hold
// data the host does not let us read either).
static bool mremap_can_copy(struct mem *mem, page_t start, pages_t pages) {
    unsigned first = mem_pt(mem, start)->flags;
    if (!(first & P_ANONYMOUS) || (first & (P_SHARED | P_GROWSDOWN)) || !(first & (P_READ | P_WRITE)))
        return false;
    for (page_t page = start; page < start + pages; page++) {
        unsigned flags = mem_pt(mem, page)->flags;
        if ((flags ^ first) & (P_RWX | P_ANONYMOUS | P_SHARED | P_GROWSDOWN) || flags & P_LAZY)
            return false;
    }
    return true;
}

// Move a private anonymous mapping to the hole at `to`. The contents are
// copied, except for pages of zeros: the new ones are that already, and
// writing them would give them memory they may not have had.
static int mremap_move_anon(struct mem *mem, page_t start, pages_t old_pages, page_t to, pages_t new_pages) {
    unsigned prot = mem_pt(mem, start)->flags & P_RWX;
#if ANON_MMAP_LIMIT_PAGES > 0
    if (!anon_pages_reserve((long) new_pages))
        return _ENOMEM;
#endif
    int err = pt_map_nothing(mem, to, new_pages, prot | P_READ | P_WRITE);
    if (err < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
        anon_pages_unreserve((long) new_pages);
#endif
        return err;
    }
    pages_t copied = old_pages < new_pages ? old_pages : new_pages;
    for (pages_t i = 0; i < copied; i++) {
        struct pt_entry *from = mem_pt(mem, start + i), *dest = mem_pt(mem, to + i);
        const char *src = (char *) from->data->data + from->offset;
        if (src[0] == 0 && memcmp(src, src + 1, PAGE_SIZE - 1) == 0)
            continue;
        memcpy((char *) dest->data->data + dest->offset, src, PAGE_SIZE);
    }
    if (prot != (prot | P_READ | P_WRITE)) {
        err = pt_set_flags(mem, to, new_pages, prot);
        if (err < 0) {
            pt_unmap_always(mem, to, new_pages);
            return err;
        }
    }
    pt_unmap_always(mem, start, old_pages);
    return 0;
}

static addr_t do_mremap(addr_t addr, pages_t old_pages, pages_t new_pages, dword_t flags, addr_t new_addr) {
    struct mem *mem = current->mem;
    page_t start = PAGE(addr);
    bool fixed = flags & MREMAP_FIXED_;

    // shrinking always works
    if (new_pages <= old_pages && !fixed) {
        if (new_pages < old_pages && pt_unmap(mem, start + new_pages, old_pages - new_pages) < 0)
            return _EFAULT;
        return addr;
    }
    if (old_pages == 0)
        return _EINVAL;

    for (page_t page = start; page < start + old_pages; page++) {
        if (mem_pt(mem, page) == NULL)
            return _EFAULT;
    }
    struct pt_entry *entry = mem_pt(mem, start);
    dword_t pt_flags = entry->flags & ~P_COW;
    page_t extra_start = start + old_pages;
    pages_t extra_pages = new_pages - old_pages;
    bool room = !fixed && pt_is_hole(mem, extra_start, extra_pages);

    if (pt_flags & P_ANONYMOUS) {
        if (room) {
            int err = pt_map_nothing(mem, extra_start, extra_pages, pt_flags);
            return err < 0 ? (addr_t) err : addr;
        }
        if (!(flags & MREMAP_MAYMOVE_) || !mremap_can_copy(mem, start, old_pages))
            return _ENOMEM;
        page_t to = PAGE(new_addr);
        if (fixed)
            pt_unmap_always(mem, to, new_pages);
        else if ((to = pt_find_hole(mem, new_pages)) == BAD_PAGE)
            return _ENOMEM;
        int err = mremap_move_anon(mem, start, old_pages, to, new_pages);
        return err < 0 ? (addr_t) err : to << PAGE_BITS;
    }

    // A private file mapping may hold changes of its own; not handled
    struct data *data = entry->data;
    if (!(pt_flags & P_SHARED) || data->fd == NULL || data->fd->ops->mmap == NULL)
        return _ENOMEM;
    dword_t prot = pt_flags & (P_RWX | P_SHARED);
    // entry->offset counts from the host page the mapping starts in
    uint64_t offset = data->file_offset + entry->offset - data->file_offset % real_page_size;
    if (room) {
        int err = mremap_map_file(data, extra_start, extra_pages,
                                  offset + ((uint64_t) old_pages << PAGE_BITS), prot);
        return err < 0 ? (addr_t) err : addr;
    }
    if (!(flags & MREMAP_MAYMOVE_))
        return _ENOMEM;
    // Shared: both places show the same file, so moving is mapping it anew
    page_t to = PAGE(new_addr);
    if (fixed)
        pt_unmap_always(mem, to, new_pages);
    else if ((to = pt_find_hole(mem, new_pages)) == BAD_PAGE)
        return _ENOMEM;
    int err = mremap_map_file(data, to, new_pages, offset, prot);
    if (err < 0)
        return err;
    pt_unmap_always(mem, start, old_pages);
    return to << PAGE_BITS;
}

addr_t sys_mremap(addr_t addr, addr_t old_len, addr_t new_len, dword_t flags, addr_t new_addr) {
    STRACE("mremap(%#llx, %#llx, %#llx, %d, %#llx)", (unsigned long long) addr,
           (unsigned long long) old_len, (unsigned long long) new_len, flags, (unsigned long long) new_addr);
    if (PGOFFSET(addr) != 0 || new_len == 0)
        return _EINVAL;
    if (flags & ~(MREMAP_MAYMOVE_ | MREMAP_FIXED_))
        return _EINVAL;
    pages_t old_pages = PAGE(old_len) + (PGOFFSET(old_len) != 0);
    pages_t new_pages = PAGE(new_len) + (PGOFFSET(new_len) != 0);
    if (flags & MREMAP_FIXED_) {
        // the two places may not overlap
        page_t from = PAGE(addr), to = PAGE(new_addr);
        if (!(flags & MREMAP_MAYMOVE_) || PGOFFSET(new_addr) != 0 || to == 0 ||
                to >= MEM_PAGES || new_pages > MEM_PAGES - to ||
                (from < to + new_pages && to < from + old_pages))
            return _EINVAL;
    }
    write_wrlock(&current->mem->lock);
    addr_t res = do_mremap(addr, old_pages, new_pages, flags, new_addr);
    write_wrunlock(&current->mem->lock);
    return res;
}

int_t sys_mprotect(addr_t addr, addr_t len, int_t prot) {
    STRACE("mprotect(0x%llx, 0x%llx, 0x%x)", (unsigned long long)addr, (unsigned long long)len, prot);
    if (trace_env("ISH_PROT_TRACE", &prot_trace_on)) {
        // Trace mprotect that touches the node binary range (V8 codespace candidate).
        addr_t end = addr + len;
        if (end > 0xed000000ULL && addr < 0xf0000000ULL) {
            fprintf(stderr, "[PROT_TRACE] mprotect(0x%llx, 0x%llx, prot=0x%x)\n",
                    (unsigned long long)addr, (unsigned long long)len, prot);
        }
    }
    if (vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] mprotect(0x%llx, 0x%llx, prot=0x%x) [file-backed] pid=%d\n",
                (unsigned long long)addr, (unsigned long long)len, prot, current->pid);
    if (PGOFFSET(addr) != 0)
        return _EINVAL;
    if (prot & ~P_RWX)
        return _EINVAL;
    pages_t pages;
    if (!pages_of(addr, len, &pages))
        return len == 0 ? 0 : _ENOMEM;
    write_wrlock(&current->mem->lock);
    int err = pt_set_flags(current->mem, PAGE(addr), pages, prot);
    write_wrunlock(&current->mem->lock);
    return err;
}


dword_t sys_madvise(addr_t addr, addr_t len, dword_t advice) {
    STRACE("madvise(0x%llx, 0x%llx, %d)", (unsigned long long)addr, (unsigned long long)len, advice);
    if (advice == 4 && vma_trace_hits_file(addr, len))
        fprintf(stderr, "[vma] madvise(0x%llx, 0x%llx, DONTNEED) [file-backed] pid=%d\n",
                (unsigned long long)addr, (unsigned long long)len, current->pid);
    pages_t pages;
    if (PGOFFSET(addr) != 0 || !pages_of(addr, len, &pages))
        return _EINVAL;
    // Linux returns ENOMEM if any page in the range is not part of a mapping.
    // This is load-bearing, not pedantry: musl's pthread_getattr_np probes the
    // main-thread stack extent one page at a time with madvise(MADV_NORMAL)
    // and relies on ENOMEM at the first unmapped page. Always returning
    // success made it report the stack as RLIMIT_STACK-sized (128MB); bun then
    // moves SP to that "bottom" and zeroes the whole range, faulting at the
    // rlimit boundary (deterministic startup SIGSEGV at stack_top - 128MB).
    // Lazy reservations count as mapped — natively they'd be PROT_NONE VMAs.
    {
        read_wrlock(&current->mem->lock);
        for (page_t page = PAGE(addr); page < PAGE(addr) + pages; page++) {
            if (mem_pt(current->mem, page) != NULL)
                continue;
            struct mem_reservation *r = mem_find_reservation(current->mem, page);
            if (r == NULL) {
                read_wrunlock(&current->mem->lock);
                return _ENOMEM;
            }
            page = r->start + r->pages - 1;     // all of it counts as mapped
        }
        read_wrunlock(&current->mem->lock);
    }
    // MADV_FREE (8) is purely advisory: the kernel MAY reclaim the pages under
    // memory pressure, but until then reads still return the old contents.
    // Eagerly zeroing them is both wrong (a subsequent read that races the
    // reclaim must see either old-or-zero, never a torn mix) and dangerous
    // under threads — another thread aliasing the page via a live TLB entry
    // would observe it turn to zero mid-computation. JSC's scavenger uses
    // MADV_FREE heavily; treat it as a no-op (safe: we just keep the memory).
    if (advice == 8 /* MADV_FREE */)
        return 0;

    // Diagnostic: ISH_NO_DONTNEED=1 treats MADV_DONTNEED as a no-op (like
    // MADV_FREE) to test whether the in-place zeroing loses concurrent writes.
    {
        static int no_dontneed = -1;
        if (no_dontneed == -1) {
            const char *e = getenv("ISH_NO_DONTNEED");
            no_dontneed = (e && e[0] == '1') ? 1 : 0;
        }
        if (no_dontneed && advice == 4)
            return 0;
    }
    if (advice == 4 /* MADV_DONTNEED */) {
        // MADV_DONTNEED semantics differ by mapping type:
        //   - ANONYMOUS private: the next access must see zero-fill. We zero
        //     the backing in place.
        //   - FILE-BACKED private (MAP_PRIVATE over a file): DONTNEED discards
        //     the private (CoW) copy so the NEXT access re-reads the ORIGINAL
        //     FILE CONTENTS — NOT zero. bun does exactly this to reclaim the
        //     physical pages of its embedded bytecode cache (.bun section, a
        //     164MB MAP_PRIVATE file mapping) after decoding, expecting the
        //     bytes to transparently page back in. Zeroing them here corrupted
        //     the cache mid-decode → UnlinkedCodeBlock numCalleeLocals read as
        //     0 → llint prologue stack-frame underflow → SIGSEGV (the
        //     claude-cli crash). For a private file mapping whose pages we
        //     haven't diverged from the file (the common read-only case), the
        //     file contents are already present in the backing, so restoring
        //     original file content is a no-op — safest is to leave them.
        // MADV_DONTNEED is issued on HUGE mappings (bun MADV_DONTNEEDs its
        // ~248MB embedded .bun bytecode cache on exit = ~60k pages), so the
        // per-page cost dominates. Two rules keep it cheap, both established by
        // history and re-confirmed here:
        //   1. Walk under a READ lock, not a write lock. Only the rare page that
        //      actually needs zeroing takes a brief write lock. A per-page write
        //      lock over 60k pages contends hard with the JIT reader threads and,
        //      on-device, shows up as a multi-second exit stall.
        //   2. Skip pages that don't need work:
        //      - not in the page table (lazy/unmaterialized) — a demand-faulted
        //        page is already zero (fix 5ab5c2d7).
        //      - file-backed private — MUST NOT be zeroed (zeroing bun's cache
        //        is the original ad9cdf74 crash); preserving it already yields
        //        the correct (clean) contents. We deliberately do NOT pread each
        //        page to emulate the dirty-page revert: that reintroduced a
        //        ~60k-synchronous-read exit hang (claude printed its version
        //        then never returned, main thread parked in sys_madvise→pread).
        addr_t end = addr + ((addr_t) pages << PAGE_BITS);
        bool any = false;
        for (addr_t p = addr; p < end; p += PAGE_SIZE) {
            read_wrlock(&current->mem->lock);
            // [T-ish-madvise-release] Private anonymous pages get fresh zero
            // pages instead of a memset, so the host gets them back
            // (pt_discard_anon()). The memset kept every page and dirtied
            // the ones never touched; V8 and glibc's malloc DONTNEED big
            // ranges, so T3 Code's server sat at 2.4-3.4GB of footprint
            // (6.3GB committed on Windows) where it uses ~0.5GB natively.
            // The run is found under the read lock and done under the write
            // lock, which pt_discard_anon() checks again.
            if (pt_discardable(current->mem, PAGE(p))) {
                page_t s = PAGE(p), e = s + 1;
                while (((addr_t) e << PAGE_BITS) < end && pt_discardable(current->mem, e))
                    e++;
                read_wrunlock(&current->mem->lock);
                write_wrlock(&current->mem->lock);
                pages_t done = 0;
                while (done < e - s) {
                    pages_t n = pt_discard_anon(current->mem, s + done, e - s - done);
                    if (n == 0)
                        break;
                    done += n;
                }
                if (done > 0)
                    any = true;
                write_wrunlock(&current->mem->lock);
                if (done > 0) {
                    p = ((addr_t) (s + done) << PAGE_BITS) - PAGE_SIZE;   // the loop steps past them
                    continue;
                }
                read_wrlock(&current->mem->lock);   // it changed: the page the slow way
            }
            struct pt_entry *pt = mem_pt(current->mem, PAGE(p));
            if (pt == NULL) {       // gigabytes may be reserved, and nothing be there
                page_t next = PAGE(p);
                mem_next_page(current->mem, &next);
                p = ((addr_t) next << PAGE_BITS) - PAGE_SIZE;
                read_wrunlock(&current->mem->lock);
                continue;
            }
            struct data *d = pt_data(pt);
            bool skip = !(pt->flags & P_ANONYMOUS) && d != NULL && d->fd != NULL;
            if (skip) {
                read_wrunlock(&current->mem->lock);
                continue;
            }
            void *ptr = mem_ptr(current->mem, p, MEM_WRITE);
            if (ptr != NULL) {
                memset(ptr, 0, PAGE_SIZE);
                any = true;
            }
            read_wrunlock(&current->mem->lock);
        }
        if (any)
            mem_changed_pub(current->mem);
    }
    return 0;
}

dword_t sys_mbind(addr_t UNUSED(addr), dword_t UNUSED(len), int_t UNUSED(mode),
        addr_t UNUSED(nodemask), dword_t UNUSED(maxnode), uint_t UNUSED(flags)) {
    return 0;
}

int_t sys_mlock(addr_t UNUSED(addr), dword_t UNUSED(len)) {
    return 0;
}

// Shared mappings are the host's own, so there is nothing to write back.
#define MS_ASYNC_ 1
#define MS_INVALIDATE_ 2
#define MS_SYNC_ 4
int_t sys_msync(addr_t addr, addr_t UNUSED(len), int_t flags) {
    if (PGOFFSET(addr) != 0 || flags & ~(MS_ASYNC_ | MS_INVALIDATE_ | MS_SYNC_) ||
            (flags & MS_ASYNC_ && flags & MS_SYNC_))
        return _EINVAL;
    return 0;
}

// membarrier(2). JSC's concurrent JIT and WTF's parking-lot use this to make
// their sequentially-consistent-fence-free fast paths safe: they omit the
// per-thread barrier on the common path and issue a process-wide barrier via
// membarrier on the slow path (RegisterState publish, GC handshake). Without
// it (our old ENOSYS stub) JSC has no fallback that works, and a compiler
// thread can publish a half-decoded UnlinkedCodeBlock that the main thread
// then reads as zeros — the claude-cli numCalleeLocals=0 crash.
//
// In iSH every guest thread is a native host thread over shared native
// memory, so a real host barrier here plus the ordering already present on
// the OTHER threads' next memory op gives the required guarantee. The
// EXPEDITED variants are synchronous: the caller must observe all other
// threads' prior accesses. We approximate this by a strong host fence; on the
// ARM64/x86 hosts iSH targets this is a full DMB ISH / MFENCE, which — paired
// with the fact that reader threads re-load through the TLB with acquire
// semantics — is sufficient. QUERY reports the commands we support.
#define MEMBARRIER_CMD_QUERY                     0
#define MEMBARRIER_CMD_GLOBAL                    (1 << 0)
#define MEMBARRIER_CMD_GLOBAL_EXPEDITED          (1 << 1)
#define MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED (1 << 2)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED         (1 << 3)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED (1 << 4)
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE (1 << 5)
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE (1 << 6)

int_t sys_membarrier(int_t cmd, uint_t flags, int_t UNUSED(cpu_id)) {
    STRACE("membarrier(%d, 0x%x)", cmd, flags);
    if (getenv("ISH_MEMBARRIER_TRACE"))
        fprintf(stderr, "[membarrier] pid=%d cmd=%d flags=0x%x\n",
                current->pid, cmd, flags);
    // The only defined flag is MEMBARRIER_CMD_FLAG_CPU (1), valid solely with
    // the CPU-targeted variants we don't implement. For every command we do
    // handle, a non-zero flags argument is invalid — match Linux and reject it.
    if (flags != 0)
        return _EINVAL;
    switch (cmd) {
        case MEMBARRIER_CMD_QUERY:
            // Advertise the private/global expedited commands + registration.
            return MEMBARRIER_CMD_GLOBAL
                 | MEMBARRIER_CMD_GLOBAL_EXPEDITED
                 | MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED
                 | MEMBARRIER_CMD_PRIVATE_EXPEDITED
                 | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED
                 | MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE
                 | MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE;

        // Registration commands: nothing to set up (any thread may issue the
        // expedited barrier). Native Linux requires prior registration, so
        // JSC always calls these first; return success.
        case MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE:
            return 0;

        // Barrier commands: issue a real process-wide-strength host fence.
        case MEMBARRIER_CMD_GLOBAL:
        case MEMBARRIER_CMD_GLOBAL_EXPEDITED:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
        case MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE:
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            __sync_synchronize();
            return 0;

        default:
            return _EINVAL;
    }
}

addr_t sys_brk(addr_t new_brk) {
    STRACE("brk(0x%x)", new_brk);
    struct mm *mm = current->mm;
    write_wrlock(&mm->mem.lock);
    if (new_brk < mm->start_brk)
        goto out;
    addr_t old_brk = mm->brk;

    if (new_brk > old_brk) {
        // expand heap: map region from old_brk to new_brk
        // round up because of the definition of brk: "the first location after the end of the uninitialized data segment." (brk(2))
        // if the brk is 0x2000, page 0x2000 shouldn't be mapped, but it should be if the brk is 0x2001.
        page_t start = PAGE_ROUND_UP(old_brk);
        pages_t size = PAGE_ROUND_UP(new_brk) - PAGE_ROUND_UP(old_brk);
        if (!pt_is_hole(&mm->mem, start, size))
            goto out;
#if ANON_MMAP_LIMIT_PAGES > 0
        if (!anon_pages_reserve((long)size)) {
            anon_limit_report("brk", (long)size);
            goto out;
        }
#endif
        int err = pt_map_nothing(&mm->mem, start, size, P_WRITE);
        if (err < 0) {
#if ANON_MMAP_LIMIT_PAGES > 0
            anon_pages_unreserve((long)size);
#endif
            goto out;
        }
    } else if (new_brk < old_brk) {
        // shrink heap: unmap pages that are entirely above new_brk
        // PAGE_ROUND_UP(new_brk) is the first page we can safely unmap
        // (the page containing new_brk may still have live data below new_brk)
        page_t first_unmap = PAGE_ROUND_UP(new_brk);
        page_t last_unmap = PAGE_ROUND_UP(old_brk);
        if (first_unmap < last_unmap)
            pt_unmap_always(&mm->mem, first_unmap, last_unmap - first_unmap);
    }

    mm->brk = new_brk;
out:;
    addr_t brk = mm->brk;
    write_wrunlock(&mm->mem.lock);
    return brk;
}

// --- Async mm destroy (ps87: move mem_destroy off the exec critical path) ---
#if ISH_MAC_OPT
#include <pthread.h>

#define MM_DESTROY_QUEUE_MAX 64
static struct mm *mm_destroy_queue[MM_DESTROY_QUEUE_MAX];
static int mm_destroy_queue_n;
static uint64_t mm_destroy_queued, mm_destroy_done;   // so far
static pthread_mutex_t mm_destroy_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mm_destroy_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t mm_destroy_done_cond = PTHREAD_COND_INITIALIZER;
static pthread_t mm_destroy_thread;
static bool mm_destroy_thread_on;

static void *mm_destroy_worker(void *arg) {
    (void) arg;
    pthread_setname_np("ish:mm-destroy");
    struct mm *batch[MM_DESTROY_QUEUE_MAX];
    int n;
    for (;;) {
        pthread_mutex_lock(&mm_destroy_lock);
        while (mm_destroy_queue_n == 0)
            pthread_cond_wait(&mm_destroy_cond, &mm_destroy_lock);
        n = mm_destroy_queue_n;
        memcpy(batch, mm_destroy_queue, n * sizeof(struct mm *));
        mm_destroy_queue_n = 0;
        pthread_mutex_unlock(&mm_destroy_lock);
        for (int i = 0; i < n; i++) {
            mem_destroy(&batch[i]->mem);
            batch[i]->seq = 0;
            free(batch[i]);
        }
        pthread_mutex_lock(&mm_destroy_lock);
        mm_destroy_done += n;
        pthread_cond_broadcast(&mm_destroy_done_cond);
        pthread_mutex_unlock(&mm_destroy_lock);
    }
    return NULL;
}

static void mm_destroy_enqueue(struct mm *mm) {
    pthread_mutex_lock(&mm_destroy_lock);
    if (!mm_destroy_thread_on) {
        mm_destroy_thread_on = true;
        pthread_create(&mm_destroy_thread, NULL, mm_destroy_worker, NULL);
        pthread_detach(mm_destroy_thread);
    }
    if (mm_destroy_queue_n < MM_DESTROY_QUEUE_MAX) {
        mm_destroy_queue[mm_destroy_queue_n++] = mm;
        mm_destroy_queued++;
        pthread_cond_signal(&mm_destroy_cond);
        pthread_mutex_unlock(&mm_destroy_lock);
    } else {
        pthread_mutex_unlock(&mm_destroy_lock);
        mem_destroy(&mm->mem);
        mm->seq = 0;
        free(mm);
    }
}

void mm_wait_destroyed(void) {
    pthread_mutex_lock(&mm_destroy_lock);
    uint64_t until = mm_destroy_queued;
    while (mm_destroy_done < until)
        pthread_cond_wait(&mm_destroy_done_cond, &mm_destroy_lock);
    pthread_mutex_unlock(&mm_destroy_lock);
}
#else
void mm_wait_destroyed(void) {}
#endif // ISH_MAC_OPT
