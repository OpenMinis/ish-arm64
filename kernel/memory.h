#ifndef MEMORY_H
#define MEMORY_H

#include <stdatomic.h>
#include <unistd.h>
#include <stdbool.h>
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"
#include "misc.h"
#include "util/macopt.h"

// Lazy reservation for MAP_NORESERVE regions (JSC heap cage, etc.).
// Records address range and permissions without allocating page table entries.
// Pages are materialized on demand when faulted. Used by both x86 and ARM64
// guests so memory.c can call into the reservation API unconditionally.
struct mem_reservation {
    page_t start;
    pages_t pages;
    unsigned flags;
    struct mem_reservation *next;
    // A shared file mapping too big for an entry per page (LMDB maps 2 TiB
    // and more; an entry per 4K page of that is 28 GB): the host mapping its
    // pages come from, and where `start` is in it. NULL: anonymous, pages
    // come from nothing (zeros). The reservation holds a reference.
    struct data *data;
    size_t offset;
};

#ifdef GUEST_64BIT
// ARM64: 4-level page table for 48-bit address space
// L0[512] → L1[512] → L2[512] → L3[512 pt_entry]
// 9+9+9+9 = 36-bit page number + 12-bit offset = 48-bit address
#define PT_LEVELS 4
#define PT_BITS 9
#define PT_ENTRIES (1 << PT_BITS)  // 512

// Extract level index from page number (36-bit page number)
#define PT_INDEX(page, level) (((page) >> (PT_BITS * (3 - (level)))) & (PT_ENTRIES - 1))

// Page table intermediate node (L0, L1, L2)
struct pt_node {
    void *children[PT_ENTRIES]; // pt_node* for L0-L2, pt_entry* array for L3
    // L2 nodes: entries in use in each L3 table (pt_used_adjust); a full table is
    // skipped in one step by pt_find_hole_between.
    uint16_t used[PT_ENTRIES];
};

struct mem {
    struct pt_node *pgdir;  // L0 node (512 entries)
    int pgdir_used;

    struct mmu mmu;

    // Hint for pt_find_hole: start searching just below the last successful
    // allocation instead of always from MMAP_HOLE_START. Reset on munmap
    // when freed pages are above the hint. Avoids O(n) rescanning of already-
    // allocated regions on every mmap(addr=0).
    page_t mmap_hint;

    struct mem_reservation *reservations;

    wrlock_t lock;
    lock_t cow_lock;

    bool dying;               // mem_destroy(): the address space goes as a whole (no block invalidation page by page)
#if ISH_OPT
    struct sba_region *sba;   // kernel/sba.h, NULL when off
    bool sba_dying;           // mem_destroy(): the shadow goes as a whole
    bool sba_keep;            // pt_map() replacing pages: the shadow holds the new ones
    struct hvf_mm *hvf;       // kernel/hvf.c, NULL until guest code runs in the VM
#endif
    // Serializes the mappers that work under the read lock (kernel/mmap.c
    // mmap_fast, pt_unmap_fast) among themselves; those under the write lock
    // need no more.
    lock_t map_lock;
    // Data objects whose pages pt_unmap_fast() unmapped under the read lock:
    // released at the next change under the write lock (mem_retired_release),
    // when no thread can be looking at them any more.
    struct data **retired;
    unsigned retired_n, retired_cap;
    // Pages that have an entry (VmRSS), and the most there were at once
    // (VmHWM, ru_maxrss): kept by pt_used_adjust.
    uint64_t resident, resident_peak;
    unsigned hint_redirects;   // mmap hints above the shadow window sent into it so far (kernel/mmap.c)
    uint64_t resident_shared;  // of resident, the P_SHARED pages (statm's shared column); kept by pt_used_adjust
    // Anonymous pages, touched or not, and the control group they count for
    // (kernel/cgroup.h; NULL: the root). Changed as `resident`.
    long charged;
    struct cgroup *cgroup;
    uint64_t family;    // the same for all that came of one by fork()
};

// Address space layout for ARM64 guest.
// 48-bit address space with 4-level page table and 48-bit JIT masks.
// Keep stack and mmap in the low 4GB region (same as x86) so that page table
// walks are shallow (L0[0]→L1[0]→L2→L3 — the first two levels are always
// index 0 and stay hot in cache). The 48-bit infrastructure remains available
// for explicit high-address mmap hints (e.g., V8 CodeRange).
#if ISH_MAC_OPT
// The guard page starts a host page (16KB) of its own and the stack ends one,
// so the stack's top host page holds stack only: fastmem (kernel/sba.h)
// protects host pages, and gives native code the stack's top at full speed
// only if nothing less accessible shares its host page.
#define STACK_TOP_PAGE    0xffffcULL        // guard page at 0xffffc000
#define STACK_INIT_PAGE   0xffffbULL        // initial stack page (growsdown)
#define STACK_TOP_ADDR    0xffffc000ULL     // SP starts here
#else
#define STACK_TOP_PAGE    0xffffeULL        // guard page at 0xffffe000
#define STACK_INIT_PAGE   0xffffdULL        // initial stack page (growsdown)
#define STACK_TOP_ADDR    0xffffe000ULL     // SP starts here
#endif
// Mapped from the start (the rest grows on faults): 128 KB past the first
// page, as Linux's setup_arg_pages() extends the stack vma by (stack_expand).
// musl's pthread_getattr_np() measures the main thread's stack by probing the
// mapped pages below the auxv with mremap(), and what it finds is the stack
// size programs believe they have: with 16 KB, starship's stacker-guarded
// parser gave up ("stack limit reached") where it has 132 KB on Linux.
// Pages are only reserved here, not backed, until touched.
#define STACK_INIT_PAGES  (1 + (128 << 10) / PAGE_SIZE)
// mmap search starts here. Not 0xefffd like x86: the software TLB is direct
// mapped (TLB_INDEX), and with the stack at 0xffffd the top stack pages and
// the top mmap pages -- the executable, ld.so and the first heap, all hot --
// shared slots (0xffffc000 and 0xefff4000 both index 0x1f83), so a busybox
// shell loop missed the TLB ~37 times per iteration. From 0xeff74 down, the
// top 8000 mmap pages miss every index of the top 128 stack pages (below
// 0xffffc; 0xeff75 for a stack below 0xffffe).
// (iOS keeps the old start, see util/macopt.h.)
#if ISH_OPT
#define MMAP_HOLE_START   0xeff74ULL
#else
#define MMAP_HOLE_START   0xefffdULL        // mmap search starts here (same as x86)
#endif
#define MMAP_HOLE_END     0x100ULL          // mmap search ends here (above guard pages)
// Upper bound for valid user addresses (page number, 48-bit / 4K = 36-bit)
#define USER_ADDR_MAX_PAGE  0xFFFFFFFFFULL

#else
// x86: 2-level flat page table for 32-bit address space
// pgdir[1024] → pt_entry[1024]
#define MEM_PGDIR_SIZE (1 << 10)

struct mem {
    struct pt_entry **pgdir;
    int pgdir_used;

    struct mmu mmu;

    page_t mmap_hint;

    // Lazy MAP_NORESERVE reservations (V8 cage etc.). Shared with ARM64.
    struct mem_reservation *reservations;

    wrlock_t lock;
    lock_t cow_lock;
    uint64_t resident, resident_peak;   // not kept on this variant
    // Anonymous pages, touched or not, and the control group they count for
    // (kernel/cgroup.h; NULL: the root). Changed as `resident`.
    long charged;
    struct cgroup *cgroup;
    uint64_t family;    // the same for all that came of one by fork()
};
#endif

// ru_maxrss: the most pages the address space had at once, in kilobytes
static inline uint64_t mem_maxrss_kb(struct mem *mem) {
    return __atomic_load_n(&mem->resident_peak, __ATOMIC_RELAXED) * (PAGE_SIZE / 1024);
}

#include "platform/host.h"
#if ISH_HOST_WINDOW
#include "platform/hostmem.h"
// The guest window: the low 4 GB of each address space mapped at
// mmu.fm_base, so that translated code (asbestos/guest-x86_64/xlat.c) reaches
// a guest address with no check. Private memory there is the guest's memory
// itself (pt entries point into the window); a fork copies it. Pages that
// aren't there fault, and their access goes the checked way.
#define FASTMEM 1
#define FM_PAGES ((page_t) 1 << 20)
// Maps pages at start in the window, flags as pt_map's: zeros, or what file
// has from offset (read in as they are first used). 0, or an error. 1: not
// there (no window, not all in it, or shared), for the caller to map them
// the usual way.
struct fd;
int pt_map_window(struct mem *mem, page_t start, pages_t pages, unsigned flags,
                  struct fd *file, int64_t offset);
// mmu.fm_want and no window yet: give the address space one, moving its
// pages in, and drop its translations. Takes the write lock.
void mem_window_migrate(struct mem *mem);
#endif

// Reads in the code at addr (and the page after, which a block may run
// into) if it is a window page not read in yet (FASTMEM). For the compiler,
// before it takes its lock: reading it in there would wait for the write
// lock while a thread holding mem->lock waits for the compiler's. The
// caller holds mem->lock once, as a reader.
void mmu_fill_lazy(struct mmu *mmu, addr_t addr);
// Nonzero while this thread compiles (asbestos/asbestos.c): a window page not
// read in yet reads as unmapped then, instead of waiting for the write lock.
extern __thread int mem_no_fill;

// Initialize the address space
void mem_init(struct mem *mem);
// Uninitialize the address space
void mem_destroy(struct mem *mem);
// Bump the memory-change generation (for page-backing mutations that bypass
// pt_map/pt_unmap, e.g. madvise MADV_DONTNEED in-place zeroing).
void mem_changed_pub(struct mem *mem);
// Return the pagetable entry for the given page
struct pt_entry *mem_pt(struct mem *mem, page_t page);
// How many of its anonymous pages the host has in memory: that were touched. Those
// that it has in common with `first` (mem_family) since a fork() do not count.
long mem_touched(struct mem *mem, struct mem *first);
uint64_t data_origin(struct data *data);
// Increment *page, skipping over unallocated page directories. Intended to be
// used as the incremenent in a for loop to traverse mappings.
void mem_next_page(struct mem *mem, page_t *page);

#define BYTES_ROUND_DOWN(bytes) (PAGE(bytes) << PAGE_BITS)
#define BYTES_ROUND_UP(bytes) (PAGE_ROUND_UP(bytes) << PAGE_BITS)

#define LEAK_DEBUG 0

struct data {
    void *data; // immutable
    size_t size; // also immutable
    atomic_uint refcount;
#ifdef FASTMEM
    // in its address space's window: pages go back to the window one by one
    // as they are unmapped, never shared with another one
    bool window;
    // the file P_LAZY pages come from, data->data's place in it
    struct fd *lazy_fd;
    int64_t lazy_off;
#endif

    // fork() where each side has pages of its own, that the host keeps in common
    // until one is written: the same number for both, 0 before (data_origin).
    uint64_t origin;

    // for display in /proc/pid/maps
    struct fd *fd;
    size_t file_offset;
    const char *name;
    // Memory that somebody else keeps (a device's mmap) is given back with this, not with munmap().
    void (*release)(void *owner);
    void *owner;
    // Guest module id + 1 for the ARM64 JIT (asbestos/guest-arm64/jit.c), 0
    // until looked up. Not under ISH_JIT: app code sees this struct too.
    int jit_mod;
#if ISH_OPT
    // The shadow region data lives in (kernel/sba.h), NULL for host memory.
    struct sba_region *sba;
    // Where the Hypervisor.framework VM sees data (kernel/hvf.c), 0 if not,
    // and the copy it sees when it cannot have the memory itself.
    uint64_t hvf_ipa;
    void *hvf_copy;
#endif
#if LEAK_DEBUG
    int pid;
    addr_t dest;
#endif
};
struct pt_entry {
    struct data *data;
    size_t offset;
    unsigned flags;
    struct list blocks[2];
};
// The entry's data object, read once. A mapper working under the read lock
// (pt_unmap_fast) takes it out from under the other readers, so one of them
// must not look at entry->data twice. Retired data objects stay allocated
// until the next write-locked change (mem_retired_release): one that was
// seen is good for as long as the read lock is held.
static inline struct data *pt_data(struct pt_entry *pt) {
    return pt == NULL ? NULL : __atomic_load_n(&pt->data, __ATOMIC_ACQUIRE);
}
// page flags
// P_READ and P_EXEC are ignored for now
#define P_READ (1 << 0)
#define P_WRITE (1 << 1)
#undef P_EXEC // defined in sys/proc.h on darwin
#define P_EXEC (1 << 2)
#define P_RWX (P_READ | P_WRITE | P_EXEC)
#define P_GROWSDOWN (1 << 3)
#define P_COW (1 << 4)
#define P_WRITABLE(flags) (flags & P_WRITE && !(flags & P_COW))

// mapping was created with pt_map_nothing
#define P_ANONYMOUS (1 << 6)
// mapping was created with MAP_SHARED, should not CoW
#define P_SHARED (1 << 7)
// W^X for the JIT: the page contains guest code that has been compiled into
// fiber blocks. While set, no TLB entry may be stamped writable for the page
// (translate_write_nofault refuses), so every guest store to it takes the
// mem_ptr write-miss path, which invalidates the page's compiled blocks and
// clears this flag (bumping mmu->changes) before the store is allowed to
// land. Set by mmu_mark_code_page when a block is compiled from the page.
#define P_CODE (1 << 8)
// FASTMEM: a window page of a file mapping not read in yet (mem_ptr does it)
#define P_LAZY (1 << 9)
// A private anonymous page that never could be accessed: nothing is in it, so
// giving it access is mapping it anew (pt_set_flags).
#define P_UNTOUCHED (1 << 10)

// MADV_DONTNEED of the private anonymous pages from start (at most pages):
// they read as zero again and the host gets its pages back, where the
// backing allows. How many pages it did, 0 if start must take the memset way.
// mem write-locked.
pages_t pt_discard_anon(struct mem *mem, page_t start, pages_t pages);
// Whether pt_discard_anon() can do page. mem locked.
bool pt_discardable(struct mem *mem, page_t page);
bool pt_is_hole(struct mem *mem, page_t start, pages_t pages);
page_t pt_find_hole(struct mem *mem, pages_t size);

// Reservation API is available for both x86 and ARM64 guests.
struct mem_reservation *mem_find_reservation(struct mem *mem, page_t page);
void mem_remove_reservations(struct mem *mem, page_t start, pages_t pages);

#ifdef GUEST_64BIT
int pt_map_lazy(struct mem *mem, page_t start, pages_t pages, unsigned flags);
// A lazy mapping of a host mapping (data->data, offset bytes in for start):
// entries are made as pages are used, LAZY_FILE_CLUSTER at a time. Takes a
// reference on data for the reservation.
int pt_map_lazy_data(struct mem *mem, page_t start, pages_t pages, unsigned flags, struct data *data, size_t offset);
// A shared file mapping of this many pages and more is mapped lazily.
#define LAZY_FILE_PAGES 0x10000
#define LAZY_FILE_CLUSTER 64
// A data for a host mapping, refcount 0: for pt_map_data / pt_map_lazy_data.
struct data *data_new(void *memory, size_t size);
// Drops a reference; the host mapping goes with the last one.
void data_release(struct data *data);
// pt_map, with an existing data (one reference per page is taken).
int pt_map_data(struct mem *mem, page_t start, pages_t pages, struct data *data, size_t offset, unsigned flags);
// Find a hole for a V8-style large reservation. Prefers addresses
// above 4GB so heap pointers are non-canonical in low 32 bits.
page_t pt_find_hole_for_reservation(struct mem *mem, pages_t size);
#endif

// Map memory + offset into fake memory, unmapping existing mappings. Takes
// ownership of memory. It will be freed with:
// munmap(memory, pages * PAGE_SIZE)
int pt_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags);
// Says that what is mapped at `page` is the file of `fd`, from `offset` on. For each mapping of a file, after the fd's mmap.
void mem_mapped_file(struct mem *mem, page_t page, struct fd *fd, size_t offset);
// Map empty space into fake memory
int pt_map_nothing(struct mem *mem, page_t page, pages_t pages, unsigned flags);
// Unmap fake memory, return -1 if any part of the range isn't mapped and 0 otherwise
int pt_unmap(struct mem *mem, page_t start, pages_t pages);
// Unmaps private anonymous shadow pages under the read lock (and map_lock),
// 1 if the range is not all such pages; see kernel/mmap.c mmap_fast.
int pt_unmap_fast(struct mem *mem, page_t start, pages_t pages);
// Releases what pt_unmap_fast() retired. mem write-locked.
void mem_retired_release(struct mem *mem);
// like pt_unmap but doesn't care if part of the range isn't mapped
int pt_unmap_always(struct mem *mem, page_t start, pages_t pages);

// [T-ish-cluster-commit] Commit the faulting page as part of an aligned,
// host-page-sized cluster so a 4KB guest page doesn't consume a whole 16KB
// host page. Degrades to a single-page commit whenever the cluster's other
// pages are already mapped or `same_flags` rejects them; on a 4KB-page host
// it is exactly pt_map_nothing(page, 1). Reports how many pages were actually
// committed via `committed_out` (NULL if not needed) so callers can keep
// anonymous-page accounting exact. Caller must hold mem->lock for WRITING.
int pt_map_cluster(struct mem *mem, page_t page, unsigned flags,
                   bool (*same_flags)(struct mem *mem, page_t page, void *ctx),
                   void *ctx, pages_t *committed_out);

// [T-ish-cluster-hitrate] Diagnostics: how often the cluster actually fires,
// and when it does not, why. Any out-param may be NULL.
void ish_cluster_stats(uint64_t *calls, uint64_t *full, uint64_t *single,
                       uint64_t *why_mapped, uint64_t *why_flags,
                       uint64_t *why_nocluster, uint64_t *why_enomem,
                       uint64_t *pages_committed);
// All anonymous host mmaps and the guest pages they backed, across every
// path — the denominator the cluster hit rate has to be read against.
void ish_anon_mmap_stats(uint64_t *mmaps, uint64_t *pages);
// Set the flags on memory
int pt_set_flags(struct mem *mem, page_t start, pages_t pages, int flags);
// Copy pages from src memory to dst memory using copy-on-write
int pt_copy_on_write(struct mem *src, struct mem *dst, page_t start, page_t pages);

// Must call with mem read-locked.
// Whether the page is mapped without any permission.
bool mem_no_access(struct mem *mem, addr_t addr);
void *mem_ptr(struct mem *mem, addr_t addr, int type);
int mem_segv_reason(struct mem *mem, addr_t addr);
// Whether addr is in a mapping of a file, and behind the file's last page: the
// file was cut, or never was that long. Touching it is SIGBUS on Linux.
bool mem_page_is_lost(struct mem *mem, addr_t addr);
bool mem_page_is_lost_locked(struct mem *mem, addr_t addr);   // the caller has the lock
// Where the guest has what the host has at `host`, with the lock. Looks at every page.
bool mem_find_host_addr(struct mem *mem, uintptr_t host, addr_t *addr);

// W^X code-page protection (see P_CODE). Both must be called with the mem
// read-locked (JIT context). mmu_mark_code_page marks the page as containing
// compiled code; returns 1 if the page transitioned to code (mmu->changes was
// bumped, staling every thread's cached writable TLB entry), 0 if it was
// already marked, -1 if the page isn't mapped (nothing to protect).
// mmu_code_page_intact reports whether the mark is still in place — a store
// that raced with compilation clears it.
int mmu_mark_code_page(struct mmu *mmu, page_t page);
bool mmu_code_page_intact(struct mmu *mmu, page_t page);

extern size_t real_page_size;

#endif
