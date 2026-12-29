#ifndef KERNEL_SBA_H
#define KERNEL_SBA_H

// Shadow-backed address space (SBA): the private memory of an address space
// below SBA_SPAN lives in one host reservation, guest page A at host address
// base + A, so native code reaches it with an add instead of the software
// TLB (asbestos/guest-arm64/jit.c: tlb_lookup()). Anonymous mappings are
// carved out of the shadow, private file mappings are host mappings of the
// file placed there (or copies, where offsets do not line up), pages that
// mprotect makes accessible move in, and fork gives the child a host
// copy-on-write copy of the parent's shadow.
//
// A byte map right below the window, one byte per guest page, says which
// pages native code may read (SBA_R) or write (SBA_W) that way: mapped from
// the shadow with those permissions, not copy-on-write, not holding compiled
// code. Everything else -- shared mappings, PROT_NONE, the vdso, addresses
// above the window -- takes the TLB path as before, whose misses also fill
// the map (sba_populate()); every page table change clears it first.
// On by default (macOS, Linux arm64), ISH_SBA=0 turns it off.

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/mman.h>
#include "emu/mmu.h"

#define SBA_BITS 35          // the window: guest addresses below 32GB
#define SBA_SPAN (1ull << SBA_BITS)
#ifdef __APPLE__
#define SBA_CHUNK_BITS 14    // host page: what sba_release() can give back
#else
#define SBA_CHUNK_BITS 12    // Linux: 4KB host pages (sba_init() checks)
#endif
#define SBA_CHUNK (1ull << SBA_CHUNK_BITS)
// fastmem: PROT_NONE guard on both sides of the alias, so native code may
// check a base register once and add a bounded offset or index to it
// (asbestos/guest-arm64/jit.c window_check()): what lands in a guard faults
// into the TLB path. Address space only.
#define SBA_GUARD_BITS 37
#define SBA_GUARD (1ull << SBA_GUARD_BITS)
// macOS: where the regions and other big host mappings go (kernel/sba.c
// reserve(), kernel/memory.c): the kernel takes the lowest hole at or above
// a hint, and anywhere when nothing fits there. libmalloc's xzone (macOS
// 15+) keeps a large segment's address in 31 bits of pages, 32TB, and traps
// on one above that: the lowest fit gives it one once a hundred regions of
// 320GB have filled the space below. So the low half of the address space
// is left to it.
#define SBA_HIGH_HINT (1ull << 46)
// Anonymous host memory for a guest mapping that is not in the window: big
// ones (a V8 cage, a Go arena, a sandbox reserve gigabytes of address space
// each, and every process has its own) go up there with the regions on
// macOS, the rest where the kernel puts them.
static inline void *sba_host_anon(size_t size, int prot) {
#ifdef __APPLE__
    if (size >= (256u << 20)) {
        void *p = mmap((void *) SBA_HIGH_HINT, size, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED)
            return p;
    }
#endif
    return mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
#define SBA_MAP_BITS 12      // map granularity: a guest page
#define SBA_MAP_ENTRIES (SBA_SPAN >> SBA_MAP_BITS)   // the map sits right below the window
#define SBA_R 1
#define SBA_W 2
// Recycling (sba.c: the pool): a bit per SBA_TOUCH of the window that ever
// got pages, in the window or shown by the alias. Address space only
// otherwise, so a region whose address space died is scrubbed there alone
// and handed to the next one (sba_init()) instead of being unmapped and
// reserved again, 320GB at a time.
#define SBA_TOUCH_BITS 20
#define SBA_TOUCH (1ull << SBA_TOUCH_BITS)
#define SBA_TOUCH_WORDS ((SBA_SPAN >> SBA_TOUCH_BITS) / 64)

struct mem;

// One per address space, referenced by the data objects that live in it,
// which can outlive the address space for a moment (a racing munmap).
struct sba_region {
    char *base;
    // fastmem (ISH_FASTMEM=0 turns it off): the same memory again, for native
    // code, protected as the guest pages allow, 16KB at a time. A host fault
    // there opens the page (sba_fault()) or sends the access the slow way.
    // NULL when off.
    char *alias;
    // Linux: the memfd behind the window and the alias, -1 if none (the
    // window is anonymous memory then, and there is no alias)
    int fd;
    // Linux, with the memfd: a bit a page for the pages that are a private
    // mapping of a file in both the window and the alias instead
    // (sba_map_file()). Never writable, so the two stay the same; whatever
    // makes them writable or puts other memory there first gives them back
    // to the memfd.
    uint64_t *filemap;
    // fastmem bookkeeping, a bit a host page (SBA_CHUNK) of the window:
    // synced: the alias shows the window's page (resync() done since it was
    // last replaced or let go); open: the alias page may be accessible
    // (sba_open()/sba_fault() opened it since it was last closed). Both
    // conservative, so a redundant remap or close is the worst miss: without
    // them every anonymous mmap remapped its alias range and every munmap
    // closed it, mach calls that were a twentieth of a python start.
    _Atomic uint64_t *synced, *open;
    _Atomic int refs;
    // Where the Hypervisor.framework VM sees each 2MB of the window
    // (kernel/hvf.c): its block of guest physical addresses, 0 if none.
    uint32_t *hvf_blk;
    // What the scrub of a recycled region has to do (SBA_TOUCH_BITS): set
    // by whatever puts pages in the window or remaps the alias, by shadow
    // offset, while the region is in use; cleared only by the scrub, once
    // nothing refers to it.
    uint64_t touched[SBA_TOUCH_WORDS];
};

bool sba_on(void);
// fastmem: the window's alias for native code; off with ISH_FASTMEM=0 and
// where guest code runs in a VM (kernel/hvf.h), whose threads that get no
// vCPU run in the JIT without it.
bool sba_fastmem(void);
void sba_init(struct mem *mem);
void sba_destroy(struct mem *mem);
// Zeroed shadow memory for [start, start + pages), or NULL if the range is
// not eligible. *region gets a reference for the data object.
void *sba_anon(struct mem *mem, page_t start, pages_t pages, struct sba_region **region);
// The same in two steps, for memory that a file will be mapped over in part:
// where it will be (NULL as sba_anon()), and then all but the bytes [lo, hi) of
// it zeroed. Those are the caller's, by sba_map_file() or sba_zero().
void *sba_place(struct mem *mem, page_t start, pages_t pages);
void *sba_anon_around(struct mem *mem, page_t start, pages_t pages, uint64_t lo, uint64_t hi, struct sba_region **region);
void sba_zero(struct mem *mem, void *host, size_t len);
void sba_region_put(struct sba_region *r);
// [start, start + pages) was unmapped: give back the host pages of the
// shadow that hold no mapped page any more. mem write-locked.
void sba_release(struct mem *mem, page_t start, pages_t pages);
// MADV_DONTNEED on private anonymous pages of the window [start, start +
// pages): they read as zero again and the whole host pages among them go
// back to the system, instead of being zeroed in place (which keeps them,
// and dirties pages never touched). mem write-locked.
void sba_discard(struct mem *mem, page_t start, pages_t pages);
// Native code must not use the window for these pages any more.
void sba_invalidate(struct mem *mem, page_t start, pages_t pages);
// fork: the child gets its own copy of each shadow page (host copy-on-write,
// mach_vm_copy) instead of sharing it copy-on-write in the page table, so
// neither side loses the window. sba_fork_page() hands out the child's data
// object for a page of src_data (NULL: not shadow memory, share it as
// before); sba_fork_finish() copies what was handed out.
struct sba_fork;
struct data;
struct sba_fork *sba_fork_begin(struct mem *src, struct mem *dst);
struct data *sba_fork_page(struct sba_fork *f, struct data *src_data, page_t page);
void sba_fork_finish(struct sba_fork *f);
void sba_stats(void);
// fastmem: native code faulted at guest address addr (a store if write).
// mem read-locked (the thread runs guest code). 1: the alias now allows the
// access, run it again; 0: take the TLB path for it.
int sba_fault(struct mem *mem, uint64_t addr, bool write);
// fastmem: [start, start + pages) was just mapped or changed: let native code
// at the host pages it now may use, before it faults on them. mem
// write-locked.
void sba_open(struct mem *mem, page_t start, pages_t pages);
// fastmem: the host pages of [host, host + len) in the window were replaced
// (a file mapped there): show the alias the new ones.
void sba_resync_host(struct mem *mem, void *host, size_t len);
// [host, host + len) in the window (host pages) becomes a private mapping of
// real_fd from off, for a private file mapping. False if it can't (the
// window there is as before) or must not be: on Linux a mapping that is
// writable (it would no longer be the alias's), so the caller reads the
// file in instead.
bool sba_map_file(struct mem *mem, void *host, size_t len, int real_fd, off_t off, bool writable);
// Linux: the pages of [start, start + pages) that are a file
// (sba_map_file()) go back to the window's own memory. sba_materialize()
// keeps what they hold, sba_reset() doesn't. mem write-locked.
void sba_materialize(struct mem *mem, page_t start, pages_t pages);
void sba_reset(struct mem *mem, page_t start, pages_t pages);
// A hole of `pages` in the window above 4GB (BAD_PAGE if none): where large
// reservations and NORESERVE mappings hinted at far addresses go (V8's heap
// pages), instead of anywhere in the 48-bit space. mem write-locked.
page_t sba_find_hole(struct mem *mem, pages_t pages);

#endif
