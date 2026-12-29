#ifdef __linux__
#define _GNU_SOURCE   // REG_RIP
#endif
#include <signal.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/fd.h"
#include "asbestos/recover.h"
#if !defined(_WIN32) && !defined(PLATFORM_NT)   // a mapped file cannot be cut there
#include <setjmp.h>
#include <stdatomic.h>
#ifndef __APPLE__   // <signal.h> has it there
#include <ucontext.h>
#endif
#endif

// A file can be cut by anybody while it is mapped, and then its pages are
// gone: the host raises SIGBUS for whoever touches one. The guest's own access
// is a fault like others (mem_page_is_lost). A system call that was given such
// an address has to say EFAULT, but the access is the host's here, and ended
// the whole process: write(fd, map, n) after ftruncate(file, 0).
#if !defined(_WIN32) && !defined(PLATFORM_NT)   // a mapped file cannot be cut there
struct file_copy {
    const char *guest;   // the side that may be gone
    size_t size;
    jmp_buf back;
};
static __thread struct file_copy *volatile file_copy;

// Runs in place of the memcpy, and not in the handler: that has returned, so
// the signal mask and the alternate stack are as they were.
static _Noreturn void file_copy_failed(void) {
    struct file_copy *copy = file_copy;
    file_copy = NULL;
    _longjmp(copy->back, 1);
}

bool user_copy_fault(int sig, void *addr, void *context) {
    struct file_copy *copy = file_copy;
    return sig == SIGBUS && copy != NULL && (uintptr_t) addr - (uintptr_t) copy->guest < copy->size &&
            fault_go_on_at(context, file_copy_failed);
}

void user_expect_lost_pages(void) {
    cpu_catch_faults(SIGBUS);
}

// guest is to or from. Nonzero if the page is gone.
static __attribute__((noinline)) int copy_file_page(void *to, const void *from, size_t size, const void *guest) {
    struct file_copy copy = {.guest = guest, .size = size};
    if (_setjmp(copy.back))
        return 1;
    file_copy = &copy;
    atomic_signal_fence(memory_order_seq_cst);
    memcpy(to, from, size);
    atomic_signal_fence(memory_order_seq_cst);
    file_copy = NULL;
    return 0;
}
#else
bool user_copy_fault(int UNUSED(sig), void *UNUSED(addr), void *UNUSED(context)) { return false; }
void user_expect_lost_pages(void) {}
#endif

// Memory that is no file's cannot be gone: it is copied as it is.
static inline int copy_page(struct mem *mem, addr_t addr, void *to, const void *from, size_t size, const void *guest) {
#if !defined(_WIN32) && !defined(PLATFORM_NT)   // a mapped file cannot be cut there
    struct pt_entry *pt = mem_pt(mem, PAGE(addr));
    if (pt != NULL && pt->data->fd != NULL)
        return copy_file_page(to, from, size, guest);
#endif
    memcpy(to, from, size);
    return 0;
}

// [T-ish-mem-uaf-user-write] Snapshot task->mem once, under an acquire load,
// and bail if it's NULL. The do_exit_group safety valve can concurrently
// force-release a stuck sibling's mm and set task->mem = NULL (exit.c). Reading
// task->mem twice (once for the NULL check, once for the lock) or dereferencing
// it unguarded races that store — the classic symptom is EXC_BAD_ACCESS at
// address 0x38 (= offsetof(struct mem, lock)) from read_wrlock(&NULL->lock) or
// a freed mem.
//
// [T-ish-exit-mm-general-lock] The snapshot alone is NOT a lifetime guarantee:
// the target can be mid-do_exit and destroy the mm right after we read the
// pointer. The contract is that every CROSS-task caller holds
// task->general_lock for the whole call (procfs does); do_exit and the
// deferred-release handler unpublish task->mm/task->mem under that lock
// before destroying, so under it a non-NULL mem stays valid until we return.
// Same-task callers (user_read/user_write on `current`) need nothing.
#define USER_MEM_OR_FAULT(task) ({ \
    struct mem *_m = __atomic_load_n(&(task)->mem, __ATOMIC_ACQUIRE); \
    if (_m == NULL) return 1; \
    _m; \
})

// Past the end of the address space `addr + count` is a small number, and a
// loop up to there is over before it begins: nothing copied, and no error.
static inline bool range_wraps(addr_t addr, size_t count) {
    return count > (addr_t) -1 - addr;
}

// [T-ish-mem-uaf-user-write] These take an explicit `mem` snapshot (never read
// task->mem again inside) so the whole copy runs against one validated mem.
static int __user_read_mem(struct mem *mem, addr_t addr, void *buf, size_t count) {
    if (range_wraps(addr, count))
        return 1;
    char *cbuf = (char *) buf;
    addr_t p = addr;
    while (p < addr + count) {
        addr_t chunk_end = (PAGE(p) + 1) << PAGE_BITS;
        if (chunk_end > addr + count)
            chunk_end = addr + count;
        const char *ptr = mem_ptr(mem, p, MEM_READ);
        if (ptr == NULL)
            return 1;
        if (copy_page(mem, p, &cbuf[p - addr], ptr, chunk_end - p, ptr))
            return 1;
        p = chunk_end;
    }
    return 0;
}

static int __user_write_mem(struct mem *mem, addr_t addr, const void *buf, size_t count, bool ptrace) {
    if (range_wraps(addr, count))
        return 1;
    const char *cbuf = (const char *) buf;
    addr_t p = addr;
    while (p < addr + count) {
        addr_t chunk_end = (PAGE(p) + 1) << PAGE_BITS;
        if (chunk_end > addr + count)
            chunk_end = addr + count;
        char *ptr = mem_ptr(mem, p, ptrace ? MEM_WRITE_PTRACE : MEM_WRITE);
        if (ptr == NULL)
            return 1;
        if (copy_page(mem, p, ptr, &cbuf[p - addr], chunk_end - p, ptr))
            return 1;
        p = chunk_end;
    }
    return 0;
}

int user_read_task(struct task *task, addr_t addr, void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_read_mem(mem, addr, buf, count);
    read_wrunlock(&mem->lock);
    return res;
}

int user_read(addr_t addr, void *buf, size_t count) {
    return user_read_task(current, addr, buf, count);
}

int user_write_task(struct task *task, addr_t addr, const void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_write_mem(mem, addr, buf, count, false);
    read_wrunlock(&mem->lock);
    return res;
}

int user_write_task_ptrace(struct task *task, addr_t addr, const void *buf, size_t count) {
    struct mem *mem = USER_MEM_OR_FAULT(task);
    read_wrlock(&mem->lock);
    int res = __user_write_mem(mem, addr, buf, count, true);
    read_wrunlock(&mem->lock);
    return res;
}

int user_write(addr_t addr, const void *buf, size_t count) {
    return user_write_task(current, addr, buf, count);
}

// How much of `count` bytes at addr there is, for a call that needs a buffer
// as large: a guest may say 2 GB and have a page. Linux moves what is there
// and then stops, too. Small counts are not looked at.
size_t user_span(addr_t addr, size_t count) {
    if (count <= USER_SPAN_SMALL)
        return count;
    struct mem *mem = __atomic_load_n(&current->mem, __ATOMIC_ACQUIRE);
    if (mem == NULL || count > (addr_t) -1 - addr)
        return PAGE_SIZE;       // the copy finds the error
    size_t span = 0;
    read_wrlock(&mem->lock);
    while (span < count && mem_ptr(mem, addr + span, MEM_READ) != NULL)
        span += PAGE_SIZE - PGOFFSET(addr + span);
    read_wrunlock(&mem->lock);
    return span == 0 ? PAGE_SIZE : span < count ? span : count;
}

int user_read_string(addr_t addr, char *buf, size_t max) {
    if (addr == 0)
        return 1;
    struct mem *mem = USER_MEM_OR_FAULT(current);
    read_wrlock(&mem->lock);
    size_t i = 0;
    while (i < max) {
        if (__user_read_mem(mem, addr + i, &buf[i], sizeof(buf[i]))) {
            read_wrunlock(&mem->lock);
            return 1;
        }
        if (buf[i] == '\0')
            break;
        i++;
    }
    read_wrunlock(&mem->lock);
    return 0;
}

int user_write_string(addr_t addr, const char *buf) {
    if (addr == 0)
        return 1;
    struct mem *mem = USER_MEM_OR_FAULT(current);
    read_wrlock(&mem->lock);
    size_t i = 0;
    do {
        if (__user_write_mem(mem, addr + i, &buf[i], sizeof(buf[i]), false)) {
            read_wrunlock(&mem->lock);
            return 1;
        }
        i++;
    } while (buf[i - 1] != '\0');
    read_wrunlock(&mem->lock);
    return 0;
}
