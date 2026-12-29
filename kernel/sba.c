#include "util/macopt.h"
#if ISH_SBA   // util/macopt.h: nothing at all on iOS, nothing calls in
#ifdef __linux__
#define _GNU_SOURCE
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include "kernel/sba.h"
#include "fs/fd.h"
#include "kernel/memory.h"
#include "kernel/hvf.h"

// What differs between the hosts. On macOS the window is anonymous memory
// and the alias shares its pages by mach_vm_remap(); on Linux, which can't
// share anonymous pages between two places, the window and the alias both
// map one memfd (when there is an alias), so they share pages from the
// start: nothing to remap, and what gives a page back punches a hole in the
// file instead of mapping fresh memory over it.
#if !ISH_HVF
static inline bool hvf_on(void) { return false; }
static inline void hvf_region_remap(struct sba_region *r, uint64_t a, uint64_t b) { (void) r; (void) a; (void) b; }
static inline void hvf_region_free(struct sba_region *r) { (void) r; }
static inline void hvf_invalidate(struct mem *mem, page_t start, pages_t pages) { (void) mem; (void) start; (void) pages; }
#endif

// --- alias bookkeeping (struct sba_region synced/open): bits per host page ---
#define BITS_WORDS ((SBA_SPAN >> SBA_CHUNK_BITS) / 64)
static _Atomic uint64_t *bits_new(void) {
    // lazily backed: a bitmap of the whole window costs only what is touched
    void *p = mmap(NULL, BITS_WORDS * sizeof(uint64_t), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void bits_free(_Atomic uint64_t *b) {
    if (b)
        munmap(b, BITS_WORDS * sizeof(uint64_t));
}
// [a, b) shadow offsets, host page aligned
static void bits_set(_Atomic uint64_t *b, uint64_t a, uint64_t e, bool on) {
    if (b == NULL)
        return;
    for (uint64_t i = a >> SBA_CHUNK_BITS, n = e >> SBA_CHUNK_BITS; i < n;) {
        uint64_t w = i / 64, lo = i % 64, hi = n - w * 64 < 64 ? n - w * 64 : 64;
        uint64_t mask = (hi == 64 ? ~0ull : (1ull << hi) - 1) & ~((1ull << lo) - 1);
        if (on)
            atomic_fetch_or_explicit(&b[w], mask, memory_order_release);
        else
            atomic_fetch_and_explicit(&b[w], ~mask, memory_order_release);
        i = (w + 1) * 64;
    }
}
static bool bits_any(_Atomic uint64_t *b, uint64_t a, uint64_t e) {
    if (b == NULL)
        return true;
    for (uint64_t i = a >> SBA_CHUNK_BITS, n = e >> SBA_CHUNK_BITS; i < n;) {
        uint64_t w = i / 64, lo = i % 64, hi = n - w * 64 < 64 ? n - w * 64 : 64;
        uint64_t mask = (hi == 64 ? ~0ull : (1ull << hi) - 1) & ~((1ull << lo) - 1);
        if (atomic_load_explicit(&b[w], memory_order_acquire) & mask)
            return true;
        i = (w + 1) * 64;
    }
    return false;
}
static bool bits_all(_Atomic uint64_t *b, uint64_t a, uint64_t e) {
    if (b == NULL)
        return false;
    for (uint64_t i = a >> SBA_CHUNK_BITS, n = e >> SBA_CHUNK_BITS; i < n;) {
        uint64_t w = i / 64, lo = i % 64, hi = n - w * 64 < 64 ? n - w * 64 : 64;
        uint64_t mask = (hi == 64 ? ~0ull : (1ull << hi) - 1) & ~((1ull << lo) - 1);
        if ((atomic_load_explicit(&b[w], memory_order_acquire) & mask) != mask)
            return false;
        i = (w + 1) * 64;
    }
    return true;
}

// ISH_SBA_BITS=0: remap and close the alias every time, as if the bitmaps
// were not kept (a diagnostic).
static bool bits_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ISH_SBA_BITS");
        v = e ? atoi(e) != 0 : 1;
    }
    return v;
}

// The alias's protection of [p, p + len).
static void alias_protect(char *p, uint64_t len, bool read, bool write) {
#ifdef __APPLE__
    mach_vm_protect(mach_task_self(), (mach_vm_address_t) p, len, FALSE,
                    (read ? VM_PROT_READ : 0) | (write ? VM_PROT_WRITE : 0));
#else
    mprotect(p, len, (read ? PROT_READ : 0) | (write ? PROT_WRITE : 0));
#endif
}

// Fresh zero pages for the window's [a, a + len) (shadow offsets, host page
// aligned).
#ifdef __linux__
static bool filemap_any(struct sba_region *r, uint64_t a, uint64_t b);
static void filemap_give_back(struct sba_region *r, uint64_t a, uint64_t b, bool keep);
#endif

// [a, b) of the window (shadow offsets) gets pages, or the alias shows some:
// the scrub of the region, when it is recycled (region_scrub()), goes by
// these marks. Every path that puts memory in the window marks it (zero_range,
// base_fresh, sba_map_file, fork_copy, and resync/unsync for the alias, which
// everything that maps or unmaps shadow memory ends with); what native code
// may write is always a mapped page, so it is marked. Cleared by the scrub
// alone, when nothing refers to the region any more.
static void touch(struct sba_region *r, uint64_t a, uint64_t b) {
    if (b > SBA_SPAN)
        b = SBA_SPAN;
    if (a >= b)
        return;
    for (uint64_t i = a >> SBA_TOUCH_BITS, n = (b - 1) >> SBA_TOUCH_BITS; i <= n;) {
        uint64_t w = i / 64, lo = i % 64, hi = n / 64 == w ? n % 64 + 1 : 64;
        uint64_t mask = (hi == 64 ? ~0ull : (1ull << hi) - 1) & ~((1ull << lo) - 1);
        __atomic_fetch_or(&r->touched[w], mask, __ATOMIC_RELAXED);
        i = (w + 1) * 64;
    }
}

// The alias's [a, b) (shadow offsets, host pages) shows nothing any more:
// fresh address space that only faults.
static bool alias_fresh(struct sba_region *r, uint64_t a, uint64_t b) {
#ifdef __APPLE__
    return mmap(r->alias + a, b - a, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0) != MAP_FAILED;
#else
    alias_protect(r->alias + a, b - a, false, false);   // the hole punched took the pages
    return true;
#endif
}

static void base_fresh(struct sba_region *r, uint64_t a, uint64_t len) {
    touch(r, a, a + len);
    // the alias shows the old pages until resync()
    bits_set(r->synced, a & ~(SBA_CHUNK - 1), (a + len + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), false);
#ifdef __linux__
    if (r->fd >= 0) {
        if (filemap_any(r, a, a + len))
            filemap_give_back(r, a, a + len, false);
        fallocate(r->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t) a, (off_t) len);
        return;
    }
#endif
    mmap(r->base + a, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
}


static int sba_state = -1, fastmem_state = -1;
static _Atomic uint64_t st_calls, st_ok_rw, st_ok_r, st_unmapped, st_foreign, st_unreadable, st_raced, st_faults;

static _Atomic uint64_t st_scrubs, st_scrub_runs, st_scrub_mb, st_scrub_ns, st_pool_hits, st_pool_misses, st_pool_full;
static _Atomic uint64_t st_budget_full;
static _Atomic unsigned regions_live;   // regions holding address space: in use or in the pool
static unsigned regions_max(void);
static bool fastmem_on(void);   // below, with sba_on()

void sba_stats(void) {
    fprintf(stderr, "📊 SBA populate: calls %llu, rw %llu, r %llu | unmapped %llu, not shadow %llu, "
            "unreadable %llu, raced %llu | fastmem opens %llu\n", (unsigned long long) st_calls,
            (unsigned long long) st_ok_rw, (unsigned long long) st_ok_r, (unsigned long long) st_unmapped,
            (unsigned long long) st_foreign, (unsigned long long) st_unreadable, (unsigned long long) st_raced,
            (unsigned long long) st_faults);
    fprintf(stderr, "♻️  SBA pool: regions taken %llu, reserved %llu, scrubbed %llu (%llu runs, %llu MB, %llu us), full %llu\n",
            (unsigned long long) st_pool_hits, (unsigned long long) st_pool_misses, (unsigned long long) st_scrubs,
            (unsigned long long) st_scrub_runs, (unsigned long long) st_scrub_mb, (unsigned long long) (st_scrub_ns / 1000),
            (unsigned long long) st_pool_full);
    fprintf(stderr, "🧭 SBA budget: %u regions (%s), %u reserved now, %llu processes past it took the TLB path\n",
            regions_max(), fastmem_on() ? "320GB each" : "32GB each", (unsigned) atomic_load(&regions_live),
            (unsigned long long) st_budget_full);
}

// On by default; ISH_SBA=0 turns it off.
bool sba_on(void) {
    if (sba_state < 0) {
        const char *v = getenv("ISH_SBA");
        sba_state = !(v && v[0] == '0');
    }
    return sba_state;
}

static bool fastmem_on(void);

bool sba_fastmem(void) {
    return fastmem_on();
}

static bool fastmem_fits(void);

// Decided once, before there is any guest process or native code: the first
// sba_init() asks (jit_init() comes later and goes by the same answer).
static bool fastmem_on(void) {
    if (fastmem_state < 0) {
        const char *v = getenv("ISH_FASTMEM");
        // Not for guest code run in a VM (kernel/hvf.h): there the alias
        // would only be kept up to date for nothing.
        fastmem_state = !(v && v[0] == '0') && !hvf_on() && sba_on() && fastmem_fits();
    }
    return fastmem_state;
}

// Show the alias the window's host pages of [a, b) (shadow offsets, rounded
// out to host pages) again, closed: what it showed may have been replaced.
static void resync(struct sba_region *r, uint64_t a, uint64_t b) {
    touch(r, a, b);
    hvf_region_remap(r, a, b);
    if (r->alias == NULL || b <= a)
        return;
    a &= ~(SBA_CHUNK - 1);
    b = (b + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1);
    bool synced = bits_on() && bits_all(r->synced, a, b), open = !bits_on() || bits_any(r->open, a, b);
    if (synced && !open)
        return;   // shows these pages already, closed
#ifdef __APPLE__
    if (!synced) {
        mach_vm_address_t t = (mach_vm_address_t) (r->alias + a);
        vm_prot_t cur, max;
        if (mach_vm_remap(mach_task_self(), &t, b - a, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          (mach_vm_address_t) (r->base + a), FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
            fprintf(stderr, "SBA: alias remap failed at %#llx\n", (unsigned long long) a);
        bits_set(r->synced, a, b, true);
        // the remap left the new mapping closed (VM_PROT_NONE inherited)... not
        // relied on: closed below as before
    }
#endif
    // closed either way: an alias page that is not the window's only ever faults
    alias_protect(r->alias + a, b - a, false, false);
    bits_set(r->open, a, b, false);
}

// The alias's host pages of [a, b) let go of what they showed (released
// shadow memory stays resident while anything maps it); whatever maps them
// again resyncs them.
static void unsync(struct sba_region *r, uint64_t a, uint64_t b) {
    touch(r, a, b);
    hvf_region_remap(r, a, b);
    if (r->alias == NULL || b <= a)
        return;
    alias_fresh(r, a, b);
    bits_set(r->synced, a & ~(SBA_CHUNK - 1), (b + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), false);
    bits_set(r->open, a & ~(SBA_CHUNK - 1), (b + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), false);
}

// The caller changed what the window's [host, host + len) maps (not just
// what is in it): the alias shows it again whatever the bookkeeping said.
void sba_resync_host(struct mem *mem, void *host, size_t len) {
    if (mem->sba == NULL)
        return;
    uint64_t a = (uint64_t) ((char *) host - mem->sba->base);
    bits_set(mem->sba->synced, a & ~(SBA_CHUNK - 1), (a + len + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), false);
    resync(mem->sba, a, a + len);
}

#ifdef __linux__
// The file pages (sba.h: filemap): shadow offsets [a, b), host pages.
static bool filemap_bit(struct sba_region *r, uint64_t a) {
    uint64_t i = a >> PAGE_BITS;
    return (r->filemap[i / 64] >> (i % 64)) & 1;
}
static void filemap_set(struct sba_region *r, uint64_t a, uint64_t b, bool on) {
    for (uint64_t i = a >> PAGE_BITS; i < b >> PAGE_BITS; i++) {
        if (on)
            r->filemap[i / 64] |= 1ull << (i % 64);
        else if (r->filemap[i / 64])
            r->filemap[i / 64] &= ~(1ull << (i % 64));
    }
}
static bool filemap_any(struct sba_region *r, uint64_t a, uint64_t b) {
    if (r->filemap == NULL)
        return false;
    for (uint64_t i = a >> PAGE_BITS; i < b >> PAGE_BITS;) {
        if (i % 64 == 0 && i + 64 <= b >> PAGE_BITS) {
            if (r->filemap[i / 64])
                return true;
            i += 64;
            continue;
        }
        if ((r->filemap[i / 64] >> (i % 64)) & 1)
            return true;
        i++;
    }
    return false;
}

// The memfd again at shadow offsets [a, a + len), in the window and
// (closed) in the alias.
static bool memfd_back(struct sba_region *r, uint64_t a, uint64_t len) {
    return mmap(r->base + a, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, r->fd,
                (off_t) a) != MAP_FAILED &&
           mmap(r->alias + a, len, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, r->fd, (off_t) a) != MAP_FAILED;
}

// The file pages of [a, b) go back to the memfd, with what they hold (keep)
// or not.
static void filemap_give_back(struct sba_region *r, uint64_t a, uint64_t b, bool keep) {
    uint64_t p = a;
    while (p < b) {
        if (!filemap_bit(r, p)) {
            p += PAGE_SIZE;
            continue;
        }
        uint64_t run = p;
        while (p < b && filemap_bit(r, p))
            p += PAGE_SIZE;
        size_t len = p - run;
        void *save = keep ? malloc(len) : NULL;
        if (save)
            memcpy(save, r->base + run, len);
        if (!memfd_back(r, run, len))
            abort();   // the window would be neither
        if (save) {
            memcpy(r->base + run, save, len);
            free(save);
        } else {
            fallocate(r->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t) run, (off_t) len);
        }
        filemap_set(r, run, p, false);
    }
}
#endif

static bool page_range(struct mem *mem, page_t start, pages_t pages, uint64_t *a, uint64_t *b) {
    if (mem->sba == NULL)
        return false;
    *a = (uint64_t) start << PAGE_BITS;
    *b = ((uint64_t) start + pages) << PAGE_BITS;
    if (*a >= SBA_SPAN)
        return false;
    if (*b > SBA_SPAN || *b < *a)
        *b = SBA_SPAN;
    return true;
}

void sba_materialize(struct mem *mem, page_t start, pages_t pages) {
#ifdef __linux__
    uint64_t a, b;
    if (page_range(mem, start, pages, &a, &b) && filemap_any(mem->sba, a, b))
        filemap_give_back(mem->sba, a, b, true);
#else
    (void) mem; (void) start; (void) pages;
#endif
}

void sba_reset(struct mem *mem, page_t start, pages_t pages) {
#ifdef __linux__
    uint64_t a, b;
    if (page_range(mem, start, pages, &a, &b) && filemap_any(mem->sba, a, b))
        filemap_give_back(mem->sba, a, b, false);
#else
    (void) mem; (void) start; (void) pages;
#endif
}

bool sba_map_file(struct mem *mem, void *host, size_t len, int real_fd, off_t off, bool writable) {
    struct sba_region *r = mem->sba;
    uint64_t a = (uint64_t) ((char *) host - r->base);
    touch(r, a, a + len);
#ifdef __linux__
    if (r->fd >= 0) {
        if (writable || r->filemap == NULL)
            return false;
        if (mmap(host, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, real_fd, off) == MAP_FAILED)
            return false;
        if (mmap(r->alias + a, len, PROT_NONE, MAP_PRIVATE | MAP_FIXED, real_fd, off) == MAP_FAILED) {
            if (!memfd_back(r, a, len))
                abort();
            return false;
        }
        filemap_set(r, a, a + len, true);
        return true;
    }
#endif
    (void) writable;
    if (mmap(host, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, real_fd, off) == MAP_FAILED)
        return false;
    // the window maps the file now: the alias shows the old pages until resync()
    bits_set(r->synced, a & ~(SBA_CHUNK - 1), (a + len + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), false);
    resync(r, a, a + len);
    return true;
}

#define ALIAS_SPAN (SBA_GUARD + SBA_SPAN + SBA_CHUNK + SBA_GUARD)
#define WINDOW_SPAN (SBA_MAP_ENTRIES + SBA_SPAN + SBA_CHUNK)   // [map][window][one chunk of slack]

static void *reserve(size_t size, int prot) {
#ifdef __APPLE__
    // 64TB and up, as the hint says (sba.h SBA_HIGH_HINT); the kernel falls
    // back to anywhere by itself when nothing fits above it
    void *p = mmap((void *) SBA_HIGH_HINT, size, prot, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED)
        return p;
#endif
    return mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
}

// How many regions may hold address space at once, in use or pooled. Each
// is 320GB with fastmem (32GB without), address space only, so a few hundred
// processes alive at the same time -- a build, a test with 300 sleeps --
// would take all 127TB a macOS process has, and mmap would fail for
// everyone, libmalloc included. The budget is the largest power of two one
// reservation gets, about half of the address space (64TB where addresses
// are 47 bits: 200 fastmem processes; 256GB at 39 bits: 8 windows).
// Processes past it take the TLB path, as without SBA, until a region is
// freed. ISH_SBA_MAX=<n> sets the number.
static unsigned regions_max(void) {
    static _Atomic int v = -1;
    int n = atomic_load(&v);
    if (n >= 0)
        return (unsigned) n;
    const char *e = getenv("ISH_SBA_MAX");
    if (e != NULL && atol(e) >= 0) {
        n = atol(e) > 1000000 ? 1000000 : (int) atol(e);
    } else {
        uint64_t va = 0;
#ifdef __APPLE__
        // Asked, not probed as below: reserving 64TB and giving it back takes
        // macOS 80 to 190ms, and every ish did it as it started. A quarter of
        // the address space, what the probe came to with this process's first
        // reservations (SBA_HIGH_HINT) in the middle of it: 32TB, 102 fastmem
        // processes.
        task_vm_info_data_t info;
        mach_msg_type_number_t got = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &got) == KERN_SUCCESS &&
                got >= TASK_VM_INFO_REV2_COUNT && info.max_address > 2)
            va = 1ull << (62 - __builtin_clzll(info.max_address - 1));
#endif
        for (int bits = 48; va == 0 && bits >= 32; bits--) {
            // anywhere, not reserve(): a probe of the whole space, not of what is above the hint
            void *p = mmap(NULL, 1ull << bits, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (p != MAP_FAILED) {
                munmap(p, 1ull << bits);
                va = 1ull << bits;
                break;
            }
        }
        uint64_t per = WINDOW_SPAN + (fastmem_on() ? ALIAS_SPAN : 0);
        uint64_t count = va / per;
        n = count > 1000000 ? 1000000 : (int) count;
    }
    atomic_store(&v, n);
    return (unsigned) n;
}

// fastmem without an alias (no window, or the remap failed): one that only
// faults, so native code takes the TLB path for everything. Reserved by
// fastmem_fits(), so it is there whenever fastmem is on.
static char *dead_alias;

// Whether the host has the address space fastmem takes: 288GB for the dead
// alias, then 320GB a process. It does not where addresses are 39 bits
// (512GB in all, common for arm64 kernels; the first 288GB alone fail when
// the random layout splits them), nor under a ulimit -v. Room for a few
// processes is asked for (a shell, what it runs, a pipe): one without an
// alias takes the TLB path for everything, which costs more than the byte
// map does for all of them.
#define FASTMEM_MIN_PROCS 4
static bool fastmem_fits(void) {
    char *dead = reserve(ALIAS_SPAN, PROT_NONE);
    int err = errno;
    unsigned n = 0;
    void *al[FASTMEM_MIN_PROCS], *win[FASTMEM_MIN_PROCS];
    if (dead != MAP_FAILED) {
        for (; n < FASTMEM_MIN_PROCS; n++) {
            win[n] = reserve(WINDOW_SPAN, PROT_READ | PROT_WRITE);
            al[n] = win[n] == MAP_FAILED ? MAP_FAILED : reserve(ALIAS_SPAN, PROT_NONE);
            if (al[n] == MAP_FAILED) {
                err = errno;
                if (win[n] != MAP_FAILED)
                    munmap(win[n], WINDOW_SPAN);
                break;
            }
        }
        for (unsigned i = 0; i < n; i++) {
            munmap(win[i], WINDOW_SPAN);
            munmap(al[i], ALIAS_SPAN);
        }
    }
    if (n == FASTMEM_MIN_PROCS) {
        dead_alias = dead + SBA_GUARD;
        return true;
    }
    if (dead != MAP_FAILED)
        munmap(dead, ALIAS_SPAN);
    fprintf(stderr, "⚠️  SBA: fastmem off, not enough address space (%s: %s): memory accesses are checked one by one (slower)\n",
            dead == MAP_FAILED ? "no 288GB reservation" : "no room for 4 processes of 320GB", strerror(err));
    return false;
}

// Without fastmem, native code looks at the byte map right below the window
// before it uses the window. A process that got no window has this one, which
// allows nothing. Never written; not const, which would put its 8MB of zeroes
// into the binary.
static char closed_map[SBA_MAP_ENTRIES + 1];

static void no_window(struct mem *mem) {
    mem->mmu.sba_map = NULL;
    mem->mmu.sba_base = closed_map + SBA_MAP_ENTRIES;
    mem->mmu.sba_xbase = fastmem_on() ? dead_alias : NULL;
}

// A region of its own for an address space: the window reserved, the alias
// (fastmem) and the bitmaps with it. NULL (said once) if the host has no
// room.
static struct sba_region *region_new(void) {
#ifdef __linux__
    int fd = -1;
    if (fastmem_on()) {
        fd = (int) syscall(SYS_memfd_create, "ish-sba", 1u /* MFD_CLOEXEC */);
        if (fd >= 0 && ftruncate(fd, (off_t) (SBA_SPAN + SBA_CHUNK)) < 0) {
            close(fd);
            fd = -1;
        }
    }
#endif
    // Address space only: the map's pages and the shadow's are committed as
    // they are touched. The chunk of slack is for accesses the map lets start
    // in the last page.
    size_t size = WINDOW_SPAN;
    char *p = reserve(size, PROT_READ | PROT_WRITE);
    if (p == MAP_FAILED) {
        static atomic_flag said = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&said))
            fprintf(stderr, "⚠️  SBA: no address space for a process's window (%s): its memory accesses take the TLB path (slowest)\n",
                    strerror(errno));
#ifdef __linux__
        if (fd >= 0)
            close(fd);
#endif
        return NULL;
    }
    struct sba_region *r = calloc(1, sizeof(*r));
    if (r == NULL) {
        munmap(p, size);
#ifdef __linux__
        if (fd >= 0)
            close(fd);
#endif
        return NULL;
    }
    r->base = p + SBA_MAP_ENTRIES;
    r->alias = NULL;
    r->refs = 1;
    r->hvf_blk = NULL;
    r->fd = -1;
    r->filemap = NULL;
    r->synced = r->open = NULL;
#ifdef __linux__
    // fastmem: the window and the alias, both the memfd
    if (fd >= 0) {
        void *g = reserve(ALIAS_SPAN, PROT_NONE);
        void *a = g == MAP_FAILED ? MAP_FAILED : (char *) g + SBA_GUARD;
        if (a != MAP_FAILED && mmap(r->base, SBA_SPAN + SBA_CHUNK, PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_FIXED | MAP_NORESERVE, fd, 0) != MAP_FAILED &&
                mmap(a, SBA_SPAN + SBA_CHUNK, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, fd, 0) != MAP_FAILED) {
            r->alias = a;
            r->fd = fd;
            void *bits = mmap(NULL, SBA_SPAN >> (PAGE_BITS + 3), PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            r->filemap = bits == MAP_FAILED ? NULL : bits;
        } else {
            // the window anonymous again, no alias
            mmap(r->base, SBA_SPAN + SBA_CHUNK, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
            if (g != MAP_FAILED)
                munmap(g, SBA_GUARD + SBA_SPAN + SBA_CHUNK + SBA_GUARD);
            close(fd);
        }
    }
#else
    if (fastmem_on()) {
        // Closed address space to begin with: whatever puts memory in the
        // window shows it to the alias (resync()), closed, and pt_map()
        // opens it (sba_open()).
        void *a = reserve(ALIAS_SPAN, PROT_NONE);
        if (a != MAP_FAILED)
            r->alias = (char *) a + SBA_GUARD;
    }
#endif
    if (r->alias) {
        r->synced = bits_new();
        r->open = bits_new();
    }
    atomic_fetch_add(&regions_live, 1);
    return r;
}

static void region_free(struct sba_region *r) {
    hvf_region_free(r);
    atomic_fetch_sub(&regions_live, 1);
    munmap(r->base - SBA_MAP_ENTRIES, SBA_MAP_ENTRIES + SBA_SPAN + SBA_CHUNK);
    if (r->alias)
        munmap(r->alias - SBA_GUARD, SBA_GUARD + SBA_SPAN + SBA_CHUNK + SBA_GUARD);
    bits_free(r->synced);
    bits_free(r->open);
#ifdef __linux__
    if (r->fd >= 0)
        close(r->fd);
    if (r->filemap)
        munmap(r->filemap, SBA_SPAN >> (PAGE_BITS + 3));
#endif
    free(r);
}

// --- the pool: regions whose address space died, scrubbed, for the next ---
// Unmapping a region's 320GB of address space and reserving another's were
// the biggest fixed costs of a fork, an exec and an exit (half the CPU of
// a loop of them, 0.5ms a process). The pages a region ever got are known
// (touched): a region put back is made as new there alone -- fresh zero
// pages in the window, the alias closed, the bookkeeping cleared -- on the
// reaper thread, and kept for the next address space. ISH_SBA_POOL=<n>
// sets how many are kept (address space only, resident memory goes with
// the scrub), 0 recycles none (every region is unmapped as before).
#define POOL_DEFAULT 8
#define POOL_MAX 64
static unsigned pool_max(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("ISH_SBA_POOL");
        long n = e ? atol(e) : POOL_DEFAULT;
        v = n < 0 ? 0 : n > POOL_MAX ? POOL_MAX : (int) n;
    }
    return (unsigned) v;
}

// Regions a VM maps (kernel/hvf.c) or a memfd backs (Linux fastmem) are
// unmapped as before: their pages are tied to more than the window. One
// without an alias while fastmem is on (its reservation failed) too, so a
// taker never gets less than a new region would be.
static bool region_poolable(struct sba_region *r) {
    if (hvf_on() || r->hvf_blk != NULL || r->fd >= 0 || r->filemap != NULL)
        return false;
    return r->alias != NULL || !fastmem_on();
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t) t.tv_sec * 1000000000ull + (uint64_t) t.tv_nsec;
}

// A region with runs of touched blocks all over is unmapped whole instead:
// a scrub costs a few map calls a run, the unmap pays for the pages once.
#define SCRUB_MAX_RUNS 2048

// The region as new where its marks say so: fresh zero pages in the window
// (one chunk past each run too: a store that starts in the last page of a
// mapping may reach the page after it, the window's chunk of slack
// included), the alias fresh and closed, the synced/open bits and the
// byte map cleared, the marks cleared. False when a map call failed or
// there is too much to do: the caller unmaps the region then.
static bool region_scrub(struct sba_region *r) {
    uint64_t *t = r->touched;
    unsigned runs = 0;
    for (uint64_t w = 0; w < SBA_TOUCH_WORDS; w++) {
        uint64_t v = t[w], below = w ? t[w - 1] >> 63 : 0;
        runs += (unsigned) __builtin_popcountll(v & ~((v << 1) | below));   // bits that start a run
    }
    if (runs > SCRUB_MAX_RUNS)
        return false;
    uint64_t t0 = now_ns(), mb = 0;
    uint8_t *map = (uint8_t *) (r->base - SBA_MAP_ENTRIES);
    const uint64_t n = SBA_SPAN >> SBA_TOUCH_BITS;
    for (uint64_t i = 0; i < n;) {
        uint64_t w = i / 64, v = t[w] & ~((1ull << (i % 64)) - 1);
        if (v == 0) {
            i = (w + 1) * 64;
            continue;
        }
        uint64_t lo = w * 64 + (uint64_t) __builtin_ctzll(v), hi = lo + 1;
        while (hi < n) {
            // whole words of marks at once
            if (hi % 64 == 0 && t[hi / 64] == ~0ull) {
                hi += 64;
                continue;
            }
            if (!((t[hi / 64] >> (hi % 64)) & 1))
                break;
            hi++;
        }
        uint64_t a = lo << SBA_TOUCH_BITS, b = hi << SBA_TOUCH_BITS;   // b <= SBA_SPAN
        if (mmap(r->base + a, b + SBA_CHUNK - a, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return false;
        if (r->alias != NULL && !alias_fresh(r, a, b))
            return false;
        bits_set(r->synced, a, b, false);
        bits_set(r->open, a, b, false);
        memset(map + (a >> SBA_MAP_BITS), 0, (size_t) ((b - a) >> SBA_MAP_BITS));
        mb += hi - lo;
        i = hi;
    }
    memset(t, 0, sizeof(r->touched));
    st_scrubs++;
    st_scrub_runs += runs;
    st_scrub_mb += mb;
    st_scrub_ns += now_ns() - t0;
    return true;
}

// Unmapping a region's address space takes long enough (more so with the
// alias, protected a host page at a time) to show in every exit and exec,
// and so does a scrub: a thread of its own does either.
static pthread_mutex_t reap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t reap_cond = PTHREAD_COND_INITIALIZER;
static struct sba_region *reap_list[64];
static unsigned reap_n;
static bool reaper_started;
static struct sba_region *pool[POOL_MAX];   // scrubbed, as new
static unsigned pool_n;

static void *reaper(void *arg) {
    (void) arg;
    pthread_mutex_lock(&reap_lock);
    for (;;) {
        while (reap_n == 0)
            pthread_cond_wait(&reap_cond, &reap_lock);
        struct sba_region *r = reap_list[--reap_n];
        bool keep = pool_n < pool_max() && region_poolable(r);
        pthread_mutex_unlock(&reap_lock);
        if (keep && region_scrub(r)) {
            pthread_mutex_lock(&reap_lock);
            if (pool_n < pool_max()) {
                pool[pool_n++] = r;
                r = NULL;
            } else {
                st_pool_full++;
            }
            pthread_mutex_unlock(&reap_lock);
        }
        if (r != NULL)
            region_free(r);
        pthread_mutex_lock(&reap_lock);
    }
    return NULL;
}

// A scrubbed region from the pool, or NULL.
static struct sba_region *pool_take(void) {
    if (pool_max() == 0)
        return NULL;
    pthread_mutex_lock(&reap_lock);
    struct sba_region *r = pool_n > 0 ? pool[--pool_n] : NULL;
    pthread_mutex_unlock(&reap_lock);
    if (r != NULL) {
        st_pool_hits++;
        r->refs = 1;
    } else {
        st_pool_misses++;
    }
    return r;
}

void sba_init(struct mem *mem) {
    mem->sba = NULL;
    mem->sba_dying = false;
    mem->sba_keep = false;
    no_window(mem);
    if (!sba_on())
        return;
#ifdef __linux__
    if (sysconf(_SC_PAGESIZE) != (long) SBA_CHUNK)
        return;   // a host page the size sba.h has in mind, or no window
#endif
    struct sba_region *r = pool_take();
    if (r == NULL) {
        if (atomic_load(&regions_live) >= regions_max()) {
            // the budget (regions_max()): this process goes without, as if
            // ISH_SBA=0, and gets a region when one is freed and it execs
            st_budget_full++;
            static atomic_flag said = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&said))
                fprintf(stderr, "⚠️  SBA: %u regions hold the address space budget: processes past them take the TLB path (slowest) until some exit\n",
                        regions_max());
            return;
        }
        r = region_new();
    }
    if (r == NULL)
        return;
    mem->sba = r;
    mem->mmu.sba_base = r->base;
    mem->mmu.sba_map = (uint8_t *) (r->base - SBA_MAP_ENTRIES);
    if (r->alias)
        mem->mmu.sba_xbase = r->alias;
}

void sba_region_put(struct sba_region *r) {
    if (r == NULL || atomic_fetch_sub(&r->refs, 1) != 1)
        return;
    pthread_mutex_lock(&reap_lock);
    if (!reaper_started) {
        pthread_t t;
        reaper_started = pthread_create(&t, NULL, reaper, NULL) == 0;
        if (reaper_started)
            pthread_detach(t);
    }
    if (reaper_started && reap_n < sizeof(reap_list) / sizeof(reap_list[0])) {
        reap_list[reap_n++] = r;
        pthread_cond_signal(&reap_cond);
        r = NULL;
    }
    pthread_mutex_unlock(&reap_lock);
    if (r != NULL)   // the reaper is behind: do it here
        region_free(r);
}

void sba_destroy(struct mem *mem) {
    // the map goes with the region, which data objects of a forked child
    // may still hold
    no_window(mem);
    sba_region_put(mem->sba);
    mem->sba = NULL;
}

// A run of whole chunks this long or shorter is zeroed in place and, when
// it is unmapped, kept: the mmap calls of fresh pages (and of the alias
// letting go of them) are worth more than writing or holding a few pages.
// A process's small mappings come and go at the same few addresses (a
// malloc arena, a thread's stack). ISH_SBA_SMALL=<KB> moves the limit, 0
// turns it off.
static uint64_t sba_small(void) {
    static int64_t v = -1;
    if (v < 0) {
        const char *e = getenv("ISH_SBA_SMALL");
        v = e ? atoll(e) << 10 : 64 << 10;
    }
    return (uint64_t) v;
}

// Whether the whole chunks [a, b) (shadow offsets) are such a run. Not with
// file pages on Linux (sba.h: filemap): the window and the alias map the file
// each for itself, so zeroes written to the one never show in the other, and
// native code read the old file instead (apk crashed there every time).
static bool keep_in_place(struct sba_region *r, uint64_t a, uint64_t b) {
#ifdef __linux__
    if (r->fd >= 0 && filemap_any(r, a, b))
        return false;
#else
    (void) r;
#endif
    return b - a <= sba_small();
}

// Fresh zero pages for the whole chunks of [a, b) (shadow offsets), zeroes
// written into the partial ones.
static void zero_range(struct sba_region *r, uint64_t a, uint64_t b) {
    char *base = r->base;
    touch(r, a, b);
    uint64_t lo = (a + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1), hi = b & ~(SBA_CHUNK - 1);
    if (lo >= hi || keep_in_place(r, lo, hi)) {
        memset(base + a, 0, b - a);
    } else {
        memset(base + a, 0, lo - a);
        base_fresh(r, lo, hi - lo);
        memset(base + hi, 0, b - hi);
    }
    // the partial host pages too: released before, the alias let go of them
    resync(r, a, b);
}

void *sba_place(struct mem *mem, page_t start, pages_t pages) {
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    return mem->sba == NULL || pages == 0 || b > SBA_SPAN || b < a ? NULL : mem->sba->base + a;
}

void *sba_anon_around(struct mem *mem, page_t start, pages_t pages, uint64_t lo, uint64_t hi, struct sba_region **region) {
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    if (lo > 0)
        zero_range(mem->sba, a, a + lo);
    if (a + hi < b)
        zero_range(mem->sba, a + hi, b);
    atomic_fetch_add(&mem->sba->refs, 1);
    *region = mem->sba;
    return mem->sba->base + a;
}

void sba_zero(struct mem *mem, void *host, size_t len) {
    uint64_t a = (uint64_t) ((char *) host - mem->sba->base);
    zero_range(mem->sba, a, a + len);
}

void *sba_anon(struct mem *mem, page_t start, pages_t pages, struct sba_region **region) {
    if (mem->sba == NULL || pages == 0)
        return NULL;
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    if (b > SBA_SPAN || b < a)
        return NULL;
    zero_range(mem->sba, a, b);
    atomic_fetch_add(&mem->sba->refs, 1);
    *region = mem->sba;
    return mem->sba->base + a;
}

void sba_discard(struct mem *mem, page_t start, pages_t pages) {
    if (mem->sba == NULL || pages == 0)
        return;
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    if (b > SBA_SPAN || b < a)
        return;
    zero_range(mem->sba, a, b);
}

// The first page in [page, end) with a page table entry, or end: past the
// table's empty subtrees (mem_next_page()), which a reservation of gigabytes
// mostly is.
static page_t next_mapped(struct mem *mem, page_t page, page_t end) {
    for (; page < end; mem_next_page(mem, &page))
        if (mem_pt(mem, page) != NULL)
            return page;
    return end;
}

void sba_release(struct mem *mem, page_t start, pages_t pages) {
    if (mem->sba == NULL)
        return;
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    if (a >= SBA_SPAN)
        return;
    if (b > SBA_SPAN || b < a)
        b = SBA_SPAN;
    // [T-ish-sparse-walks] Every whole chunk holding no mapped page goes
    // back, a run at a time: the chunks up to the next mapped page are such a
    // run. (Looking at each page of each chunk made chromium's munmaps of
    // its multi-GB reservations 14% of its start-up.)
    uint64_t lim = (b + SBA_CHUNK - 1) & ~(uint64_t) (SBA_CHUNK - 1);
    uint64_t c = a & ~(uint64_t) (SBA_CHUNK - 1);
    while (c < lim) {
        page_t n = next_mapped(mem, (page_t) (c >> PAGE_BITS), (page_t) (lim >> PAGE_BITS));
        uint64_t busy = n == (page_t) (lim >> PAGE_BITS) ? lim :
                        ((uint64_t) n << PAGE_BITS) & ~(uint64_t) (SBA_CHUNK - 1);
        if (busy > c) {
            if (keep_in_place(mem->sba, c, busy)) {
                // kept (zeroed when mapped again); the alias's pages were
                // closed by sba_invalidate() and still are the window's
                hvf_region_remap(mem->sba, c, busy);
            } else {
                base_fresh(mem->sba, c, busy - c);
                unsync(mem->sba, c, busy);
            }
        }
        c = busy + SBA_CHUNK;
    }
}

void sba_invalidate(struct mem *mem, page_t start, pages_t pages) {
    uint8_t *map = mem->mmu.sba_map;
    if (map == NULL || mem->sba_dying)
        return;
    hvf_invalidate(mem, start, pages);
    uint64_t a = (uint64_t) start << PAGE_BITS;
    if (a >= SBA_SPAN)
        return;
    uint64_t b = ((uint64_t) start + pages) << PAGE_BITS;
    if (b > SBA_SPAN || b < a)
        b = SBA_SPAN;
    // A page's byte is only ever set while it is mapped (sba_populate()), and
    // every change clears it: past 1MB, clear those of the mapped pages
    // only, skipping the empty subtrees of a sparse reservation.
    if ((b - a) >> SBA_MAP_BITS <= 256) {
        for (uint64_t p = a >> SBA_MAP_BITS; p < b >> SBA_MAP_BITS; p++)
            if (map[p])
                __atomic_store_n(&map[p], 0, __ATOMIC_RELEASE);
    } else {
        page_t end = (page_t) (b >> SBA_MAP_BITS);
        for (page_t p = next_mapped(mem, (page_t) (a >> SBA_MAP_BITS), end); p < end;
                p = next_mapped(mem, p + 1, end))
            if (map[p])
                __atomic_store_n(&map[p], 0, __ATOMIC_RELEASE);
    }
    // fastmem: close the alias's host pages that hold any of them
    if (mem->sba->alias) {
        a &= ~(SBA_CHUNK - 1);
        b = (b + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1);
        if (!bits_on() || bits_any(mem->sba->open, a, b)) {
            alias_protect(mem->sba->alias + a, b - a, false, false);
            bits_set(mem->sba->open, a, b, false);
        }
    }
}

struct sba_fork {
    struct mem *src, *dst;
    // src data object -> dst data object (open addressing)
    unsigned cap, n;
    struct data **from, **to;
    // chunk runs to copy, merged as pages arrive in order
    uint64_t run_lo, run_hi;
#ifdef __linux__
    // a run of the parent's file pages (filemap), mapped from the file again
    // in the child: [file_lo, file_hi) from file_off of file_fd
    uint64_t file_lo, file_hi;
    off_t file_off;
    int file_fd;
#endif
};

struct sba_fork *sba_fork_begin(struct mem *src, struct mem *dst) {
    if (src->sba == NULL || dst->sba == NULL)
        return NULL;
    struct sba_fork *f = calloc(1, sizeof(*f));
    if (f == NULL)
        return NULL;
    f->src = src;
    f->dst = dst;
    f->cap = 1024;
    f->from = calloc(f->cap, sizeof(*f->from));
    f->to = calloc(f->cap, sizeof(*f->to));
    if (f->from == NULL || f->to == NULL) {
        free(f->from);
        free(f->to);
        free(f);
        return NULL;
    }
    return f;
}

#ifndef __APPLE__
static bool is_zero(const char *page, size_t size) {
    const uint64_t *word = (const uint64_t *) page;
    for (size_t i = 0; i < size / sizeof(*word); i += 4)
        if (word[i] | word[i + 1] | word[i + 2] | word[i + 3])
            return false;
    return true;
}

static void copy_pages(char *d, const char *s, size_t len) {
    for (; len >= SBA_CHUNK; d += SBA_CHUNK, s += SBA_CHUNK, len -= SBA_CHUNK)
        if (!is_zero(s, SBA_CHUNK))
            memcpy(d, s, SBA_CHUNK);
}

// Linux has no copy-on-write copy of memory at another place: a copy, but only of what
// was used. The child's memory is new, so all zeros, and a program may have mapped much
// that it never touched: to read that takes a page for each, and to write it another.
static void copy_used(const struct sba_region *from, struct sba_region *to, uint64_t lo, uint64_t hi) {
    char *d = to->base;
    const char *s = from->base;
    if (from->fd >= 0) {
        // The memfd knows, whoever put it there (the alias has page tables of its own).
        for (uint64_t at = lo; at < hi;) {
            off_t data = lseek(from->fd, (off_t) at, SEEK_DATA), hole = data < 0 ? -1 : lseek(from->fd, data, SEEK_HOLE);
            if (data < 0 && errno == ENXIO)
                break;
            if (hole < 0) {
                copy_pages(d + at, s + at, hi - at);
                break;
            }
            if ((uint64_t) data >= hi)
                break;
            at = (uint64_t) data & ~(SBA_CHUNK - 1);
            uint64_t end = ((uint64_t) hole + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1);
            copy_pages(d + at, s + at, (end > hi ? hi : end) - at);
            at = end;
        }
        for (uint64_t at = lo; from->filemap != NULL && at < hi; at += SBA_CHUNK)
            if (filemap_bit(from, at))      // a file's page in place of the memfd's
                copy_pages(d + at, s + at, SBA_CHUNK);
        return;
    }
    static _Atomic int pagemap = -2;    // -1: this host has none
    if (pagemap == -2) {
        int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC), none = -2;
        if (!atomic_compare_exchange_strong(&pagemap, &none, fd) && fd >= 0)
            close(fd);
    }
    while (lo < hi) {
        uint64_t is[512];
        size_t pages = (hi - lo) / SBA_CHUNK;
        if (pages > sizeof(is) / sizeof(*is))
            pages = sizeof(is) / sizeof(*is);
        const ssize_t size = pages * sizeof(*is);
        if (pagemap < 0 || pread(pagemap, is, size, (off_t) ((uintptr_t) (s + lo) / SBA_CHUNK * sizeof(*is))) != size) {
            copy_pages(d + lo, s + lo, hi - lo);
            return;
        }
        for (size_t i = 0; i < pages; i++, lo += SBA_CHUNK)
            if (is[i] >> 62)    // in memory, or in the swap
                copy_pages(d + lo, s + lo, SBA_CHUNK);
    }
}
#endif

static void fork_copy(struct sba_fork *f) {
    if (f->run_lo >= f->run_hi)
        return;
    touch(f->dst->sba, f->run_lo, f->run_hi);
#ifdef __APPLE__
    char *s = f->src->sba->base + f->run_lo, *d = f->dst->sba->base + f->run_lo;
    size_t len = f->run_hi - f->run_lo;
    // A copy-on-write mapping of the parent's pages. mach_vm_copy() copies
    // them outright when the alias (fastmem) shares them.
    mach_vm_address_t t = (mach_vm_address_t) d;
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &t, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                      (mach_vm_address_t) s, TRUE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS &&
            mach_vm_copy(mach_task_self(), (mach_vm_address_t) s, len, (mach_vm_address_t) d) != KERN_SUCCESS)
        memcpy(d, s, len);
#else
    copy_used(f->src->sba, f->dst->sba, f->run_lo, f->run_hi);
#endif
    resync(f->dst->sba, f->run_lo, f->run_hi);
    f->run_lo = f->run_hi = 0;
}

#ifdef __linux__
static void fork_file(struct sba_fork *f) {
    if (f->file_lo >= f->file_hi)
        return;
    struct sba_region *d = f->dst->sba;
    if (!sba_map_file(f->dst, d->base + f->file_lo, f->file_hi - f->file_lo, f->file_fd, f->file_off, false))
        memcpy(d->base + f->file_lo, f->src->sba->base + f->file_lo, f->file_hi - f->file_lo);
    f->file_lo = f->file_hi = 0;
}
#endif

static bool fork_grow(struct sba_fork *f) {
    unsigned cap = f->cap * 2;
    struct data **from = calloc(cap, sizeof(*from)), **to = calloc(cap, sizeof(*to));
    if (from == NULL || to == NULL) {
        free(from);
        free(to);
        return false;
    }
    for (unsigned i = 0; i < f->cap; i++) {
        if (f->from[i] == NULL)
            continue;
        unsigned h = (unsigned) (((uintptr_t) f->from[i] >> 4) * 2654435761u) & (cap - 1);
        while (from[h] != NULL)
            h = (h + 1) & (cap - 1);
        from[h] = f->from[i];
        to[h] = f->to[i];
    }
    free(f->from);
    free(f->to);
    f->from = from;
    f->to = to;
    f->cap = cap;
    return true;
}

struct data *sba_fork_page(struct sba_fork *f, struct data *sd, page_t page) {
    if (f == NULL || sd->sba != f->src->sba)
        return NULL;
    if (2 * (f->n + 1) > f->cap && !fork_grow(f))
        return NULL;
    unsigned h = (unsigned) (((uintptr_t) sd >> 4) * 2654435761u) & (f->cap - 1);
    while (f->from[h] != NULL && f->from[h] != sd)
        h = (h + 1) & (f->cap - 1);
    struct data *dd = f->to[h];
    if (dd == NULL) {
        dd = malloc(sizeof(*dd));
        if (dd == NULL)
            return NULL;
        data_origin(sd);
        *dd = *sd;
        dd->data = f->dst->sba->base + ((char *) sd->data - f->src->sba->base);
        dd->refcount = 0;
        dd->sba = f->dst->sba;
        dd->hvf_ipa = 0;
        dd->hvf_copy = NULL;
        atomic_fetch_add(&dd->sba->refs, 1);
        if (dd->fd != NULL)
            dd->fd = fd_retain(dd->fd);
        f->from[h] = sd;
        f->to[h] = dd;
        f->n++;
    }
    // the page's host page, merged with the run before it
    uint64_t lo = ((uint64_t) page << PAGE_BITS) & ~(SBA_CHUNK - 1), hi = lo + SBA_CHUNK;
#ifdef __linux__
    // A file page: the child maps the file there too (it holds what the
    // file does, never having been writable).
    if (f->src->sba->filemap && f->dst->sba->filemap && sd->fd != NULL && filemap_bit(f->src->sba, lo)) {
        off_t off = (off_t) sd->file_offset + (off_t) ((f->src->sba->base + lo) - (char *) sd->data);
        if (f->file_lo < f->file_hi && f->file_hi == lo && f->file_fd == sd->fd->real_fd &&
                f->file_off + (off_t) (lo - f->file_lo) == off) {
            f->file_hi = hi;
        } else {
            fork_file(f);
            f->file_lo = lo;
            f->file_hi = hi;
            f->file_fd = sd->fd->real_fd;
            f->file_off = off;
        }
        return dd;
    }
#endif
    if (lo <= f->run_hi && hi >= f->run_lo && f->run_lo < f->run_hi) {
        if (hi > f->run_hi)
            f->run_hi = hi;
    } else {
        fork_copy(f);
        f->run_lo = lo;
        f->run_hi = hi;
    }
    return dd;
}

void sba_fork_finish(struct sba_fork *f) {
    if (f == NULL)
        return;
    fork_copy(f);
#ifdef __linux__
    fork_file(f);
#endif
    free(f->from);
    free(f->to);
    free(f);
}

// What native code may do at page p through the window (SBA_R | SBA_W), mem
// read-locked.
static uint8_t page_rights(struct mem *mem, page_t p) {
    struct pt_entry *e = mem_pt(mem, p);
    struct data *d = pt_data(e);   // once: pt_unmap_fast() may be taking it out
    if (d == NULL) {
        st_unmapped++;
        return 0;
    }
    if (d->sba != mem->sba ||
            (char *) d->data + e->offset != mem->mmu.sba_base + ((uint64_t) p << PAGE_BITS)) {
        st_foreign++;
        return 0;
    }
    // Readable as the TLB path has it: any mapped page but PROT_NONE ones
    // (stack pages are P_WRITE | P_GROWSDOWN, without P_READ).
    unsigned flags = __atomic_load_n(&e->flags, __ATOMIC_ACQUIRE);
    if (!(flags & (P_READ | P_WRITE | P_EXEC))) {
        st_unreadable++;
        return 0;
    }
    if ((flags & P_WRITE) && !(flags & (P_COW | P_CODE)))
        return SBA_R | SBA_W;
    return SBA_R;
}

// fastmem: what the alias page of the host page at shadow offset c may
// allow: the rights all its mapped guest pages have. A page with nothing
// mapped does not count -- the end of a mapping is rarely a host page's, so
// counting it would close the last host page of most mappings, a thread's
// stack top and its TLS among them -- unless something maps it on a fault:
// a reservation (committed on first touch) or the page below a stack (the
// stack grows a whole host page at a time, see mem_ptr()). An access there
// then reads the window's zeroes instead of faulting, as it would on a host
// with 16KB pages; whatever maps the page later zeroes it first.
static uint8_t chunk_rights(struct mem *mem, uint64_t c) {
    uint8_t v = SBA_R | SBA_W;
    bool any = false, hole = false;
    page_t first = (page_t) (c >> PAGE_BITS), end = first + (page_t) (SBA_CHUNK >> PAGE_BITS);
    for (page_t p = first; p < end && v; p++) {
        struct pt_entry *e = mem_pt(mem, p);
        if (e == NULL) {
            hole = true;
            if (mem_find_reservation(mem, p) != NULL)
                v = 0;
            continue;
        }
        // above a hole, a stack would grow into it
        if (hole && (e->flags & P_GROWSDOWN))
            v = 0;
        v &= page_rights(mem, p);
        any = true;
    }
    if (hole && v) {
        struct pt_entry *e = mem_pt(mem, end);
        if (e != NULL && (e->flags & P_GROWSDOWN) && mem_pt(mem, end - 1) == NULL)
            v = 0;
    }
    return any ? v : 0;
}

void sba_open(struct mem *mem, page_t start, pages_t pages) {
    struct sba_region *r = mem->sba;
    if (r == NULL || r->alias == NULL || mem->sba_dying)
        return;
    uint64_t a = (uint64_t) start << PAGE_BITS, b = ((uint64_t) start + pages) << PAGE_BITS;
    if (a >= SBA_SPAN)
        return;
    if (b > SBA_SPAN || b < a)
        b = SBA_SPAN;
    a &= ~(SBA_CHUNK - 1);
    b = (b + SBA_CHUNK - 1) & ~(SBA_CHUNK - 1);
    // runs of host pages with the same rights, one protect each
    uint64_t run = a;
    uint8_t rv = chunk_rights(mem, a);
    for (uint64_t c = a + SBA_CHUNK; c <= b; c += SBA_CHUNK) {
        uint8_t v = c < b ? chunk_rights(mem, c) : 0xff;
        if (v == rv)
            continue;
        if (rv) {
            bits_set(r->open, run, c, true);   // before the protect: never open and unmarked
            alias_protect(r->alias + run, c - run, true, rv & SBA_W);
        }
        run = c;
        rv = v;
    }
}

#define FASTMEM_RUN 16   // host pages opened at most on each side of a fault

int sba_fault(struct mem *mem, uint64_t addr, bool write) {
    struct sba_region *r = mem->sba;
    if (r == NULL || r->alias == NULL || addr >= SBA_SPAN + SBA_CHUNK)
        return 0;
    uint8_t need = write ? SBA_R | SBA_W : SBA_R;
    uint64_t c = addr & ~(SBA_CHUNK - 1);
    if (c >= SBA_SPAN)
        return 0;
    uint8_t v = chunk_rights(mem, c);
    if ((v & need) != need)
        return 0;   // not allowed, or a host page shared with less accessible guest pages
    // open the run of host pages around it with the same rights in one go
    uint64_t lo = c, hi = c + SBA_CHUNK;
    for (int i = 0; i < FASTMEM_RUN && lo > 0 && chunk_rights(mem, lo - SBA_CHUNK) == v; i++)
        lo -= SBA_CHUNK;
    for (int i = 0; i < FASTMEM_RUN && hi < SBA_SPAN && chunk_rights(mem, hi) == v; i++)
        hi += SBA_CHUNK;
    bits_set(r->open, lo, hi, true);   // before the protect: never open and unmarked
#ifdef __APPLE__
    vm_prot_t prot = v & SBA_W ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ;
    if (mach_vm_protect(mach_task_self(), (mach_vm_address_t) (r->alias + lo), hi - lo, FALSE, prot) != KERN_SUCCESS)
        return 0;
#else
    if (mprotect(r->alias + lo, hi - lo, v & SBA_W ? PROT_READ | PROT_WRITE : PROT_READ) != 0)
        return 0;
#endif
    // Marking a page as code runs under the read lock too: it sets P_CODE,
    // then closes the alias. Seen now, close again; not seen yet, its close
    // comes after ours.
    for (uint64_t x = lo; x < hi; x += SBA_CHUNK) {
        if (chunk_rights(mem, x) != v) {
            alias_protect(r->alias + lo, hi - lo, false, false);
            return 0;
        }
    }
    st_faults++;
    return 1;
}

// TLB miss on addr: let native code at the page if it is ours.
void sba_populate(struct mmu *mmu, addr_t addr) {
    uint8_t *map = mmu->sba_map;
    if (map == NULL || addr >= SBA_SPAN)
        return;
    uint64_t idx = addr >> SBA_MAP_BITS;
    if ((map[idx] & (SBA_R | SBA_W)) == (SBA_R | SBA_W))
        return;
    struct mem *mem = container_of(mmu, struct mem, mmu);
    st_calls++;
    read_wrlock(&mem->lock);
    uint64_t gen = __atomic_load_n(&mmu->changes, __ATOMIC_ACQUIRE);
    uint8_t v = page_rights(mem, (page_t) idx);
    if (v) {
        __atomic_store_n(&map[idx], v, __ATOMIC_RELEASE);
        // A change while we looked (code-page marking runs under the read
        // lock) may have made this stale.
        if (__atomic_load_n(&mmu->changes, __ATOMIC_ACQUIRE) != gen) {
            __atomic_store_n(&map[idx], 0, __ATOMIC_RELEASE);
            st_raced++;
        } else if (v & SBA_W) {
            st_ok_rw++;
        } else {
            st_ok_r++;
        }
    }
    read_wrunlock(&mem->lock);
}

#endif
