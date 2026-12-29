// mmap() on Windows' virtual memory.
//
// Three differences matter. Memory counts against the system's limit when it
// is committed, not when it is touched: large mappings are only reserved here,
// and an exception handler commits what is touched. Address space comes in
// pieces of 64 KB: single pages, which copy-on-write asks for by the thousand,
// come from a pool. A view of a file cannot reach past the file's end: what
// lies there is ordinary memory put after it.
//
// Protection is not applied: ish checks the guest's own page tables on every
// access, and only asks the host as a second line.
#include "platform/nt/nt.h"
#include <memoryapi.h>
#include <psapi.h>
#include <stdio.h>

#define PAGE 4096ull
#define GRANULARITY 65536ull
#define LAZY_FROM (256 * 1024)
#define ROUND(n, to) (((n) + (to) - 1) & ~((to) - 1))

// Reserved ranges, by address. Read by the exception handler of any thread, on any access.
struct range { char *start, *end; };
static SRWLOCK ranges_lock = SRWLOCK_INIT;
static struct range *ranges;
static unsigned range_count, range_room;

// The first range that ends after p.
static unsigned range_at(const char *p) {
    unsigned low = 0, high = range_count;
    while (low < high) {
        unsigned mid = (low + high) / 2;
        if (ranges[mid].end <= p)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}
static void range_add(char *start, size_t size) {
    AcquireSRWLockExclusive(&ranges_lock);
    if (range_count == range_room) {
        range_room = range_room ? range_room * 2 : 256;
        ranges = realloc(ranges, range_room * sizeof(*ranges));
    }
    unsigned i = range_at(start);
    memmove(&ranges[i + 1], &ranges[i], (range_count - i) * sizeof(*ranges));
    ranges[i] = (struct range) {start, start + size};
    range_count++;
    ReleaseSRWLockExclusive(&ranges_lock);
}
static void range_remove(char *start) {
    AcquireSRWLockExclusive(&ranges_lock);
    unsigned i = range_at(start);
    if (i < range_count && ranges[i].start == start) {
        range_count--;
        memmove(&ranges[i], &ranges[i + 1], (range_count - i) * sizeof(*ranges));
    }
    ReleaseSRWLockExclusive(&ranges_lock);
}

// Commits the pages around p if it is in a reserved range. Committing what is committed does nothing.
static bool commit_at(char *p) {
    AcquireSRWLockShared(&ranges_lock);
    unsigned i = range_at(p);
    bool ours = i < range_count && ranges[i].start <= p;
    if (ours) {
        char *from = (char *) ((uintptr_t) p & ~(GRANULARITY - 1)), *to = from + GRANULARITY;
        if (from < ranges[i].start)
            from = ranges[i].start;
        if (to > ranges[i].end)
            to = ranges[i].end;
        ours = VirtualAlloc(from, (size_t) (to - from), MEM_COMMIT, PAGE_READWRITE) != NULL;
        if (!ours)      // close to the limit: just the page
            ours = VirtualAlloc((void *) ((uintptr_t) p & ~(PAGE - 1)), PAGE, MEM_COMMIT, PAGE_READWRITE) != NULL;
    }
    ReleaseSRWLockShared(&ranges_lock);
    return ours;
}

// The interpreter for arm64 hosts reaches guest memory directly, and a page may go while
// it does. Its handler for that is the one it set for SIGSEGV; it changes where to go on.
static bool as_signal(EXCEPTION_POINTERS *e) {
#if defined(__aarch64__)
    struct px_sigaction action;
    px_sigaction(PX_SIGSEGV, NULL, &action);
    if (action.sa_sigaction == NULL)
        return false;
    CONTEXT *c = e->ContextRecord;
    struct px_ucontext uc;
    memcpy(uc.uc_mcontext.regs, c->X, sizeof(uc.uc_mcontext.regs));     // fp and lr are 29 and 30 there too
    uc.uc_mcontext.sp = c->Sp;
    uc.uc_mcontext.pc = c->Pc;
    uc.uc_mcontext.pstate = c->Cpsr;
    uc.uc_mcontext.esr = (uint64_t) (e->ExceptionRecord->ExceptionInformation[0] == 1) << 6;
    px_siginfo_t info = {.si_signo = PX_SIGSEGV, .si_addr = (void *) e->ExceptionRecord->ExceptionInformation[1]};
    action.sa_sigaction(PX_SIGSEGV, &info, &uc);
    memcpy(c->X, uc.uc_mcontext.regs, sizeof(uc.uc_mcontext.regs));
    c->Sp = uc.uc_mcontext.sp;
    c->Pc = uc.uc_mcontext.pc;
    return true;
#else
    (void) e;
    return false;
#endif
}

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e) {
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != (DWORD) EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] > 1)
        return EXCEPTION_CONTINUE_SEARCH;
    DWORD error = GetLastError();
    bool ok = commit_at((char *) r->ExceptionInformation[1]) || as_signal(e);
    SetLastError(error);
    return ok ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

void nt_memory_init(void) {
    AddVectoredExceptionHandler(1, on_exception);
}

void nt_touch(const void *buf, size_t size, bool write) {
    (void) write;
    if (size == 0 || range_count == 0)
        return;
    char *p = (char *) buf, *end = p + size;
    AcquireSRWLockShared(&ranges_lock);
    for (unsigned i = range_at(p); i < range_count && ranges[i].start < end; i++) {
        char *from = p > ranges[i].start ? (char *) ((uintptr_t) p & ~(PAGE - 1)) : ranges[i].start;
        char *to = end < ranges[i].end ? (char *) ROUND((uintptr_t) end, PAGE) : ranges[i].end;
        VirtualAlloc(from, (size_t) (to - from), MEM_COMMIT, PAGE_READWRITE);
    }
    ReleaseSRWLockShared(&ranges_lock);
}

// Single pages: blocks of 4 MB, each with the list of its free pages. The first pages hold the
// block's own data.
#define BLOCK (4ull << 20)
#define BLOCK_PAGES (BLOCK / PAGE)
#define BLOCK_MAGIC 0x6b636f6c62686973ull
struct block {
    uint64_t magic;
    struct block *next, *prev;      // of those with room
    unsigned used, free_count;
    unsigned committed;             // pages from the start that were ever used, the block's own included
    uint16_t free[BLOCK_PAGES];
};
#define BLOCK_FIRST (ROUND(sizeof(struct block), PAGE) / PAGE)
static SRWLOCK blocks_lock = SRWLOCK_INIT;
static struct block *blocks;
static unsigned blocks_unused;     // at most one is kept
// The addresses a block may be at, so that no other pointer is taken for one.
static uint64_t block_set[1 << 13];     // bits, by address / BLOCK, folded
static bool block_known(uintptr_t base) {
    uint64_t i = base / BLOCK % (sizeof(block_set) * 8);
    return block_set[i / 64] >> i % 64 & 1;
}

static void *page_alloc(void) {
    AcquireSRWLockExclusive(&blocks_lock);
    struct block *b = blocks;
    if (b == NULL) {
        MEM_ADDRESS_REQUIREMENTS aligned = {.Alignment = BLOCK};
        MEM_EXTENDED_PARAMETER parameter = {.Type = MemExtendedParameterAddressRequirements, .Pointer = &aligned};
        b = VirtualAlloc2(NULL, NULL, BLOCK, MEM_RESERVE, PAGE_READWRITE, &parameter, 1);
        if (b == NULL || VirtualAlloc(b, BLOCK_FIRST * PAGE, MEM_COMMIT, PAGE_READWRITE) == NULL) {
            ReleaseSRWLockExclusive(&blocks_lock);
            return NULL;
        }
        b->magic = BLOCK_MAGIC;
        b->committed = BLOCK_FIRST;
        uint64_t i = (uintptr_t) b / BLOCK % (sizeof(block_set) * 8);
        block_set[i / 64] |= 1ull << i % 64;
        blocks = b;
        blocks_unused++;
    }
    char *page;
    bool clean = false;
    if (b->free_count != 0) {
        page = (char *) b + b->free[--b->free_count] * PAGE;
    } else {
        page = (char *) b + b->committed * PAGE;
        if (b->committed % 16 == 0 || b->committed == BLOCK_FIRST) {
            unsigned end = (b->committed / 16 + 1) * 16;
            if (VirtualAlloc(page, (end - b->committed) * PAGE, MEM_COMMIT, PAGE_READWRITE) == NULL) {
                ReleaseSRWLockExclusive(&blocks_lock);
                return NULL;
            }
        }
        b->committed++;
        clean = true;
    }
    if (b->used++ == 0)
        blocks_unused--;
    if (b->free_count == 0 && b->committed == BLOCK_PAGES) {
        blocks = b->next;
        if (blocks != NULL)
            blocks->prev = NULL;
        b->next = b->prev = NULL;
    }
    ReleaseSRWLockExclusive(&blocks_lock);
    return clean ? page : memset(page, 0, PAGE);
}

static bool page_free(char *page) {
    uintptr_t base = (uintptr_t) page & ~(BLOCK - 1);
    if (!block_known(base))
        return false;
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(page, &info, sizeof(info)) == 0 || info.AllocationBase != (void *) base || ((struct block *) base)->magic != BLOCK_MAGIC)
        return false;
    struct block *b = (struct block *) base;
    AcquireSRWLockExclusive(&blocks_lock);
    bool full = b->free_count == 0 && b->committed == BLOCK_PAGES;
    b->free[b->free_count++] = (uint16_t) ((uintptr_t) (page - base) / PAGE);
    if (full) {
        b->next = blocks;
        b->prev = NULL;
        if (blocks != NULL)
            blocks->prev = b;
        blocks = b;
    }
    if (--b->used == 0 && blocks_unused++ != 0) {
        blocks_unused--;
        if (b->prev != NULL)
            b->prev->next = b->next;
        else
            blocks = b->next;
        if (b->next != NULL)
            b->next->prev = b->prev;
        b->magic = 0;
        VirtualFree(b, 0, MEM_RELEASE);
    }
    ReleaseSRWLockExclusive(&blocks_lock);
    return true;
}

static void *map_anonymous(size_t size, int prot) {
    if (size <= PAGE && prot != 0)
        return page_alloc();
    bool lazy = size >= LAZY_FROM || prot == 0;
    char *p = VirtualAlloc(NULL, size, lazy ? MEM_RESERVE : MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p != NULL && lazy)
        range_add(p, size);
    return p;
}

static void *map_file(struct nt_ofd *ofd, size_t size, int flags, int64_t off) {
    LARGE_INTEGER file_size;
    AcquireSRWLockShared(&ofd->io);
    BOOL sized = GetFileSizeEx(ofd->handle, &file_size);
    ReleaseSRWLockShared(&ofd->io);
    if (!sized)
        return NULL;
    int64_t in_file = file_size.QuadPart - off;
    if (in_file < 0)
        in_file = 0;
    if ((uint64_t) in_file > size)
        in_file = (int64_t) size;
    bool shared = flags & PX_MAP_SHARED, writable = (ofd->flags & PX_O_ACCMODE) == PX_O_RDWR;

    // A small private mapping is a copy: it takes no section, which would keep the file from being
    // cut short, and is about as fast.
    if (!shared && in_file <= 128 * 1024) {
        char *p = map_anonymous(ROUND(size, PAGE), PX_PROT_READ);
        if (p == NULL)
            return NULL;
        for (int64_t done = 0; done < in_file;) {
            ssize_t n = nt_file_read(ofd, p + done, (size_t) (in_file - done), off + done);
            if (n <= 0)
                break;
            done += n;
        }
        return p;
    }
    if (in_file == 0 && shared && size > 0) {
        // Wholly past the end, where Linux would raise SIGBUS.
        return map_anonymous(ROUND(size, PAGE), PX_PROT_READ);
    }
    AcquireSRWLockShared(&ofd->io);
    HANDLE section = CreateFileMappingW(ofd->handle, NULL, shared ? writable ? PAGE_READWRITE : PAGE_READONLY : PAGE_WRITECOPY, 0, 0, NULL);
    ReleaseSRWLockShared(&ofd->io);
    if (section == NULL)
        return NULL;
    int64_t slack = off % (int64_t) GRANULARITY;        // a view starts at a multiple
    size_t exact = (size_t) (in_file + slack);         // a view may not say more than there is, not even up to the page
    size_t view_size = ROUND(exact, PAGE), whole = (size_t) ROUND(size + (size_t) slack, PAGE);
    ULONG page_prot = shared ? writable ? PAGE_READWRITE : PAGE_READONLY : PAGE_WRITECOPY;
    char *p = NULL;
    if (view_size >= whole) {
        p = MapViewOfFile3(section, NULL, NULL, (ULONG64) (off - slack), exact, 0, page_prot, NULL, 0);
    } else {
        // The view, and memory behind it: one placeholder split in two.
        char *hole = VirtualAlloc2(NULL, NULL, whole, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
        if (hole != NULL && VirtualFree(hole, view_size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            p = MapViewOfFile3(section, NULL, hole, (ULONG64) (off - slack), exact, MEM_REPLACE_PLACEHOLDER, page_prot, NULL, 0);
            if (p == NULL || VirtualAlloc2(NULL, hole + view_size, whole - view_size, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) == NULL) {
                if (p != NULL)
                    UnmapViewOfFile(p);
                else
                    VirtualFree(hole, 0, MEM_RELEASE);
                VirtualFree(hole + view_size, 0, MEM_RELEASE);
                p = NULL;
            } else {
                range_add(hole + view_size, whole - view_size);
            }
        }
    }
    DWORD error = GetLastError();
    CloseHandle(section);
    SetLastError(error);
    return p == NULL ? NULL : p + slack;
}

void *px_mmap(void *addr, size_t size, int prot, int flags, int fd, int64_t off) {
    (void) addr;
    if (size == 0 || (flags & PX_MAP_FIXED)) {
        errno = EINVAL;     // MAP_FIXED: over a mapping made here. Nothing needs it, see realfs_mmap().
        return (void *) -1;
    }
    void *p;
    if (flags & PX_MAP_ANONYMOUS) {
        p = map_anonymous(ROUND(size, PAGE), prot);
    } else {
        struct nt_ofd *ofd = nt_get(fd);
        if (ofd == NULL)
            return (void *) -1;
        if (ofd->kind != NT_FILE) {
            nt_put(ofd);
            errno = ENODEV;
            return (void *) -1;
        }
        p = map_file(ofd, size, flags, off);
        nt_put(ofd);
    }
    if (p == NULL) {
        errno = ENOMEM;
        return (void *) -1;
    }
    return p;
}

int px_munmap(void *addr, size_t size) {
    char *p = addr, *end = p + ROUND(size, PAGE);
    if (size <= PAGE && page_free(p))
        return 0;
    while (p < end) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(p, &info, sizeof(info)) == 0 || info.State == MEM_FREE)
            return fail(EINVAL);
        char *base = info.AllocationBase, *next = base;
        MEMORY_BASIC_INFORMATION part;
        while (VirtualQuery(next, &part, sizeof(part)) != 0 && part.State != MEM_FREE && part.AllocationBase == base)
            next += part.RegionSize;
        if (info.Type == MEM_MAPPED) {
            UnmapViewOfFile(base);
        } else {
            // Off the list first: its addresses may be another mapping's right after.
            range_remove(base);
            VirtualFree(base, 0, MEM_RELEASE);
        }
        p = next;
    }
    return 0;
}

int px_mprotect(void *addr, size_t size, int prot) { (void) addr, (void) size, (void) prot; return 0; }

int px_mincore(void *addr, size_t size, void *pages) {
    unsigned char *is = pages;
    PSAPI_WORKING_SET_EX_INFORMATION info[64];
    for (size_t at = 0, count = ROUND(size, PAGE) / PAGE; at < count;) {
        size_t n = count - at < 64 ? count - at : 64;
        for (size_t i = 0; i < n; i++)
            info[i].VirtualAddress = (char *) addr + (at + i) * PAGE;
        if (!K32QueryWorkingSetEx(GetCurrentProcess(), info, (DWORD) (n * sizeof(info[0]))))
            return fail(ENOMEM);
        for (size_t i = 0; i < n; i++)
            is[at + i] = info[i].VirtualAttributes.Valid;
        at += n;
    }
    return 0;
}

int px_madvise(void *addr, size_t size, int advice) {
    if (advice != PX_MADV_DONTNEED)
        return 0;
    // Only for memory committed as it is touched; it reads as zeros after.
    AcquireSRWLockShared(&ranges_lock);
    unsigned i = range_at(addr);
    bool lazy = i < range_count && ranges[i].start <= (char *) addr && (char *) addr + size <= ranges[i].end;
    if (lazy)
        VirtualFree(addr, ROUND(size, PAGE), MEM_DECOMMIT);
    ReleaseSRWLockShared(&ranges_lock);
    return lazy ? 0 : fail(EINVAL);
}
