// -Dengine=dynarmic: runs the ARM64 guest by translating it to the host's code with dynarmic. For
// hosts the gadgets of asbestos/ are not written for (x86-64), where memory may be made executable.
// It implements the same functions asbestos.c does; kernel/ does not know which one it has.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   // REG_RIP
#endif
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "asbestos/asbestos.h"
#include "asbestos/recover.h"
#include "dynarmic/dyn.h"
#include "emu/cpu.h"
#include "emu/interrupt.h"
#include "emu/tlb.h"
#include "fs/fd.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

// Pages whose code was translated, so that the many calls about pages that hold none cost nothing.
// Pages past the table share the bits after it; a bit set by another page only costs a look.
#define CODE_BITS (DYN_TABLE_PAGES + (1ull << 20))
static inline uint64_t code_bit(page_t page) {
    return page < DYN_TABLE_PAGES ? page : DYN_TABLE_PAGES + (page & ((1ull << 20) - 1));
}

struct asbestos {
    struct mmu *mmu;
    // Host addresses for the translated code, filled by engine_translate(). Shared by the threads of
    // the address space. Mappings change with the mem lock held for writing, when no thread runs guest
    // code; what changes under the read lock (a page that holds code) only takes the write entry away.
    dyn_entry *table;
    _Atomic uint64_t *code;
    struct list threads;    // under threads_lock
};

// A page this translator has translated code of, and what the page held then.
struct code_page {
    page_t page;                // BAD_PAGE: free
    uint64_t hash;
    enum {
        CODE_GONE,              // no translations: the page changed
        CODE_VALID,
        // From an earlier process, and nothing is mapped there in this one yet (a library is loaded after
        // the program starts). Compared when something is. A program that jumps there before that runs the
        // old code, where it should get a SIGSEGV.
        CODE_PENDING,
    } state;                    // under threads_lock
};

// What a guest thread keeps between calls: tlb->frame.
struct fiber_frame {
    struct dyn_cpu *cpu;
    struct asbestos *asbestos;  // the address space it runs in, NULL in spare
    struct list link;           // in asbestos->threads, or in spare
    // Translating is most of what a short program takes, and every process starts without translations.
    // So a translator keeps its own when its thread ends, and goes to the next process with the same
    // executable, where a page's translations stay if the page holds the same bytes at the same address.
    uint64_t executable[2];
    struct code_page *pages;    // open addressing, only grown by the thread itself
    unsigned pages_size, pages_used, pending;
    page_t last_page;           // the page of the last fetch, already recorded
};

// Covers every list of threads. Taken for a thread's first run in an address space, when one ends, and
// to invalidate a page that did hold code.
static lock_t threads_lock = LOCK_INITIALIZER;
// Translators without a thread, the last used first.
static struct list spare = {&spare, &spare};
static unsigned spare_count;
#define SPARE_MAX 16

static void *reserve(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        die("dynarmic engine: no address space for a page table: %s", strerror(errno));
#ifdef MADV_NOHUGEPAGE
    madvise(p, size, MADV_NOHUGEPAGE);  // sparse: a huge page would back 2 MB for one entry
#endif
    return p;
}

struct asbestos *asbestos_new(struct mmu *mmu) {
    struct asbestos *asbestos = calloc(1, sizeof(struct asbestos));
    asbestos->mmu = mmu;
    asbestos->table = reserve(DYN_TABLE_PAGES * sizeof(dyn_entry));
    asbestos->code = reserve(CODE_BITS / 8);
    list_init(&asbestos->threads);
    return asbestos;
}

// The address space is about to be taken apart, page by page, and no thread will run in it: the
// translations of the last ones (a process that ends, or calls execve) are not to be dropped with it.
void asbestos_detach_threads(struct asbestos *asbestos) {
    lock(&threads_lock);
    struct fiber_frame *thread, *tmp;
    list_for_each_entry_safe(&asbestos->threads, thread, tmp, link) {
        list_remove(&thread->link);
        thread->asbestos = NULL;
    }
    unlock(&threads_lock);
}

void asbestos_free(struct asbestos *asbestos) {
    munmap(asbestos->table, DYN_TABLE_PAGES * sizeof(dyn_entry));
    munmap((void *) asbestos->code, CODE_BITS / 8);
    free(asbestos);
}

static struct code_page *code_page_slot(struct fiber_frame *thread, page_t page) {
    unsigned i = (unsigned) (page * 0x9e3779b97f4a7c15ull >> 40) & (thread->pages_size - 1);
    while (thread->pages[i].page != page && thread->pages[i].page != BAD_PAGE)
        i = (i + 1) & (thread->pages_size - 1);
    return &thread->pages[i];
}

static void invalidate(struct asbestos *asbestos, page_t page) {
    lock(&threads_lock);
    struct fiber_frame *thread;
    list_for_each_entry(&asbestos->threads, thread, link) {
        if (thread->pages_size != 0) {
            struct code_page *slot = code_page_slot(thread, page);
            if (slot->page == page) {
                thread->pending -= slot->state == CODE_PENDING;
                slot->state = CODE_GONE;
            }
        }
        thread->last_page = BAD_PAGE;
        dyn_invalidate(thread->cpu, page << PAGE_BITS, PAGE_SIZE);
    }
    unlock(&threads_lock);
}

static uint64_t page_hash(const void *page) {
    const uint64_t *p = page;
    uint64_t a = 1, b = 2, c = 3, d = 4;
    for (unsigned i = 0; i < PAGE_SIZE / 8; i += 4) {
        a = (a ^ p[i]) * 0x9e3779b97f4a7c15ull, a ^= a >> 32;
        b = (b ^ p[i + 1]) * 0xc2b2ae3d27d4eb4full, b ^= b >> 32;
        c = (c ^ p[i + 2]) * 0x165667b19e3779f9ull, c ^= c >> 32;
        d = (d ^ p[i + 3]) * 0xd6e8feb86659fd93ull, d ^= d >> 32;
    }
    return ((a * 31 ^ b) * 31 ^ c) * 0x9e3779b97f4a7c15ull ^ d;
}

// The host's bytes of a mapped page, without mapping or copying anything.
static const void *page_bytes(struct mmu *mmu, page_t page) {
    struct pt_entry *entry = mem_pt(container_of(mmu, struct mem, mmu), page);
    return entry == NULL || !(entry->flags & P_RWX) ? NULL : (char *) entry->data->data + entry->offset;
}

// The same for reading them, which a file that was cut has not all of.
static const void *code_bytes(struct mmu *mmu, page_t page) {
    return mem_page_is_lost_locked(container_of(mmu, struct mem, mmu), page << PAGE_BITS) ? NULL : page_bytes(mmu, page);
}

void asbestos_invalidate_page(struct asbestos *asbestos, page_t page) {
    uint64_t bit = code_bit(page), mask = 1ull << (bit % 64);
    _Atomic uint64_t *word = &asbestos->code[bit / 64];
    if (!(atomic_load(word) & mask))
        return;
    if (page < DYN_TABLE_PAGES)
        atomic_fetch_and(word, ~mask);
    invalidate(asbestos, page);
}
void asbestos_invalidate_range(struct asbestos *asbestos, page_t start, page_t end) {
    for (page_t page = start; page < end; page++)
        asbestos_invalidate_page(asbestos, page);
}
void asbestos_invalidate_all(struct asbestos *asbestos) {
    for (uint64_t word = 0; word < CODE_BITS / 64; word++)
        for (uint64_t bits = atomic_load(&asbestos->code[word]); bits != 0; bits &= bits - 1)
            invalidate(asbestos, word * 64 + __builtin_ctzll(bits));
}

// The mappings of these pages changed (pages 0: any may have). After mmu->changes moved.
void asbestos_mapping_changed(struct asbestos *asbestos, page_t start, pages_t pages) {
    if (asbestos == NULL || asbestos->table == NULL)
        return;
    if (pages == 0 || pages > 1024) {
        madvise(asbestos->table, DYN_TABLE_PAGES * sizeof(dyn_entry), MADV_DONTNEED);
        return;
    }
    for (page_t page = start; page < start + pages && page < DYN_TABLE_PAGES; page++) {
        __atomic_store_n(&asbestos->table[page][0], 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&asbestos->table[page][1], 0, __ATOMIC_SEQ_CST);
    }
}

// The slow path of every access. mmu_translate() may let go of the mem lock and take it again (copy on
// write, a growing stack), so an entry only stays if no mapping changed from before it to after.
static void *engine_translate(void *owner, uint64_t addr, bool write) {
    struct asbestos *asbestos = ((struct fiber_frame *) owner)->asbestos;
    struct mmu *mmu = asbestos->mmu;
    char *host = NULL;
    for (int attempt = 0; attempt < 16; attempt++) {
        uint64_t changes = __atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST);
        host = mmu_translate(mmu, addr, write ? MEM_WRITE : MEM_READ);
        if (host == NULL)
            return NULL;
        page_t page = PAGE(addr);
        // mem_ptr() does not look at whether a page may be read, and the host's mapping may not be.
        if (page_bytes(mmu, page) == NULL)
            return NULL;
        if (page >= DYN_TABLE_PAGES) {
            if (__atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST) == changes)
                return host;
            continue;
        }
        uint64_t delta = (uint64_t) (uintptr_t) host - addr;
        bool writable = write || mmu->ops->translate_write_nofault(mmu, addr) != NULL;
        __atomic_store_n(&asbestos->table[page][0], delta, __ATOMIC_SEQ_CST);
        if (writable)
            __atomic_store_n(&asbestos->table[page][1], delta, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&mmu->changes, __ATOMIC_SEQ_CST) == changes)
            return host;
        asbestos_mapping_changed(asbestos, page, 1);
    }
    return host;
}

static void mark_code(struct asbestos *asbestos, page_t page) {
    uint64_t bit = code_bit(page), mask = 1ull << (bit % 64);
    if (atomic_load(&asbestos->code[bit / 64]) & mask)
        return;
    atomic_fetch_or(&asbestos->code[bit / 64], mask);
    // From here a store to the page comes to mem_ptr(), which invalidates it.
    mmu_mark_code_page(asbestos->mmu, page);
}

static void engine_code_page(void *owner, uint64_t addr) {
    struct fiber_frame *thread = owner;
    page_t page = PAGE(addr);
    if (page == thread->last_page || page >= MEM_PAGES)
        return;
    mark_code(thread->asbestos, page);
    const void *bytes = code_bytes(thread->asbestos->mmu, page);
    if (bytes == NULL)
        return;
    lock(&threads_lock);
    if (thread->pages_used * 2 >= thread->pages_size) {
        struct code_page *old = thread->pages;
        unsigned size = thread->pages_size;
        thread->pages_size = size ? size * 2 : 256;
        thread->pages = malloc(thread->pages_size * sizeof(struct code_page));
        for (unsigned i = 0; i < thread->pages_size; i++)
            thread->pages[i] = (struct code_page) {.page = BAD_PAGE};
        for (unsigned i = 0; i < size; i++)
            if (old[i].page != BAD_PAGE)
                *code_page_slot(thread, old[i].page) = old[i];
        free(old);
    }
    struct code_page *slot = code_page_slot(thread, page);
    if (slot->page == BAD_PAGE)
        thread->pages_used++;
    if (slot->state != CODE_VALID) {
        thread->pending -= slot->state == CODE_PENDING;
        *slot = (struct code_page) {.page = page, .hash = page_hash(bytes), .state = CODE_VALID};
    }
    thread->last_page = page;
    unlock(&threads_lock);
}

static void engine_code_changed(void *owner, uint64_t addr) {
    asbestos_invalidate_page(((struct fiber_frame *) owner)->asbestos, PAGE(addr));
}

static const struct dyn_host engine_host = {
    .translate = engine_translate,
    .code_page = engine_code_page,
    .code_changed = engine_code_changed,
};

// Which executable the address space is of. Only a hint for picking a translator.
static void executable_of(struct mmu *mmu, uint64_t id[2]) {
    struct mm *mm = container_of(container_of(mmu, struct mem, mmu), struct mm, mem);
    struct stat st;
    id[0] = id[1] = 0;
    if (mm->exefile != NULL && fstat(mm->exefile->real_fd, &st) == 0)
        id[0] = st.st_dev, id[1] = st.st_ino;
}

static void thread_destroy(struct fiber_frame *thread) {
    dyn_free(thread->cpu);
    free(thread->pages);
    free(thread);
}

// The guest thread is gone (tlb_free()), or in another address space.
void engine_thread_free(struct fiber_frame *thread) {
    if (thread == NULL)
        return;
    struct fiber_frame *oldest = NULL;
    lock(&threads_lock);
    if (thread->asbestos != NULL)
        list_remove(&thread->link);
    thread->asbestos = NULL;
    list_add(&spare, &thread->link);
    if (++spare_count > SPARE_MAX) {
        oldest = container_of(spare.prev, struct fiber_frame, link);
        list_remove(&oldest->link);
        spare_count--;
    }
    unlock(&threads_lock);
    if (oldest != NULL)
        thread_destroy(oldest);
}

// With threads_lock: whether translations from an earlier process are good in this one.
static void check_code(struct fiber_frame *thread, struct code_page *slot) {
    struct asbestos *asbestos = thread->asbestos;
    thread->pending -= slot->state == CODE_PENDING;
    const void *bytes = code_bytes(asbestos->mmu, slot->page);
    if (bytes == NULL) {
        slot->state = CODE_PENDING;
        thread->pending++;
    } else if (page_hash(bytes) == slot->hash) {
        slot->state = CODE_VALID;
        mark_code(asbestos, slot->page);
    } else {
        slot->state = CODE_GONE;
        dyn_invalidate(thread->cpu, slot->page << PAGE_BITS, PAGE_SIZE);
    }
}

// Something was mapped here. The mem lock is held for writing: no thread runs guest code.
void asbestos_pages_mapped(struct asbestos *asbestos, page_t start, pages_t pages) {
    if (asbestos == NULL)
        return;
    lock(&threads_lock);
    struct fiber_frame *thread;
    list_for_each_entry(&asbestos->threads, thread, link) {
        if (thread->pending == 0)
            continue;
        if (pages < thread->pages_size) {
            for (page_t page = start; page < start + pages; page++) {
                struct code_page *slot = code_page_slot(thread, page);
                if (slot->page == page && slot->state == CODE_PENDING)
                    check_code(thread, slot);
            }
        } else {
            for (unsigned i = 0; i < thread->pages_size; i++) {
                struct code_page *slot = &thread->pages[i];
                if (slot->page != BAD_PAGE && slot->state == CODE_PENDING && slot->page >= start && slot->page < start + pages)
                    check_code(thread, slot);
            }
        }
    }
    unlock(&threads_lock);
}

static struct fiber_frame *thread_for(struct tlb *tlb, struct asbestos *asbestos) {
    if (tlb->frame != NULL && tlb->frame->asbestos == asbestos)
        return tlb->frame;
    engine_thread_free(tlb->frame);     // execve
    tlb->frame = NULL;

    uint64_t executable[2];
    executable_of(asbestos->mmu, executable);
    struct fiber_frame *thread = NULL, *each;
    lock(&threads_lock);
    list_for_each_entry(&spare, each, link) {
        if (each->executable[0] == executable[0] && each->executable[1] == executable[1]) {
            thread = each;
            list_remove(&thread->link);
            spare_count--;
            break;
        }
    }
    unlock(&threads_lock);
    if (thread == NULL) {
        thread = calloc(1, sizeof(struct fiber_frame));
        thread->cpu = dyn_new(&engine_host);
        memcpy(thread->executable, executable, sizeof(executable));
    }
    thread->last_page = BAD_PAGE;
    dyn_bind(thread->cpu, thread, asbestos->table);
    lock(&threads_lock);
    thread->asbestos = asbestos;
    list_add(&asbestos->threads, &thread->link);
    // On the list, so that a page that changes from here on is dropped by whoever changes it
    unsigned kept = 0;
    for (unsigned i = 0; i < thread->pages_size; i++) {
        struct code_page *slot = &thread->pages[i];
        if (slot->page == BAD_PAGE || slot->state == CODE_GONE)
            continue;
        check_code(thread, slot);
        kept += slot->state == CODE_VALID;
    }
    unlock(&threads_lock);

    static int stats = -1;
    if (stats == -1)
        stats = getenv("ISH_DYN_STATS") != NULL;
    if (stats)
        fprintf(stderr, "[dynarmic] pid %d %p exe %llx pc %llx: code pages kept %u, not mapped yet %u; instructions translated so far %llu\n", current->pid, (void *) thread,
                (unsigned long long) executable[1], (unsigned long long) current->cpu.pc, kept, thread->pending, (unsigned long long) dyn_fetches(thread->cpu));
    tlb->frame = thread;
    return thread;
}

// Guest instructions between two looks at whether something wants this thread, and looks before the mem
// lock is let go of for a moment.
#define QUANTUM_TICKS 16384
#define QUANTA 16

// The thread's, while it is in translated code or what that calls.
static __thread struct fiber_frame *volatile running;

// Guest memory is touched directly, and a file can be cut while it is mapped. Translated code makes the
// access again by way of dyn.cpp, and dyn.cpp gives up: the guest gets the signal at that instruction.
bool cpu_recover_fault(siginfo_t *UNUSED(info), void *context) {
    if (running == NULL)
        return false;
    if (dyn_touching())
        return fault_go_on_at(context, dyn_touch_failed);
#if defined(__x86_64__) && defined(__APPLE__)
    __typeof__(((ucontext_t *) context)->uc_mcontext->__ss.__rip) *pc = &((ucontext_t *) context)->uc_mcontext->__ss.__rip;
#elif defined(__x86_64__) && defined(__linux__) && !defined(PLATFORM_NT)
    greg_t *pc = &((ucontext_t *) context)->uc_mcontext.gregs[REG_RIP];
#else
    static uint64_t none, *pc = &none;
#endif
    uint64_t to = dyn_slow_path(running->cpu, (uint64_t) *pc);
    if (to == 0)
        return false;
    *pc = to;
    return true;
}

int cpu_run_to_interrupt(struct cpu_state *cpu, struct tlb *tlb) {
    if (cpu->poked_ptr == NULL)
        cpu->poked_ptr = &cpu->_poked;
    struct fiber_frame *thread = thread_for(tlb, cpu->mmu->asbestos);
    struct mem *mem = container_of(cpu->mmu, struct mem, mmu);

    struct dyn_regs regs = {
        .x = cpu->regs, .sp = &cpu->sp, .pc = &cpu->pc, .v = cpu->fp, .tls = &cpu->tls_ptr,
        .nzcv = &cpu->nzcv, .fpcr = &cpu->fpcr, .fpsr = &cpu->fpsr,
    };
    // Set by the kernel when a signal is delivered
    if (cpu->excl_addr == UINT64_MAX) {
        dyn_clear_exclusive(thread->cpu);
        cpu->excl_addr = 0;
    }
    dyn_load(thread->cpu, &regs);

    int interrupt = INT_NONE;
    for (int quantum = 0; interrupt == INT_NONE; quantum++) {
        struct dyn_stop stop;
        running = thread;
        dyn_run(thread->cpu, QUANTUM_TICKS, &stop);
        running = NULL;
        switch (stop.reason) {
            case DYN_QUANTUM:
                if (__atomic_exchange_n(cpu->poked_ptr, false, __ATOMIC_ACQUIRE) || quantum >= QUANTA ||
                        atomic_load_explicit(&mem->lock.writers, memory_order_relaxed) != 0)
                    interrupt = INT_TIMER;
                break;
            case DYN_SVC: interrupt = INT_SYSCALL; break;
            case DYN_UNDEFINED: interrupt = INT_UNDEFINED; break;
            case DYN_BREAKPOINT: interrupt = INT_BREAKPOINT; break;
            case DYN_MISALIGNED: guest_misaligned = true; // fallthrough
            case DYN_FAULT:
            case DYN_FETCH_FAULT:
                interrupt = INT_GPF;
                cpu->segfault_addr = stop.addr;
                cpu->segfault_was_write = stop.write;
                break;
        }
    }
    dyn_store(thread->cpu, &regs);
    arm64_set_nzcv(cpu, cpu->nzcv);
    if (interrupt == INT_GPF)
        cpu->segfault_block_pc = cpu->pc;
    cpu->segfault_precise_pc = 0;   // pc is precise already
    cpu->trapno = interrupt;
    return interrupt;
}

// Nothing here waits for the other threads to be out of guest code, or polls by a page.
void cpu_world_enter(void) {}
void cpu_world_leave(void) {}
void cpu_poll_init(struct cpu_state *UNUSED(cpu)) {}
void cpu_poll_release(struct cpu_state *UNUSED(cpu)) {}

void cpu_poke(struct cpu_state *cpu) {
    __atomic_store_n(cpu->poked_ptr, true, __ATOMIC_SEQ_CST);
}

// What the kernel's diagnostics ask the gadget engine for. There is nothing of the kind here.
volatile addr_t g_watch_page_val, g_watch_pages[2];
volatile uint64_t g_watch_lo, g_watch_hi, g_watch_lo2, g_watch_hi2, g_watch_field;
uint64_t g_watch_field_regs[32], g_watch_field_last_regs[32];
volatile int g_watch_field_hit_count;
void watch_record_memptr(uint64_t addr) { (void) addr; }
void dump_pc_hist(void) {}
void dump_pc_trace(void) {}
void dump_wx_stats(void) {}
void dump_watch_hits(uint64_t lo, uint64_t hi) { (void) lo, (void) hi; }
void dump_stage_trace(void) {}
void dump_block_prof(void) {}
void dump_watch_hits_for(uint64_t page) { (void) page; }
