// The guest window on Linux (platform/hostmem.h, kernel/memory.c FASTMEM):
// the x86_64 guest's low 4GB at one place in ish's address space, reached by
// translated code (asbestos/guest-x86_64/xlat.c) with no check.
//
// A window is a memfd mapped shared over a reservation, not anonymous
// memory: another process can map the same pages (platform/linux/hostproc.c
// runs a guest address space as is in a process of its own, on this memory).
// Committing pages gives zeros (a hole punched in the file) and the
// protection asked for; decommitting punches the hole and takes all access.
// Linux can't say which pages are committed, so each window keeps a bit a
// page. Nor which were written since a moment (Windows' write watch): a page
// counts as written once it could be written through the window, which is
// another bit (so a fork doesn't copy what a file has: code, constants).
//
// With hostproc.c's helpers (ISH_HOSTPROC=1) a window released is kept,
// emptied, for the next address space, and its helper process with it:
// making both costs more than a short-lived process runs for.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include "platform/hostmem.h"

#define PG 4096ull

struct window {
    char *base;          // the guest's address 0
    size_t len, guard;
    int fd;              // the memfd behind it
    uint64_t *committed; // a bit a page
    uint64_t *written;   // a bit a page: writable since committed or px_fm_unwritten
    bool spare;          // released: for the next px_fm_reserve
    void *ctl;           // what a helper process shares besides (hostproc.c), or NULL
};
#define WINDOWS_MAX 256
static struct window *windows[WINDOWS_MAX];
static pthread_mutex_t windows_lock = PTHREAD_MUTEX_INITIALIZER;

// The window addr is in, or NULL. (Read without the lock: a window an
// address space still uses isn't released under it.)
static struct window *window_of(const void *addr) {
    const char *a = addr;
    for (int i = 0; i < WINDOWS_MAX; i++) {
        struct window *w = __atomic_load_n(&windows[i], __ATOMIC_ACQUIRE);
        if (w != NULL && a >= w->base && a < w->base + w->len)
            return w;
    }
    return NULL;
}

static void bits_set(uint64_t *bits, size_t from, size_t n, bool on) {
    for (size_t i = from; i < from + n;) {
        if (i % 64 == 0 && i + 64 <= from + n) {
            bits[i / 64] = on ? ~0ull : 0;
            i += 64;
            continue;
        }
        if (on)
            bits[i / 64] |= 1ull << (i % 64);
        else
            bits[i / 64] &= ~(1ull << (i % 64));
        i++;
    }
}
static bool bit(const uint64_t *bits, size_t i) {
    return (bits[i / 64] >> (i % 64)) & 1;
}
static bool bits_any(const uint64_t *bits, size_t from, size_t n) {
    for (size_t i = from; i < from + n;) {
        if (i % 64 == 0 && i + 64 <= from + n) {
            if (bits[i / 64] != 0)
                return true;
            i += 64;
            continue;
        }
        if (bit(bits, i))
            return true;
        i++;
    }
    return false;
}

static int memfd(const char *name) {
#ifdef SYS_memfd_create
    return (int) syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
#else
    errno = ENOSYS;
    return -1;
#endif
}

#define SPARE_MAX 16
void *px_fm_reserve(size_t len, size_t guard) {
    struct window *w = NULL;
    pthread_mutex_lock(&windows_lock);
    for (int i = 0; i < WINDOWS_MAX && w == NULL; i++) {
        if (windows[i] != NULL && windows[i]->spare && windows[i]->len == len && windows[i]->guard == guard) {
            w = windows[i];
            w->spare = false;
        }
    }
    pthread_mutex_unlock(&windows_lock);
    if (w != NULL)
        return w->base;
    w = calloc(1, sizeof(*w));
    if (w == NULL)
        return NULL;
    w->committed = calloc(len / PG / 64 + 1, 8);
    w->written = calloc(len / PG / 64 + 1, 8);
    w->fd = memfd("ish-window");
    // (after the window in the file: what hostproc.c shares with its helper)
    if (w->committed == NULL || w->written == NULL || w->fd < 0 || ftruncate(w->fd, (off_t) (len + PX_HP_CTL_SIZE)) < 0)
        goto fail;
    if (px_vm_supported()) {
        w->ctl = mmap(NULL, PX_HP_CTL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd, (off_t) len);
        if (w->ctl == MAP_FAILED)
            w->ctl = NULL;
    }
    char *all = mmap(NULL, len + 2 * guard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (all == MAP_FAILED)
        goto fail;
    w->base = all + guard;
    w->len = len;
    w->guard = guard;
    if (mmap(w->base, len, PROT_NONE, MAP_SHARED | MAP_FIXED | MAP_NORESERVE, w->fd, 0) == MAP_FAILED) {
        munmap(all, len + 2 * guard);
        goto fail;
    }
    pthread_mutex_lock(&windows_lock);
    int slot = -1;
    for (int i = 0; i < WINDOWS_MAX && slot < 0; i++)
        if (windows[i] == NULL)
            slot = i;
    if (slot >= 0)
        __atomic_store_n(&windows[slot], w, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&windows_lock);
    if (slot < 0) {
        munmap(all, len + 2 * guard);
        goto fail;
    }
    return w->base;
fail:
    if (w->ctl != NULL)
        munmap(w->ctl, PX_HP_CTL_SIZE);
    if (w->fd >= 0)
        close(w->fd);
    free(w->committed);
    free(w->written);
    free(w);
    return NULL;
}

void px_fm_release(void *base, size_t len, size_t guard) {
    pthread_mutex_lock(&windows_lock);
    struct window *w = NULL;
    int slot = -1, spares = 0;
    for (int i = 0; i < WINDOWS_MAX; i++) {
        if (windows[i] != NULL && windows[i]->base == base)
            slot = i;
        else if (windows[i] != NULL && windows[i]->spare)
            spares++;
    }
    if (slot >= 0) {
        w = windows[slot];
        if (w->ctl != NULL && spares < SPARE_MAX &&
                fallocate(w->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, (off_t) len) == 0 &&
                mprotect(base, len, PROT_NONE) == 0) {
            // kept, with nothing in it; its helper's mapping gets the same
            memset(w->committed, 0, (len / PG / 64 + 1) * 8);
            memset(w->written, 0, (len / PG / 64 + 1) * 8);
            px_hp_changed(w->ctl, 0, 0, -1);
            w->spare = true;
            w = NULL;
        } else {
            __atomic_store_n(&windows[slot], NULL, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&windows_lock);
    if (w == NULL)
        return;
    px_vm_forget(base);
    if (w->ctl != NULL)
        munmap(w->ctl, PX_HP_CTL_SIZE);
    munmap((char *) base - guard, len + 2 * guard);
    close(w->fd);
    free(w->committed);
    free(w->written);
    free(w);
}

// the protection of pages changed: a helper process running the address
// space maps them the same (hostproc.c)
static void helper_sees(struct window *w, void *addr, size_t len, int prot) {
    if (w->ctl != NULL)
        px_hp_changed(w->ctl, (size_t) ((char *) addr - w->base) / PG, len / PG, prot);
}

// zeros: the file's pages there go
static void punch(struct window *w, char *addr, size_t len) {
    if (fallocate(w->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, addr - w->base, (off_t) len) < 0)
        // no hole punching (old kernels): write zeros, which keeps the pages
        if (mprotect(addr, len, PROT_READ | PROT_WRITE) == 0)
            memset(addr, 0, len);
}

int px_fm_commit_unfilled(void *addr, size_t len, int prot) {
    struct window *w = window_of(addr);
    if (w == NULL)
        return mprotect(addr, len, prot);
    // (pages not committed are zeros already: holes since they were
    // decommitted, or ever)
    if (bits_any(w->committed, (size_t) ((char *) addr - w->base) / PG, len / PG))
        punch(w, addr, len);
    if (mprotect(addr, len, prot) < 0)
        return -1;
    bits_set(w->committed, (size_t) ((char *) addr - w->base) / PG, len / PG, prot != 0);
    bits_set(w->written, (size_t) ((char *) addr - w->base) / PG, len / PG, (prot & PROT_WRITE) != 0);
    helper_sees(w, addr, len, prot);
    return 0;
}

int px_fm_commit(void *addr, size_t len, int prot) {
    if (px_fm_commit_unfilled(addr, len, prot) < 0)
        return -1;
    if (prot != 0)
        px_vm_populate(addr, len, prot & PROT_WRITE);
    return 0;
}

void px_fm_decommit(void *addr, size_t len) {
    struct window *w = window_of(addr);
    if (w == NULL)
        return;
    // pages never committed (or decommitted since) are holes with no access
    // already, and the helper has them so: a fork's mappings, an exec's
    if (!bits_any(w->committed, (size_t) ((char *) addr - w->base) / PG, len / PG))
        return;
    punch(w, addr, len);
    mprotect(addr, len, PROT_NONE);
    bits_set(w->committed, (size_t) ((char *) addr - w->base) / PG, len / PG, false);
    bits_set(w->written, (size_t) ((char *) addr - w->base) / PG, len / PG, false);
    helper_sees(w, addr, len, PROT_NONE);
}

// Committed pages get prot; pages not committed are committed (they are
// zeros) unless prot is 0.
int px_fm_protect(void *addr, size_t len, int prot) {
    if (mprotect(addr, len, prot) < 0)
        return -1;
    struct window *w = window_of(addr);
    if (w != NULL)
        helper_sees(w, addr, len, prot);
    if (w != NULL && (prot & PROT_WRITE))
        bits_set(w->written, (size_t) ((char *) addr - w->base) / PG, len / PG, true);
    if (w != NULL && prot != 0) {
        bits_set(w->committed, (size_t) ((char *) addr - w->base) / PG, len / PG, true);
        px_vm_populate(addr, len, prot & PROT_WRITE);
    }
    return 0;
}

// Outside a window, ish's memory is ordinary mappings: committed.
bool px_fm_committed(void *addr) {
    struct window *w = window_of(addr);
    return w == NULL || bit(w->committed, (size_t) ((char *) addr - w->base) / PG);
}

bool px_fm_committed_until(void *addr, char **end) {
    struct window *w = window_of(addr);
    char *p = (char *) ((uintptr_t) addr & ~(uintptr_t) (PG - 1));
    if (w == NULL) {
        *end = p + PG;
        return true;
    }
    size_t i = (size_t) (p - w->base) / PG, n = w->len / PG;
    bool c = bit(w->committed, i);
    size_t j = i + 1;
    while (j < n && bit(w->committed, j) == c)
        j++;
    *end = w->base + j * PG;
    return c;
}

int px_fm_resident(void *addr, size_t n, uint64_t *res) {
    memset(res, 0, (n + 63) / 64 * 8);
    unsigned char *vec = malloc(n);
    if (vec == NULL)
        return -1;
    if (mincore(addr, n * PG, vec) < 0) {
        free(vec);
        return -1;
    }
    for (size_t i = 0; i < n; i++)
        if (vec[i] & 1)
            res[i / 64] |= 1ull << (i % 64);
    free(vec);
    return 0;
}

// (Telling a read-only view of a file from a copy takes /proc/self/maps:
// not worth it, the pages get copied.)
bool px_fm_file_view(void *addr) {
    (void) addr;
    return false;
}

// Written: writable through the window at some time since. (What writes a
// page has it writable there first, ish too; px_fm_unwritten's callers give
// the pages their protection after it.)
int px_fm_written(void *addr, size_t n, uint64_t *written) {
    struct window *w = window_of(addr);
    memset(written, 0xff, (n + 63) / 64 * 8);
    if (w == NULL)
        return -1;
    size_t from = (size_t) ((char *) addr - w->base) / PG;
    for (size_t i = 0; i < n;) {
        if (i % 64 == 0 && (from + i) % 64 == 0 && i + 64 <= n) {
            written[i / 64] = w->written[(from + i) / 64];
            i += 64;
            continue;
        }
        if (!bit(w->written, from + i))
            written[i / 64] &= ~(1ull << (i % 64));
        i++;
    }
    return 0;
}

void px_fm_unwritten(void *addr, size_t len) {
    struct window *w = window_of(addr);
    if (w != NULL)
        bits_set(w->written, (size_t) ((char *) addr - w->base) / PG, len / PG, false);
}

// Written in the memfd, not read into its mapping: the file's pages are
// copied to new ones of the window in one go, where reading into memory
// faults each in (and zeroes it first).
// copy_file_range between windows (one file system); from another file
// system it says EXDEV (since Linux 5.19), and sendfile does it, to the
// window's position.
static int64_t file_copy(int from_fd, off_t from, int to_fd, off_t to, size_t len, bool cross) {
    int64_t done = 0;
    static bool cross_fails;
    if (cross && cross_fails)
        goto by_sendfile;
    while ((size_t) done < len) {
        off_t in = from + done, out = to + done;
        ssize_t n = copy_file_range(from_fd, &in, to_fd, &out, len - (size_t) done, 0);
        if (n == 0)
            return done;   // the end of the file
        if (n < 0) {
            if (done == 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP)) {
                if (cross)
                    cross_fails = true;
                break;
            }
            return -1;
        }
        done += n;
    }
    if ((size_t) done >= len)
        return done;
by_sendfile:
    if (lseek(to_fd, to + done, SEEK_SET) < 0)
        return -1;
    while ((size_t) done < len) {
        off_t in = from + done;
        ssize_t n = sendfile(to_fd, from_fd, &in, len - (size_t) done);
        if (n == 0)
            break;
        if (n < 0)
            return done > 0 ? done : -1;
        done += n;
    }
    return done;
}

int64_t px_fm_fill(void *addr, size_t len, int fd, int64_t off) {
    struct window *w = window_of(addr);
    if (w == NULL)
        return -1;
    size_t page = (size_t) ((char *) addr - w->base) / PG, n = len / PG;
    if (bits_any(w->committed, page, n))
        punch(w, addr, len);   // zeros after the file's end, and the helper's pages the same
    int64_t done = file_copy(fd, (off_t) off, w->fd, (off_t) ((char *) addr - w->base), len, true);
    if (done < 0) {
        if (bits_any(w->committed, page, n))
            punch(w, addr, len);
        return -1;
    }
    bits_set(w->committed, page, n, true);
    bits_set(w->written, page, n, false);
    return done;
}

// The pages from has (SEEK_DATA: not its holes) copied to to.
int64_t px_fm_copy(void *to, const void *from, size_t len) {
    struct window *wt = window_of(to), *wf = window_of(from);
    if (wt == NULL || wf == NULL)
        return -1;
    off_t src = (off_t) ((const char *) from - wf->base), dst = (off_t) ((char *) to - wt->base), end = src + (off_t) len;
    int64_t copied = 0;
    for (off_t at = src; at < end;) {
        off_t data = lseek(wf->fd, at, SEEK_DATA);
        if (data < 0 || data >= end)
            break;   // (ENXIO: holes to the end)
        off_t hole = lseek(wf->fd, data, SEEK_HOLE);
        if (hole < 0 || hole > end)
            hole = end;
        int64_t done = file_copy(wf->fd, data, wt->fd, dst + (data - src), (size_t) (hole - data), false);
        if (done < 0)
            return -1;
        copied += done;
        at = hole;
    }
    size_t page = (size_t) ((char *) to - wt->base) / PG, n = len / PG;
    bits_set(wt->committed, page, n, true);
    bits_set(wt->written, page, n, true);
    return copied;
}

// The memfd behind the window at base, and where in it addr is (hostproc.c
// maps the same pages in another process). -1 if addr is in no window.
int px_fm_fd(const void *addr, uint64_t *offset) {
    struct window *w = window_of(addr);
    if (w == NULL)
        return -1;
    *offset = (uint64_t) ((const char *) addr - w->base);
    return w->fd;
}

void *px_fm_ctl(const void *base, int *fd) {
    struct window *w = window_of(base);
    if (w == NULL || w->ctl == NULL)
        return NULL;
    *fd = w->fd;
    return w->ctl;
}

// ---- faults in translated code: SIGSEGV / SIGBUS, before whoever had them
static uintptr_t (*fault_redirect)(uintptr_t pc, uintptr_t r11);
static struct sigaction fault_prev_segv, fault_prev_bus;

static void fault_handler(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = ctx;
    if (fault_redirect != NULL) {
        uintptr_t to = fault_redirect((uintptr_t) uc->uc_mcontext.gregs[REG_RIP],
                                      (uintptr_t) uc->uc_mcontext.gregs[REG_R11]);
        if (to != 0) {
            uc->uc_mcontext.gregs[REG_RIP] = (greg_t) to;
            return;
        }
    }
    struct sigaction *prev = sig == SIGSEGV ? &fault_prev_segv : &fault_prev_bus;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction != NULL) {
            prev->sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    // nobody else: die of it as if never caught
    signal(sig, SIG_DFL);
    raise(sig);
}

void px_fault_redirect(uintptr_t (*fn)(uintptr_t pc, uintptr_t r11)) {
    bool first = fault_redirect == NULL;
    fault_redirect = fn;
    if (!first)
        return;
    struct sigaction sa = {0};
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &fault_prev_segv);
    sigaction(SIGBUS, &sa, &fault_prev_bus);
}

// ---- ISH_BOOT_TRACE
void px_boot_mark(const char *what) {
    static int on = -1;
    static struct timespec t0;
    if (on < 0) {
        on = getenv("ISH_BOOT_TRACE") != NULL;
        clock_gettime(CLOCK_MONOTONIC, &t0);
    }
    if (!on)
        return;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    fprintf(stderr, "[boot] %8.3f ms %s\n", (t.tv_sec - t0.tv_sec) * 1e3 + (t.tv_nsec - t0.tv_nsec) / 1e6, what);
}
