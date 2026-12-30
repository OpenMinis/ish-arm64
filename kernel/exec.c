#include "kernel/signal.h"
#include "kernel/diag.h"
#include "task.h"
#include "util/signpost.h"
#define _GNU_SOURCE
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "misc.h"
#include "kernel/calls.h"
#include "kernel/ns.h"
#include "kernel/random.h"
#include "kernel/errno.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "kernel/elf.h"
#include "kernel/vdso.h"
#include "kernel/mm.h"
#include "kernel/native_offload.h"
#include "kernel/hvf.h"
#include "kernel/sba.h"
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"   // jit_enabled(): the node flag set differs

// The regexp interpreter (--regexp-interpret-all) was for the gadget engine,
// where the code V8 compiles a regexp to ran slowly through gadgets. With the
// JIT it runs like any other translated code and beats interpreting (dayjs
// parse+format loop -22%), so regexps tier up to compiled code after N runs
// (V8's own default is 1); the one-off ones of a CLI stay interpreted and add
// no translated code. ISH_NODE_REGEXP_TICKS=N in ish's own environment sets
// N; 0 keeps the interpreter (A/B runs).
static const char *node_regexp_flag(void) {
    static const char *flag;
    const char *f = __atomic_load_n(&flag, __ATOMIC_ACQUIRE);
    if (f != NULL)
        return f;
    const char *e = getenv("ISH_NODE_REGEXP_TICKS");
    int n = e != NULL ? atoi(e) : 0;   // default: interpreter. Suite A/B (11 node tools): tier-up at 100 was 9% slower overall (bruno 1.7x) despite +12% on a regexp micro-loop
    if (n <= 0) {
        f = "--regexp-interpret-all";
    } else {
        static char buf[48];   // (two first callers write the same bytes)
        snprintf(buf, sizeof buf, "--regexp-tier-up-ticks=%d", n);
        f = buf;
    }
    __atomic_store_n(&flag, f, __ATOMIC_RELEASE);
    return f;
}
#endif
#include "tools/ptraceomatic-config.h"

#ifdef GUEST_ARM64
uint32_t guest_arm64_hwcap(void); // crypto_helpers.c
#endif


// Use architecture-appropriate ELF structures
#if defined(GUEST_64BIT)
typedef struct elf_header64 exec_elf_header;
typedef struct prg_header64 exec_prg_header;
#else
typedef struct elf_header exec_elf_header;
typedef struct prg_header exec_prg_header;
#endif

struct exec_args {
    // number of arguments
    size_t count;
    // series of count null-terminated strings, plus an extra null for good measure
    const char *args;
};

static inline addr_t align_stack(addr_t sp);
static inline ssize_t user_strlen(addr_t p);
static inline int user_memset(addr_t start, byte_t val, dword_t len);
static inline addr_t copy_string(addr_t sp, const char *string);
static inline addr_t args_copy(addr_t sp, struct exec_args args);
static size_t args_size(struct exec_args args);

static int read_header(struct fd *fd, exec_elf_header *header) {
    int err;
    if (fd->ops->lseek(fd, 0, SEEK_SET))
        return _EIO;
    if ((err = fd->ops->read(fd, header, sizeof(*header))) != sizeof(*header)) {
        if (err < 0)
            return _EIO;
        return _ENOEXEC;
    }
    if (memcmp(&header->magic, ELF_MAGIC, sizeof(header->magic)) != 0
            || (header->type != ELF_EXECUTABLE && header->type != ELF_DYNAMIC)
            || header->bitness != ELF_CLASS
            || header->endian != ELF_LITTLEENDIAN
            || header->elfversion1 != 1
            || header->machine != ELF_MACHINE) {
        return _ENOEXEC;
    }
    return 0;
}

static int read_prg_headers(struct fd *fd, exec_elf_header header, exec_prg_header **ph_out) {
    ssize_t ph_size = sizeof(exec_prg_header) * header.phent_count;
    exec_prg_header *ph = malloc(ph_size);
    if (ph == NULL)
        return _ENOMEM;

    if (fd->ops->lseek(fd, header.prghead_off, SEEK_SET) < 0) {
        free(ph);
        return _EIO;
    }
    if (fd->ops->read(fd, ph, ph_size) != ph_size) {
        free(ph);
        if (errno != 0)
            return _EIO;
        return _ENOEXEC;
    }

    *ph_out = ph;
    return 0;
}

// Whether what is to be mapped lies in the address space and is laid out as it
// can be mapped, as Linux checks it. Nothing of the old program is gone yet.
static bool load_entries_fit(struct fd *fd, const exec_elf_header *header, const exec_prg_header *ph) {
    // half of the address space, so that a bias can be added, and no more
    // zeroes than there may be memory: every page has its entry in a table
#ifdef GUEST_ARM64
    const uint64_t limit = UINT64_C(1) << 47;
#else
    const uint64_t limit = UINT64_C(1) << 31;
#endif
    const uint64_t most_zeroes = UINT64_C(1) << 32;
    struct statbuf stat;
    if (fd->mount == NULL || fd->mount->fs->fstat(fd, &stat) < 0)
        return false;
    bool any = false;
    for (unsigned i = 0; i < header->phent_count; i++) {
        if (ph[i].type != PT_LOAD)
            continue;
        any = true;
        uint64_t start = ph[i].vaddr, size = ph[i].memsize, file = ph[i].filesize, offset = ph[i].offset;
        if (file > size || size > limit || start > limit - size || size - file > most_zeroes)
            return false;
        if (file != 0 && (PGOFFSET(start) != PGOFFSET(offset) || offset > stat.size || file > stat.size - offset))
            return false;
    }
    return any;
}

static int load_entry(exec_prg_header ph, addr_t bias, struct fd *fd) {
    int err;

    addr_t addr = ph.vaddr + bias;
    addr_t offset = ph.offset;
    addr_t memsize = ph.memsize;
    addr_t filesize = ph.filesize;

    // The segment's own rights, as /proc/<pid>/maps and mprotect see them;
    // the executable's text used to show as r--p (nothing here withholds
    // execution from a readable page, so it ran all the same).
    int flags = P_READ;
    if (ph.flags & PH_W) flags |= P_WRITE;
    if (ph.flags & PH_X) flags |= P_EXEC;

    // [T-netfs-host-call] A filesystem may offer no mmap (netfs). The main
    // binary is stopped earlier by its missing x bit, but an ELF interpreter
    // is opened without that check; calling the NULL pointer would kill the
    // app rather than fail the exec.
    if (fd->ops->mmap == NULL)
        return _ENOEXEC;
    // (one that has nothing in the file is all zeroes, below)
    pages_t file_pages = PAGE_ROUND_UP(filesize + PGOFFSET(addr));
    if (filesize == 0)
        file_pages = 0;
    if (file_pages != 0) {
        if ((err = fd->ops->mmap(fd, current->mem, PAGE(addr), file_pages,
                        offset - PGOFFSET(addr), flags, MMAP_PRIVATE)) < 0)
            return err;
        mem_mapped_file(current->mem, PAGE(addr), fd, offset - PGOFFSET(addr));
    }

    if (memsize > filesize) {
        // put zeroes between addr + filesize and addr + memsize, call that bss
        addr_t bss_size = memsize - filesize;

        // first zero the tail from the end of the file mapping to the end
        // of the load entry or the end of the page, whichever comes first
        addr_t file_end = addr + filesize;
        dword_t tail_size = PAGE_SIZE - PGOFFSET(file_end);
        if (tail_size == PAGE_SIZE)
            // if you can calculate tail_size better and not have to do this please let me know
            tail_size = 0;
        // The rest of a page that another entry may have the beginning of. If
        // none has, the page is still to be made.
        if (file_pages == 0 && tail_size != 0 && mem_pt(current->mem, PAGE(addr)) == NULL)
            if ((err = pt_map_nothing(current->mem, PAGE(addr), 1, flags)) < 0)
                return err;

        if (tail_size != 0) {
            // Unlock and lock the mem because the user functions must be
            // called without locking mem.
            write_wrunlock(&current->mem->lock);
            user_memset(file_end, 0, tail_size);
            write_wrlock(&current->mem->lock);
        }
        if (tail_size > bss_size)
            tail_size = bss_size;

        // then map the pages from after the file mapping up to and including the end of bss
        if (bss_size - tail_size != 0) {
            if ((err = pt_map_nothing(current->mem, PAGE_ROUND_UP(addr + filesize),
                    PAGE_ROUND_UP(bss_size - tail_size), flags)) < 0)
                return err;
        }
    }
    return 0;
}

#define NO_HOLE ((addr_t) -1)
static addr_t find_hole_for_elf(exec_elf_header *header, exec_prg_header *ph) {
    // From the lowest to the highest: that they are in order is only a custom.
    addr_t first = (addr_t) -1, last = 0;
    for (int i = 0; i < header->phent_count; i++) {
        if (ph[i].type != PT_LOAD)
            continue;
        if (ph[i].vaddr < first)
            first = ph[i].vaddr;
        if (ph[i].vaddr + ph[i].memsize > last)
            last = ph[i].vaddr + ph[i].memsize;
    }
    pages_t size = first < last ? PAGE_ROUND_UP(last) - PAGE(first) : 0;
    page_t hole = pt_find_hole(current->mem, size);
    return hole == BAD_PAGE ? NO_HOLE : (addr_t) hole << PAGE_BITS;
}

// Who the program runs as that is being started; it is told so on its stack.
static __thread struct { uid_t_ euid, egid; } becomes;
static bool becomes_secure(void) {
    return becomes.euid != current->uid || becomes.egid != current->gid;
}

static bool is_watched(void) {
    lock(&pids_lock);
    bool watched = current->ptrace.traced && (current->parent == NULL || current->parent->euid != 0);
    unlock(&pids_lock);
    return watched;
}

static int elf_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    int err = 0;

    // read the headers
    exec_elf_header header;
    if ((err = read_header(fd, &header)) < 0)
        return err;
    // [FEAT-261209-22] A file that cannot be mapped (a network disk) cannot
    // be loaded. Say so here, before the old program is torn down - found
    // later, the caller was left with no memory and died of SIGSEGV.
    if (fd->ops->mmap == NULL)
        return _EACCES;
    exec_prg_header *ph;
    if ((err = read_prg_headers(fd, header, &ph)) < 0)
        return err;

    // look for an interpreter
    char *interp_name = NULL;
    struct fd *interp_fd = NULL;
    exec_elf_header interp_header;
    exec_prg_header *interp_ph = NULL;
    for (unsigned i = 0; i < header.phent_count; i++) {
        if (ph[i].type != PT_INTERP)
            continue;
        if (interp_name) {
            // can't have two interpreters
            err = _EINVAL;
            goto out_free_interp;
        }

        // a path with its end, as Linux wants it
        err = _ENOEXEC;
        if (ph[i].filesize < 2 || ph[i].filesize > MAX_PATH)
            goto out_free_ph;
        interp_name = malloc(ph[i].filesize);
        err = _ENOMEM;
        if (interp_name == NULL)
            goto out_free_ph;

        // read the interpreter name out of the file
        err = _EIO;
        if (fd->ops->lseek(fd, ph[i].offset, SEEK_SET) < 0)
            goto out_free_interp;
        if (fd->ops->read(fd, interp_name, ph[i].filesize) != ph[i].filesize)
            goto out_free_interp;
        err = _ENOEXEC;
        if (interp_name[ph[i].filesize - 1] != '\0')
            goto out_free_interp;

        // open interpreter and read headers
        interp_fd = generic_open(interp_name, O_RDONLY, 0);
        if (IS_ERR(interp_fd)) {
            err = PTR_ERR(interp_fd);
            goto out_free_interp;
        }
        if ((err = read_header(interp_fd, &interp_header)) < 0) {
            if (err == _ENOEXEC) err = _ELIBBAD;
            goto out_free_interp;
        }
        if ((err = read_prg_headers(interp_fd, interp_header, &interp_ph)) < 0) {
            if (err == _ENOEXEC) err = _ELIBBAD;
            goto out_free_interp;
        }
    }

    // the program is the thread calling execve from here on: the others go
    // first (ish-arm64: go's toolchain switch, an execve with threads running)
    if ((err = exec_kill_other_threads()) < 0)
        goto out_free_interp;

    err = _ENOEXEC;
    if (!load_entries_fit(fd, &header, ph))
        goto out_free_interp;
    err = _ELIBBAD;
    if (interp_name != NULL && !load_entries_fit(interp_fd, &interp_header, interp_ph))
        goto out_free_interp;

    // free the process's memory.
    // from this point on, if any error occurs the process will have to be
    // killed before it even starts. please don't be too sad about it, it's
    // just a process.
    //
    // general_lock protects current->mm. otherwise procfs might read the
    // pointer before it's released and then try to lock it after it's
    // released.
    err = _ENOMEM;
    struct mm *new_mm = mm_new();
    if (new_mm == NULL)
        goto out_free_interp;
    lock(&current->general_lock);
    struct mm *old_mm = current->mm;
    clock_t_ old_maxrss = mem_maxrss_kb(&old_mm->mem);   // ru_maxrss outlives the address space
    task_set_mm(current, new_mm);
    mm_release_from(old_mm, "exec");
    unlock(&current->general_lock);
    lock(&current->group->lock);
    if (current->group->rusage.maxrss < old_maxrss)
        current->group->rusage.maxrss = old_maxrss;
    unlock(&current->group->lock);
    write_wrlock(&current->mem->lock);

    current->mm->exefile = fd_retain(fd);

    addr_t load_addr = 0; // used for AX_PHDR
    bool load_addr_set = false;
    addr_t bias = 0; // offset for loading shared libraries as executables

    // map dat shit!
    for (unsigned i = 0; i < header.phent_count; i++) {
        if (ph[i].type != PT_LOAD)
            continue;

        if (!load_addr_set && header.type == ELF_DYNAMIC) {
            // see giant comment in linux/fs/binfmt_elf.c, around line 950
#ifdef GUEST_64BIT
            // ARM64: Always use dynamic placement to avoid conflicts with
            // V8's CodeRange hint at 0x574c0000 (the x86 bias 0x56555000
            // places large binaries like node right on top of it)
            bias = find_hole_for_elf(&header, ph);
#else
            if (interp_name)
                bias = 0x56555000; // I have no idea how this number was arrived at
            else
                bias = find_hole_for_elf(&header, ph);
#endif
        }

        err = _ENOMEM;
        if (bias == NO_HOLE)
            goto beyond_hope;
        if ((err = load_entry(ph[i], bias, fd)) < 0)
            goto beyond_hope;

        // load_addr is used to get a value for AX_PHDR et al
        if (!load_addr_set) {
            load_addr = bias + ph[i].vaddr - ph[i].offset;
            load_addr_set = true;
        }

        // we have to know where the brk starts
        addr_t brk = bias + ph[i].vaddr + ph[i].memsize;
        if (brk > current->mm->start_brk)
            current->mm->start_brk = current->mm->brk = BYTES_ROUND_UP(brk);
    }

#if ISH_MAC_OPT
    // Start the heap 12KB into a host page (16KB): musl's malloc puts a
    // PROT_NONE page at the first brk, which then is the last page of its
    // host page and the heap starts a host page of its own. fastmem
    // (kernel/sba.h) protects host pages: a guard page sharing one with the
    // heap's first pages sent every access to them the slow way. Linux
    // places the heap at a random distance after the data anyway.
    {
        addr_t chunk = 16 * 1024;
        current->mm->start_brk = current->mm->brk =
            ((current->mm->start_brk + chunk - 1) & ~(chunk - 1)) + chunk - PAGE_SIZE;
    }
#endif
    addr_t entry = bias + header.entry_point;
    addr_t interp_base = 0;
#ifdef GUEST_64BIT
    current->mm->exe_bias = bias;
    current->mm->exe_entry = entry;
#endif

    if (interp_name) {
        // map dat shit! interpreter edition
        interp_base = find_hole_for_elf(&interp_header, interp_ph);
        err = _ENOMEM;
        if (interp_base == NO_HOLE)
            goto beyond_hope;
        for (int i = interp_header.phent_count - 1; i >= 0; i--) {
            if (interp_ph[i].type != PT_LOAD)
                continue;
            if ((err = load_entry(interp_ph[i], interp_base, interp_fd)) < 0)
                goto beyond_hope;
        }
        entry = interp_base + interp_header.entry_point;
    }


    // map vdso
    err = _ENOMEM;
    pages_t vdso_pages = sizeof(vdso_data) >> PAGE_BITS;
    // FIXME disgusting hack: musl's dynamic linker has a one-page hole, and
    // I'd rather not put the vdso in that hole. so find a two-page hole and
    // add one.
    page_t vdso_page = pt_find_hole(current->mem, vdso_pages + 1);
    if (vdso_page == BAD_PAGE)
        goto beyond_hope;
    vdso_page += 1;
#if ISH_SBA && defined(__linux__)
    // Linux: a copy in the shadow window (kernel/sba.h), where fastmem gets
    // at it -- the dynamic linker reads it all at every start, and each of
    // those reads faulted to the slow path
    struct sba_region *vdso_sba = NULL;
    void *vdso_mem = sba_anon(current->mem, vdso_page, vdso_pages, &vdso_sba);
    if (vdso_mem != NULL) {
        memcpy(vdso_mem, vdso_data, sizeof(vdso_data));
        if ((err = pt_map(current->mem, vdso_page, vdso_pages, vdso_mem, 0, P_READ | P_EXEC)) < 0) {
            sba_region_put(vdso_sba);
            goto beyond_hope;
        }
        mem_pt(current->mem, vdso_page)->data->sba = vdso_sba;
    } else
#endif
    if ((err = pt_map(current->mem, vdso_page, vdso_pages, (void *) vdso_data, 0, P_READ | P_EXEC)) < 0)
        goto beyond_hope;
    mem_pt(current->mem, vdso_page)->data->name = "[vdso]";
    current->mm->vdso = vdso_page << PAGE_BITS;
#if !defined(GUEST_64BIT)
    addr_t vdso_entry = current->mm->vdso + ((exec_elf_header *) vdso_data)->entry_point;
#endif

    // map 3 empty "vvar" pages to satisfy ptraceomatic
    page_t vvar_page = pt_find_hole(current->mem, VVAR_PAGES);
    if (vvar_page == BAD_PAGE)
        goto beyond_hope;
    if ((err = pt_map_nothing(current->mem, vvar_page, VVAR_PAGES, P_READ)) < 0)
        goto beyond_hope;
    mem_pt(current->mem, vvar_page)->data->name = "[vvar]";

    // STACK TIME!

#ifdef GUEST_64BIT
    // ARM64: stack near top of 48-bit address space
    if ((err = pt_map_nothing(current->mem, STACK_INIT_PAGE + 1 - STACK_INIT_PAGES, STACK_INIT_PAGES,
                              P_WRITE | P_GROWSDOWN)) < 0)
        goto beyond_hope;
    if ((err = pt_map_nothing(current->mem, STACK_TOP_PAGE, 1, P_READ)) < 0)
        goto beyond_hope;
    write_wrunlock(&current->mem->lock);
    addr_t sp = STACK_TOP_ADDR;
#else
    // allocate 1 page of stack at 0xffffd, and let it grow down
    if ((err = pt_map_nothing(current->mem, 0xffffd, 1, P_WRITE | P_GROWSDOWN)) < 0)
        goto beyond_hope;
    // Map a read-only guard page above the stack (page 0xffffe).
    if ((err = pt_map_nothing(current->mem, 0xffffe, 1, P_READ)) < 0)
        goto beyond_hope;
    // that was the last memory mapping
    write_wrunlock(&current->mem->lock);
    dword_t sp = 0xffffe000;
#endif
    // on 32-bit linux, there's 4 empty bytes at the very bottom of the stack.
    // on 64-bit linux, there's 8. make ptraceomatic happy. (a major theme in this file)
    sp -= sizeof(void *);

    err = _EFAULT;
    // first, copy stuff pointed to by argv/envp/auxv
    // filename, argc, argv
    // Note: lock is already released at this point
    addr_t file_addr = sp = copy_string(sp, file);
    if (sp == 0)
        goto out_free_interp;
    current->mm->env_end = sp;
    addr_t envp_addr = sp = args_copy(sp, envp);
    if (sp == 0)
        goto out_free_interp;
    current->mm->env_start = sp;
    current->mm->argv_end = sp;
    addr_t argv_addr = sp = args_copy(sp, argv);
    if (sp == 0)
        goto out_free_interp;
    current->mm->argv_start = sp;
    sp = align_stack(sp);

#if defined(GUEST_ARM64)
    addr_t platform_addr = sp = copy_string(sp, "aarch64");
#elif defined(GUEST_X86_64)
    addr_t platform_addr = sp = copy_string(sp, "x86_64");
#else
    addr_t platform_addr = sp = copy_string(sp, "i686");
#endif
    if (sp == 0)
        goto out_free_interp;
    // 16 random bytes so no system call is needed to seed a userspace RNG
    char random[16] = {};
    get_random(random, sizeof(random)); // if this fails, eh, no one's really using it
    addr_t random_addr = sp -= sizeof(random);
    if (user_put(sp, random))
        goto out_free_interp;

    // the way linux aligns the stack at this point is kinda funky
    // calculate how much space is needed for argv, envp, and auxv, subtract
    // that from sp, then align, then copy argv/envp/auxv from that down

    // declare elf aux now so we can know how big it is
    struct aux_ent aux[] = {
#if !defined(GUEST_64BIT)
        {AX_SYSINFO, vdso_entry},
#endif
        {AX_SYSINFO_EHDR, current->mm->vdso},
#if defined(GUEST_ARM64)
        {AX_HWCAP, guest_arm64_hwcap()},
#elif defined(GUEST_X86_64)
        {AX_HWCAP, 0x07808111}, // CPUID.1:EDX, see emu/arch/x86/cpuid.h
#else
        {AX_HWCAP, 0x00000000}, // suck that
#endif
        {AX_PAGESZ, PAGE_SIZE},
        {AX_CLKTCK, 0x64},
        {AX_PHDR, load_addr + header.prghead_off},
        {AX_PHENT, sizeof(exec_prg_header)},
        {AX_PHNUM, header.phent_count},
        {AX_BASE, interp_base},
        {AX_FLAGS, 0},
        {AX_ENTRY, bias + header.entry_point},
        {AX_UID, uid_nr(current->uid)},
        {AX_EUID, uid_nr(becomes.euid)},
        {AX_GID, gid_nr(current->gid)},
        {AX_EGID, gid_nr(becomes.egid)},
        {AX_SECURE, becomes_secure()},
        {AX_RANDOM, random_addr},
        {AX_HWCAP2, 0}, // suck that too
        {AX_EXECFN, file_addr},
        {AX_PLATFORM, platform_addr},
        {0, 0}
    };
    sp -= ((argv.count + 1) + (envp.count + 1) + 1) * ELF_PTR_SIZE;
    sp -= sizeof(aux);
    sp &=~ 0xf;

    // now copy down, start using p so sp is preserved
    addr_t p = sp;

    // argc
#if defined(GUEST_64BIT)
    {uint64_t argc64 = argv.count; if (user_put(p, argc64)) return _EFAULT;}
#else
    if (user_put(p, argv.count))
        return _EFAULT;
#endif
    p += ELF_PTR_SIZE;

    // argv
    size_t argc = argv.count;
    while (argc-- > 0) {
#if defined(GUEST_64BIT)
        {uint64_t ptr64 = argv_addr; if (user_put(p, ptr64)) return _EFAULT;}
#else
        if (user_put(p, argv_addr))
            return _EFAULT;
#endif
        argv_addr += user_strlen(argv_addr) + 1;
        p += ELF_PTR_SIZE;
    }
    p += ELF_PTR_SIZE; // null terminator

    // envp
    size_t envc = envp.count;
    while (envc-- > 0) {
#if defined(GUEST_64BIT)
        {uint64_t ptr64 = envp_addr; if (user_put(p, ptr64)) return _EFAULT;}
#else
        if (user_put(p, envp_addr))
            return _EFAULT;
#endif
        envp_addr += user_strlen(envp_addr) + 1;
        p += ELF_PTR_SIZE;
    }
    p += ELF_PTR_SIZE; // null terminator

    // copy auxv
    current->mm->auxv_start = p;
    if (user_put(p, aux))
        goto beyond_hope;
    p += sizeof(aux);
    current->mm->auxv_end = p;

    current->mm->stack_start = sp;
#if defined(GUEST_ARM64)
    current->cpu.sp = sp;
    current->cpu.pc = entry;
    // Zero all general-purpose registers
    memset(current->cpu.regs, 0, sizeof(current->cpu.regs));
    current->cpu.nzcv = 0;
    current->cpu.nf = 0;
    current->cpu.zf = 0;
    current->cpu.cf = 0;
    current->cpu.vf = 0;
    current->cpu.fpcr = 0;
    current->cpu.fpsr = 0;

    // Map V8 compressed pointer range as readable zeros.
    // V8's Zone allocator reuses memory without zeroing. Stale data containing
    // V8 compressed pointers (small integers like 0x9xxxx) can leak into real
    // pointer fields. Mapping these low pages with zeros means accidental
    // dereferences read zeros (NULL) instead of faulting with SIGSEGV.
    // This covers V8 cage offsets 0x80000-0x100000 which are common stale values.
    {
        const char *base_name = strrchr(file, '/');
        base_name = base_name ? base_name + 1 : file;
        if (strcmp(base_name, "node") == 0) {
            // Map zero pages at 0x0-0x100000 (first 1MB)
            // This catches both NULL dereferences and V8 compressed pointers
            page_t guard_start = 0; // page 0
            pages_t guard_pages = 0x100000 / PAGE_SIZE; // 256 pages = 1MB
            write_wrlock(&current->mem->lock);
            int map_err = pt_map_nothing(current->mem, guard_start, guard_pages, P_READ | P_WRITE);
            write_wrunlock(&current->mem->lock);
            (void)map_err; // guard pages are best-effort
        }
    }
#elif defined(GUEST_X86_64)
    memset(current->cpu.regs, 0, sizeof(current->cpu.regs));
    current->cpu.rsp = sp;
    current->cpu.rip = entry;
    current->cpu.tls_ptr = 0;
    current->cpu.gs_base = 0;
    current->cpu.fcw = 0x37f;
    current->cpu.mxcsr = 0x1f80;
    collapse_flags(&current->cpu);
    current->cpu.eflags = 0;
#else
    current->cpu.esp = sp;
    current->cpu.eip = entry;
    current->cpu.fcw = 0x37f;
    current->cpu.mxcsr = 0x1f80;

    // This code was written when I discovered that the glibc entry point
    // interprets edx as the address of a function to call on exit, as
    // specified in the ABI. This register is normally set by the dynamic
    // linker, so everything works fine until you run a static executable.
    current->cpu.eax = 0;
    current->cpu.ebx = 0;
    current->cpu.ecx = 0;
    current->cpu.edx = 0;
    current->cpu.esi = 0;
    current->cpu.edi = 0;
    current->cpu.ebp = 0;
    collapse_flags(&current->cpu);
    current->cpu.eflags = 0;
#endif

    err = 0;
out_free_interp:
    if (interp_name != NULL)
        free(interp_name);
    if (interp_fd != NULL && !IS_ERR(interp_fd))
        fd_close(interp_fd);
    if (interp_ph != NULL)
        free(interp_ph);
out_free_ph:
    free(ph);
    return err;

beyond_hope:
    // TODO force sigsegv
    write_wrunlock(&current->mem->lock);
    goto out_free_interp;
}

static size_t args_size(struct exec_args args) {
    const char *args_end = args.args;
    for (size_t i = 0; i < args.count; i++) {
        args_end += strlen(args_end) + 1;
    }
    // don't forget the very last null terminator
    assert(args_end[0] == '\0');
    args_end++;
    return args_end - args.args;
}

static inline addr_t align_stack(addr_t sp) {
    return sp &~ (addr_t)0xf;
}

static inline addr_t copy_string(addr_t sp, const char *string) {
    sp -= strlen(string) + 1;
    if (user_write_string(sp, string))
        return 0;
    return sp;
}

static inline addr_t args_copy(addr_t sp, struct exec_args args) {
    size_t size = args_size(args);
    sp -= size;
    if (user_write(sp, args.args, size))
        return 0;
    return sp;
}

static inline ssize_t user_strlen(addr_t p) {
    size_t i = 0;
    char c;
    do {
        if (user_get(p + i, c))
            return -1;
        i++;
    } while (c != '\0');
    return i - 1;
}

static inline int user_memset(addr_t start, byte_t val, dword_t len) {
    while (len--)
        if (user_put(start++, val))
            return 1;
    return 0;
}

static int format_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    int err = elf_exec(fd, file, argv, envp);
    if (err != _ENOEXEC)
        return err;
    // other formats would go here
    return _ENOEXEC;
}

static int shebang_exec(struct fd *fd, const char *file, struct exec_args argv, struct exec_args envp) {
    // read the first 128 bytes to get the shebang line out of
    if (fd->ops->lseek(fd, 0, SEEK_SET))
        return _EIO;
    char header[128];
    int size = fd->ops->read(fd, header, sizeof(header) - 1);
    if (size < 0)
        return _EIO;
    header[size] = '\0';

    // only look at the first line
    char *newline = strchr(header, '\n');
    if (newline == NULL)
        return _ENOEXEC;
    *newline = '\0';

    // format: #![spaces]interpreter[spaces]argument[spaces]
    char *p = header;
    if (p[0] != '#' || p[1] != '!')
        return _ENOEXEC;
    p += 2;
    while (*p == ' ')
        p++;
    if (*p == '\0')
        return _ENOEXEC;

    char *interpreter = p;
    while (*p != ' ' && *p != '\0')
        p++;
    if (*p != '\0') {
        *p++ = '\0';
        while (*p == ' ')
            p++;
    }

    char *argument = p;
    // strip trailing whitespace
    p = strchr(p, '\0') - 1;
    while (*p == ' ')
        *p-- = '\0';
    if (*argument == '\0')
        argument = NULL;

    struct exec_args argv_rest = {
        .count = argv.count - 1,
        .args = argv.args + strlen(argv.args) + 1,
    };
    size_t args_rest_size = args_size(argv_rest);
    size_t extra_args_size = strlen(interpreter) + 1 + strlen(file) + 1;
    if (argument)
        extra_args_size += strlen(argument) + 1;
    if (args_rest_size + extra_args_size >= ARGV_MAX)
        return _E2BIG;

    char new_argv_buf[ARGV_MAX];
    struct exec_args new_argv = {.args = new_argv_buf};
    size_t n = 0;
    strcpy(new_argv_buf, interpreter);
    new_argv.count++;
    n += strlen(interpreter) + 1;
    if (argument) {
        strcpy(new_argv_buf + n, argument);
        new_argv.count++;
        n += strlen(argument) + 1;
    }
    strcpy(new_argv_buf + n, file);
    n += strlen(file) + 1;
    new_argv.count++;
    memcpy(new_argv_buf + n, argv_rest.args, args_rest_size);
    new_argv.count += argv_rest.count;

    struct fd *interpreter_fd = generic_open(interpreter, O_RDONLY_ | O_EXEC_, 0);
    if (IS_ERR(interpreter_fd))
        return PTR_ERR(interpreter_fd);
    int err = format_exec(interpreter_fd, interpreter, new_argv, envp);
    fd_close(interpreter_fd);
    return err;
}

int __do_execve(const char *file, struct exec_args argv, struct exec_args envp) {
    ISH_SIGNPOST_SCOPE_BEGIN(exec, "execve", _exec_spid);
    ISH_SIGNPOST_EVENT(exec, "execve_path", "path=%{public}s", file);

    struct fd *fd = generic_open(file, O_RDONLY_ | O_EXEC_, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);

    // [T-ish-exec-fewer-meta-txns] generic_open just stat'ed this fd for its
    // own access check; reuse that instead of a second fstat, which on fakefs
    // is a further meta.db transaction under the one global fs->lock (the
    // only queue left in a 40-way fork+exec storm, ~16 of 40 workers parked
    // on it at any instant in the 2026-09-19 native samples). Same instant
    // as the open, so setuid/mode decisions are unchanged.
    struct statbuf stat = fd->open_stat;
    int err;

    // if nobody has permission to execute, it should be safe to not execute
    const int mounted = fd->place != NULL ? fd->place->flags : 0;
    if (!(stat.mode & 0111) || !S_ISREG(stat.mode) || mounted & MS_NOEXEC_) {
        fd_close(fd);
        return _EACCES;
    }

    // setuid/setgid, which no_new_privs and nosuid turn off, and somebody who
    // looks on and could not become that user
    becomes.euid = current->euid;
    becomes.egid = current->egid;
    if (!current->no_new_privs && !is_watched() && !(mounted & MS_NOSUID_) && ids_are_here(stat.uid, stat.gid)) {
        if (stat.mode & S_ISUID)
            becomes.euid = stat.uid;
        if ((stat.mode & (S_ISGID | S_IXGRP)) == (S_ISGID | S_IXGRP))
            becomes.egid = stat.gid;
    }
    err = format_exec(fd, file, argv, envp);
    if (err == _ENOEXEC) {
        // not for scripts: another file may be there when it is opened again
        becomes.euid = current->euid;
        becomes.egid = current->egid;
        err = shebang_exec(fd, file, argv, envp);
    }
    // who may not read the program does not read its memory either
    const bool readable = access_check(&stat, AC_R) >= 0;
    fd_close(fd);
    if (err < 0)
        return err;

    current->keepcaps = current->kept_setid = current->ns_root = false;
    if (becomes.euid != current->euid || becomes.egid != current->egid)
        current->pdeath_signal = 0;
    // What was saved goes: who gave root away does not get it back.
    current->euid = current->suid = becomes.euid;
    current->egid = current->sgid = becomes.egid;

    // save current->comm
    lock(&current->general_lock);
    const char *basename = strrchr(file, '/');
    if (basename == NULL)
        basename = file;
    else
        basename++;
    strncpy(current->comm, basename, sizeof(current->comm));
    unlock(&current->general_lock);

    update_thread_name();
    ish_diag_exec(strcmp(basename, "node") == 0);   // [FEAT-261027-15]

    // cloexec
    // consider putting this in fd.c?
    // The new program owns its descriptors: a table shared by CLONE_FILES is left
    // to the tasks it was shared with, whose close-on-exec fds stay open. Out of
    // memory for a copy, it goes on sharing.
    fdtable_unshare();
    fdtable_do_cloexec(current->files);

    // reset signal handlers
    lock(&current->sighand->lock);
    for (int sig = 0; sig < NUM_SIGS; sig++) {
        struct sigaction_ *action = &current->sighand->action[sig];
        if (action->handler != SIG_IGN_)
            action->handler = SIG_DFL_;
    }
    current->altstack = 0;
    current->altstack_size = 0;
    unlock(&current->sighand->lock);

    current->did_exec = true;
    current->undumpable = becomes_secure() || !readable;
    vfork_notify(current);

    if (current->ptrace.traced) {
        lock(&pids_lock);
        send_signal(current, SIGTRAP_, (struct siginfo_) {
            .code = SI_USER_,
            .kill.pid = current->pid,
            .kill.uid = current->uid,
        });
        unlock(&pids_lock);
    }

    ISH_SIGNPOST_SCOPE_END(exec, "execve", _exec_spid);
    return 0;
}

int do_execve(const char *file, size_t argc, const char *argv_p, const char *envp_p) {
    struct exec_args argv = {.count = argc, .args = argv_p};
    struct exec_args envp = {.args = envp_p};
    while (*envp_p != '\0') {
        envp_p += strlen(envp_p) + 1;
        envp.count++;
    }
    return __do_execve(file, argv, envp);
}

static ssize_t user_read_string_array(addr_t addr, char *buf, size_t max) {
    size_t i = 0;
    size_t p = 0;
    for (;;) {
#if defined(GUEST_64BIT)
        uint64_t str_addr64;
        if (user_get(addr + i * ELF_PTR_SIZE, str_addr64))
            return _EFAULT;
        addr_t str_addr = (addr_t) str_addr64;
#else
        addr_t str_addr;
        if (user_get(addr + i * sizeof(addr_t), str_addr))
            return _EFAULT;
#endif
        if (str_addr == 0)
            break;
        size_t str_p = 0;
        for (;;) {
            if (p >= max)
                return _E2BIG;
            if (user_get(str_addr + str_p, buf[p]))
                return _EFAULT;
            str_p++;
            p++;
            if (buf[p - 1] == '\0')
                break;
        }
        i++;
    }
    if (p >= max)
        return _E2BIG;
    buf[p] = '\0';
    return i;
}

// [T-ish-offload-path-scope] OpenMinis#288. True only when `path` exists, can
// be read, and starts with "#!". Every failure — missing file, unreadable, a
// directory, a short file — answers false, which leaves the offload decision
// exactly where the path policy put it (see the call site for why a missing
// file must not block the offload). Reads two bytes; only reached for the
// handful of generic offload names, never on an ordinary exec.
static bool guest_file_is_shebang_script(const char *path) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return false;
    char magic[2];
    ssize_t n = fd->ops->read ? fd->ops->read(fd, magic, sizeof(magic)) : -1;
    fd_close(fd);
    return n == 2 && magic[0] == '#' && magic[1] == '!';
}

static dword_t do_execve_user(const char *filename, addr_t argv_addr, addr_t envp_addr);

dword_t sys_execve(addr_t filename_addr, addr_t argv_addr, addr_t envp_addr) {
    char filename[MAX_PATH];
    if (user_read_string(filename_addr, filename, sizeof(filename)))
        return _EFAULT;
    return do_execve_user(filename, argv_addr, envp_addr);
}

// fexecve() is this with AT_EMPTY_PATH
dword_t sys_execveat(fd_t at_f, addr_t filename_addr, addr_t argv_addr, addr_t envp_addr, int_t flags) {
    char name[MAX_PATH], filename[MAX_PATH];
    if (user_read_string(filename_addr, name, sizeof(name)))
        return _EFAULT;
    STRACE("execveat(%d, \"%.1000s\", %#x)", at_f, name, flags);
    if (flags & ~(AT_EMPTY_PATH_ | AT_SYMLINK_NOFOLLOW_))
        return _EINVAL;
    if (name[0] == '\0' && !(flags & AT_EMPTY_PATH_))
        return _ENOENT;
    if (name[0] == '/' || (at_f == AT_FDCWD_ && name[0] != '\0'))
        return do_execve_user(name, argv_addr, envp_addr);

    FD_HELD at = at_f == AT_FDCWD_ ? fs_pwd(current->fs) : f_get_retained(at_f);
    if (at == NULL)
        return _EBADF;
    if (at->mount == NULL)
        return _EACCES;
    int err = generic_getpath(at, filename);
    if (err < 0)
        return err;
    path_from_root(filename);   // do_execve() begins there
    size_t len = strlen(filename);
    if (name[0] != '\0' && snprintf(filename + len, sizeof(filename) - len, "/%s", name) >= (int) (sizeof(filename) - len))
        return _ENAMETOOLONG;
    return do_execve_user(filename, argv_addr, envp_addr);
}

static dword_t do_execve_user(const char *filename, addr_t argv_addr, addr_t envp_addr) {
    int err = _ENOMEM;
    char *argv = malloc(ARGV_MAX);
    if (argv == NULL)
        goto err_free_argv;
    ssize_t argc = user_read_string_array(argv_addr, argv, ARGV_MAX);
    if (argc < 0) {
        err = argc;
        goto err_free_argv;
    }

    char *envp = malloc(ARGV_MAX);
    if (envp == NULL)
        goto err_free_envp;
    if (envp_addr != 0) {
        err = user_read_string_array(envp_addr, envp, ARGV_MAX);
        if (err < 0)
            goto err_free_envp;
    } else {
        // Do not take advantage of this nonstandard and nonportable misfeature!
        // - Michael Kerrisk, execve(2)
        envp[0] = envp[1] = '\0';
    }

    STRACE("execve(\"%.1000s\", {", filename);
    const char *args = argv;
    while (*args != '\0') {
        STRACE("\"%.1000s\", ", args);
        args += strlen(args) + 1;
    }
    STRACE("}, {");
    args = envp;
    while (*args != '\0') {
        STRACE("\"%.1000s\", ", args);
        args += strlen(args) + 1;
    }
    STRACE("})");

    // One-line exec trace (opt-in via ISH_EXEC_TRACE env at host startup).
    // Lets us correlate V8 crashes with the specific child command.
    if (ish_exec_trace()) {
        char argbuf[512];
        size_t p = 0;
        const char *a = argv;
        int n = 0;
        while (*a != '\0' && p < sizeof(argbuf) - 4 && n < 8) {
            int wrote = snprintf(argbuf + p, sizeof(argbuf) - p,
                                 "%s%.200s", n == 0 ? "" : " ", a);
            if (wrote < 0 || (size_t)wrote >= sizeof(argbuf) - p) break;
            p += wrote;
            a += strlen(a) + 1;
            n++;
        }
        argbuf[sizeof(argbuf) - 1] = 0;
        printk("EXEC[pid=%d ppid=%d]: %.200s [%s]\n",
               current->pid,
               current->parent ? current->parent->pid : 0,
               filename, argbuf);
    }

#if defined(GUEST_ARM64)
#if ISH_HVF
    // Natively, in a VM (kernel/hvf.h), guest code needs none of what is
    // injected below to work around emulating it: allocator, thread counts,
    // V8 without its compilers. What changes behavior (NO_COLOR and the
    // like) stays, and so does GODEBUG=asyncpreemptoff=1: Go's preemption
    // signals break Go programs in the JIT too (esbuild: 2 runs in 12).
    // (A thread that gets no vCPU runs it emulated anyway.)
    bool native = hvf_on();
#define EMULATED (!native)
#else
#define EMULATED 1
#endif
    // Force-inject environment variables into every execve'd process.
    // mode=0: inject only if not present, mode=1: replace existing value
    static const struct { const char *kv; size_t prefix_len; int mode; } inject_envs[] = {
        // Not here any more: PYTHONMALLOC=malloc and PYTHONDONTWRITEBYTECODE=1,
        // from when the emulator was unreliable. The first made Python 10-40%
        // slower, the second made it compile every module that came without a
        // .pyc (all that uv installs) at every start, 2.6 times as long.
        { "NO_COLOR=1", 9, 0 },                // Disable color output
        { "PIP_PROGRESS_BAR=off", 17, 0 },     // Disable pip progress bar
        // Go async preemption sends SIGURG and reads/modifies mcontext at a
        // fixed offset. Our JIT delivers signals at gadget boundaries, not at
        // the exact interrupted instruction, so the PC in the signal frame is
        // imprecise. cpu_poke reduces latency but can't fix PC precision.
        // Cooperative preemption (function-call checkpoints) works correctly.
        { "GODEBUG=asyncpreemptoff=1", 8, 0 }, // Disable Go async preemption
        // Limit Go threads to reduce TLB stale-pointer crashes from concurrent
        // page table modifications. GOMAXPROCS=2 is sufficient for most Go CLI
        // tools and eliminates nearly all multi-thread race conditions.
        { "GOMAXPROCS=2", 11, 0 },             // Limit Go thread count
    };
    for (size_t vi = 0; vi < sizeof(inject_envs)/sizeof(inject_envs[0]); vi++) {
#if ISH_HVF
        if (native && strncmp(inject_envs[vi].kv, "GOMAXPROCS=", 11) == 0)
            continue;
#endif
        char *e = envp;
        char *found_at = NULL;
        while (*e != '\0') {
            if (strncmp(e, inject_envs[vi].kv, inject_envs[vi].prefix_len) == 0)
                found_at = e;
            e += strlen(e) + 1;
        }
        size_t total_used = (e - envp) + 1; // includes final \0
        if (found_at != NULL && inject_envs[vi].mode == 1) {
            // Replace: remove old value, then append new one
            size_t old_len = strlen(found_at) + 1;
            size_t tail = total_used - (found_at - envp) - old_len;
            memmove(found_at, found_at + old_len, tail);
            total_used -= old_len;
            found_at = NULL; // treat as not found so it gets appended
        }
        if (found_at == NULL) {
            size_t inject_len = strlen(inject_envs[vi].kv) + 1;
            if (total_used + inject_len + 1 <= ARGV_MAX) {
                memcpy(envp + total_used - 1, inject_envs[vi].kv, inject_len);
                envp[total_used - 1 + inject_len] = '\0';
            }
        }
    }

    // [T-ish-go-build-parallel] GOMAXPROCS=2 above also sets how many
    // packages `go build` / `go test` / `go vet` work on at once (-p defaults
    // to GOMAXPROCS): two, whatever the CPU count, so a build used 2 of 12
    // cores (sing-box: 574 s, 35 s natively). Many processes at once are not
    // what GOMAXPROCS=2 is there for: compiling std with -p=12 at
    // GOMAXPROCS=2 gave the native output in 10 runs of 10 and took as long
    // as GOMAXPROCS=12, which miscompiled in about one run of seven. So give
    // the go command its -p back through GOFLAGS (flags a go subcommand does
    // not have are ignored there), unless GOFLAGS already sets one.
    if (EMULATED) {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus > 2) {
            char *e = envp, *found_at = NULL;
            while (*e != '\0') {
                if (strncmp(e, "GOFLAGS=", 8) == 0)
                    found_at = e;
                e += strlen(e) + 1;
            }
            size_t total_used = (e - envp) + 1;
            char entry[256];
            bool has_p = false;
            if (found_at != NULL) {
                const char *v = found_at + 8;
                has_p = strncmp(v, "-p=", 3) == 0 || strstr(v, " -p=") != NULL ||
                        strncmp(v, "-p ", 3) == 0 || strstr(v, " -p ") != NULL;
                if (!has_p && snprintf(entry, sizeof(entry), "%s -p=%ld", found_at, cpus) >= (int) sizeof(entry))
                    has_p = true;   // too long to rewrite: leave it alone
            } else {
                snprintf(entry, sizeof(entry), "GOFLAGS=-p=%ld", cpus);
            }
            if (!has_p) {
                size_t entry_len = strlen(entry) + 1;
                size_t old_len = found_at ? strlen(found_at) + 1 : 0;
                if (total_used - old_len + entry_len + 1 <= ARGV_MAX) {
                    if (found_at != NULL) {
                        size_t tail = total_used - (found_at - envp) - old_len;
                        memmove(found_at, found_at + old_len, tail);
                        total_used -= old_len;
                    }
                    memcpy(envp + total_used - 1, entry, entry_len);
                    envp[total_used - 1 + entry_len] = '\0';
                }
            }
        }
    }

    // Inject V8 flags for Node.js: the default set, or the jitless set as an explicit fallback
    // (both below). The notes that follow are about the jitless set, which was added
    // to work around scope corruption in emulation.
    // --jitless: disable JIT (avoids V8 code generation incompatible with our JIT)
    // --predictable: disable concurrent GC/compilation (avoids race conditions)
    // --no-lazy: eager compilation (avoids Zone reuse patterns that corrupt scopes)
    // --single-generation: skip young generation (reduces GC-triggered Zone resets)
    // --lite-mode: reduces Zone churn by disabling feedback vectors & optimizer
    // --no-compilation-cache: prevent stale cached compilations from reusing Zones
    // --no-flush-bytecode: keep compiled bytecode alive, avoid recompilation churn
    // --no-lazy-compile-dispatcher: single-thread parsing to reduce concurrent Zones
    // --no-parallel-compile-tasks: single-thread compilation to reduce concurrent Zones
    // --no-concurrent-recompilation: disable background recompilation
    {
        const char *base = strrchr(filename, '/');
        base = base ? base + 1 : filename;
        if (strcmp(base, "node") == 0 && EMULATED) {
            // Fallback (jitless) mode, see the mode choice below.
            static const char *inject_args_jitless[] = {
                "--jitless",
                "--no-lazy",
                // Force single-threaded V8: in jitless mode the worker pool
                // has no JIT to do, but V8 still creates the threads and
                // they spend ~3s/startup blocked on futex/epoll waiting for
                // the (slow, emulated) main thread. Disabling them cuts
                // `node -e 0` from 2.3s → 0.35s on iSH ARM64. Validated
                // 2026-05-05 via syscall profile.
                "--no-concurrent-marking",
                "--no-concurrent-recompilation",
                "--no-lazy-compile-dispatcher",
                "--predictable",
                // [T-ish-node-cage-commit] Skip the young generation. The
                // comment block above always described this flag but the
                // array never carried it. Measured 2026-08-27 on iPhone 11:
                // V8 startup commits ~5 x 128MB cage chunks (~640MB); with
                // --single-generation the commit drops by ~190MB
                // (164k -> 113k guest pages) because the semi-space chunks
                // are never created. Pure memory win for iSH's interpreted
                // workloads; the young-gen GC it disables exists to serve
                // allocation-heavy JIT throughput we don't have.
                "--single-generation",
            };
            // Default mode: node as it ships, with real WebAssembly (and with it undici's own fetch
            // and every package that loads wasm), no polyfill needed. Only V8's JS tiers and
            // native regexp code are off, so JS runs in the interpreter: code V8 generates at run
            // time runs through the gadgets, while its interpreter and builtins are part of the
            // node binary, which an AOT image runs natively. --no-lazy is left out: eager
            // compilation made large CLIs start ~25% slower and the Zone problem it was added for
            // did not show up. Measured 2026-10-01 on the Mac CLI (pure AOT build, node image
            // recorded in this mode): 9 agent workloads 15.6s -> 14.0s, 13 MCP servers start
            // 10-27% faster (mcp-remote only starts in this mode).
            // TurboFan stays on: even through the gadgets its code beats interpreting by 3-8 times
            // (a counting loop 18s -> 12s on the iPhone, 3.0s -> 2.0s with the JIT). But at V8's
            // own threshold (500) it compiles functions that a short command never earns back:
            // npm --version and a 0.3 s script took 13-16% longer than with --no-opt. Waiting for
            // 100000 invocations takes that away and keeps the gain, as a hot loop is replaced
            // while it runs. This flag, not --invocation-count-for-turbofan: node 20 refuses to
            // start with that one. Maglev on top gained nothing. Measured 2026-12-23.
            static const char *inject_args_default[] = {
                "--no-sparkplug",
                "--no-maglev",
                "--regexp-interpret-all",
                "--no-concurrent-marking",
                "--no-concurrent-recompilation",
                "--no-lazy-compile-dispatcher",
                "--single-generation",
                "--minimum-invocations-after-ic-update=100000",
            };
            // The jitless fallback is explicit: ISH_NODE_MODE=jitless in the new program's
            // environment (so it also reaches the node that npx or a shebang starts), or a
            // caller that passes --jitless / --no-expose-wasm itself. Both of those flags take
            // WebAssembly away, and Node's own undici calls WebAssembly.compile() when it loads,
            // so they need the jitless set with wasm-polyfill.js.
            // ISH_NODE_FLAGS="--x --y" in the new program's environment replaces the
            // default set (an A/B aid: every flag above is a tradeoff).
            bool jitless = false;
            const char *flags_env = NULL;
            // The default set stays with the host-native JIT too. V8's tiers do beat the
            // interpreter there (2026-12-25, Mac, node 24: a CPU-bound JS mix 10.5 s -> 2.3 s
            // inside the script, `npm --version` 0.28 -> 0.6 s CPU for the compiles it never
            // earns back), but their code is translated too and does not fit the 120 MB code
            // region (asbestos/guest-arm64/jit.c REGION_SIZE): a webpack build flushed the
            // region 13 times and took 221 s instead of 65 s. ISH_NODE_FLAGS="" (empty)
            // injects nothing but the heap size, for measuring again once the region grows.
            for (const char *e = envp; *e != '\0'; e += strlen(e) + 1) {
                if (strcmp(e, "ISH_NODE_MODE=jitless") == 0)
                    jitless = true;
                else if (strncmp(e, "ISH_NODE_FLAGS=", 15) == 0)
                    flags_env = e + 15;
            }
            // node's own options come before the script; what follows it belongs to the script
            for (const char *a = argv + strlen(argv) + 1; *a != '\0'; a += strlen(a) + 1) {
                if (a[0] != '-' || strcmp(a, "--") == 0)
                    break;
                if (strcmp(a, "--jitless") == 0 || strcmp(a, "--no-expose-wasm") == 0)
                    jitless = true;
            }
            ish_diag_node_mode(jitless);   // [FEAT-261027-15]
            // Conditionally inject --require for polyfill files that exist in guest fs.
            // With real WebAssembly (the default mode) only the fetch transport is used.
            static const char *optional_requires[] = {
                "--require=/lib/wasm-polyfill.js",    // WebAssembly shim (must load first)
                "--require=/lib/fetch-polyfill.js",   // undici dispatcher on native http/https
            };
            const char *inject_args[16]; // base args + optional requires
            size_t inject_count = 0;
            char flags_buf[512];         // ISH_NODE_FLAGS tokens live here
            // V8 sizes its heap from the machine's RAM, and the guest's RAM is
            // what the host allows (ish_guest_ram_bytes): a quarter of that,
            // between the 512MB a 2GB iPhone allowance had before and V8's own
            // 4GB ceiling. A caller's own --max-old-space-size comes later in
            // argv and wins.
            char heap_flag[48];
            {
                uint64_t mb = ish_guest_ram_bytes() / 4 >> 20;
                if (mb < 512) mb = 512;
                if (mb > 4096) mb = 4096;
                snprintf(heap_flag, sizeof(heap_flag), "--max-old-space-size=%llu", (unsigned long long) mb);
            }
            inject_args[inject_count++] = heap_flag;
            if (jitless) {
                for (size_t i = 0; i < sizeof(inject_args_jitless)/sizeof(inject_args_jitless[0]); i++)
                    inject_args[inject_count++] = inject_args_jitless[i];
            } else if (flags_env != NULL) {
                snprintf(flags_buf, sizeof(flags_buf), "%s", flags_env);   // no strlcpy in older glibc or Windows
                char *save = NULL;
                for (char *tok = strtok_r(flags_buf, " ", &save); tok != NULL && inject_count < 13; tok = strtok_r(NULL, " ", &save))
                    inject_args[inject_count++] = tok;
            } else {
                for (size_t i = 0; i < sizeof(inject_args_default)/sizeof(inject_args_default[0]); i++) {
                    const char *a = inject_args_default[i];
#ifdef ISH_JIT
                    if (jit_enabled() && strcmp(a, "--regexp-interpret-all") == 0)
                        a = node_regexp_flag();   // (see above)
#endif
                    inject_args[inject_count++] = a;
                }
            }
            for (size_t i = jitless ? 0 : 1; i < sizeof(optional_requires)/sizeof(optional_requires[0]); i++) {
                // Extract path after "--require="
                const char *path = optional_requires[i] + 10; // strlen("--require=")
                struct fd *fd = generic_open(path, O_RDONLY_, 0);
                if (!IS_ERR(fd)) {
                    fd_close(fd);
                    inject_args[inject_count++] = optional_requires[i];
                }
            }
            // The V8 flags are process-wide once V8 has them, but node keeps them in
            // process.execArgv too, which a Worker inherits and refuses
            // (ERR_WORKER_INVALID_EXEC_ARGV): yarn, vitest, nx. The preload takes them
            // out of execArgv (fs/proc/ish.c); there when /proc is mounted.
            {
                static const char prelude[] = "--require=/proc/ish/node-prelude.js";
                struct fd *fd = generic_open(prelude + 10, O_RDONLY_, 0);
                if (!IS_ERR(fd)) {
                    fd_close(fd);
                    inject_args[inject_count++] = prelude;
                }
            }
            for (size_t ai = 0; ai < inject_count; ai++) {
                const char *arg = inject_args[ai];
                size_t arg_len = strlen(arg) + 1; // includes NUL

                // Find end of argv buffer
                char *p = argv;
                while (*p != '\0')
                    p += strlen(p) + 1;
                size_t total_used = (p - argv) + 1;

                // Check if already present
                bool found = false;
                char *q = argv;
                while (*q != '\0') {
                    if (strcmp(q, arg) == 0) { found = true; break; }
                    q += strlen(q) + 1;
                }

                if (!found && total_used + arg_len + 1 <= ARGV_MAX) {
                    char *after_argv0 = argv + strlen(argv) + 1;
                    size_t tail = total_used - (after_argv0 - argv);
                    memmove(after_argv0 + arg_len, after_argv0, tail);
                    memcpy(after_argv0, arg, arg_len);
                    argc++;
                }
            }
        }

#if ISH_HVF
        // In the VM node runs as it ships but for Sparkplug: the node 22.15.1
        // of Minis' rootfs fails in Sparkplug code on any arm64 Linux (docker
        // too: a V8 fatal error in new FileHandle(), then a hang), and doing
        // without it costs node ~6%.
        if (strcmp(base, "node") == 0 && native) {
            static const char arg[] = "--no-sparkplug";
            char *p = argv;
            while (*p != '\0')
                p += strlen(p) + 1;
            size_t total_used = (p - argv) + 1;
            bool found = false;
            for (char *q = argv; *q != '\0'; q += strlen(q) + 1)
                found = found || strcmp(q, arg) == 0;
            if (!found && total_used + sizeof(arg) + 1 <= ARGV_MAX) {
                char *after_argv0 = argv + strlen(argv) + 1;
                memmove(after_argv0 + sizeof(arg), after_argv0, total_used - (after_argv0 - argv));
                memcpy(after_argv0, arg, sizeof(arg));
                argc++;
            }
        }
#endif

        // Inject LD_PRELOAD for zero_malloc.so to zero large malloc/free.
        // V8's Zone allocator reuses freed memory without zeroing, causing
        // stale pointer dereferences. This library zeros blocks >= 4096 bytes
        // on both malloc and free (Zone segments are >= 8KB).
        if (strcmp(base, "node") == 0 && EMULATED) {
            static const char *ld_preload = "LD_PRELOAD=/lib/zero_free.so";
            size_t env_len = strlen(ld_preload) + 1;

            // Check if LD_PRELOAD is already set
            bool found = false;
            char *q = envp;
            while (*q != '\0') {
                if (strncmp(q, "LD_PRELOAD=", 11) == 0) { found = true; break; }
                q += strlen(q) + 1;
            }
            // Only Minis' rootfs has it. Without this check ld.so of a glibc
            // node complained on stderr at every start.
            if (!found) {
                struct fd *lib = generic_open("/lib/zero_free.so", O_RDONLY_, 0);
                found = IS_ERR(lib);
                if (!found)
                    fd_close(lib);
            }
            if (!found) {
                char *p = envp;
                while (*p != '\0')
                    p += strlen(p) + 1;
                size_t total_used = (p - envp) + 1;
                if (total_used + env_len + 1 <= ARGV_MAX) {
                    memcpy(p, ld_preload, env_len);
                    p[env_len] = '\0';
                }
            }
        }
    }
#undef EMULATED
#endif

    // Native offload: check if this binary should run natively on the host.
    // [T-ish-offload-path-scope] OpenMinis#288: path policy + env escape hatch
    // are applied inside the lookup; the #! check below needs the filesystem.
    bool offload_is_generic = false;
    const char *native_path = native_offload_lookup_exec(filename, envp, &offload_is_generic);
    // A generic offload (ffmpeg) must never take over a text script, even at a
    // system path — a wrapper like `#!/bin/sh ... exec /opt/real/ffmpeg "$@"`
    // is the user asking for THEIR ffmpeg, and belongs to shebang_exec.
    //
    // A file that does not exist is NOT a reason to skip: busybox ash execs
    // each PATH directory in turn, so the first whitelisted candidate
    // (/usr/local/bin/ffmpeg) is routinely absent, and offloading it is how a
    // bare `ffmpeg` reaches the native build at all.
    if (native_path && offload_is_generic && guest_file_is_shebang_script(filename)) {
        // a guest target is usually that script itself (/usr/local/bin/ffmpeg)
        if (strncmp(native_path, NATIVE_OFFLOAD_GUEST_PREFIX, strlen(NATIVE_OFFLOAD_GUEST_PREFIX)) != 0)
            printk("native_offload: %s is a #! script, running it as one\n", filename);
        native_path = NULL;
    }
    if (native_path && strncmp(native_path, NATIVE_OFFLOAD_GUEST_PREFIX,
                               strlen(NATIVE_OFFLOAD_GUEST_PREFIX)) == 0) {
        const char *target = native_path + strlen(NATIVE_OFFLOAD_GUEST_PREFIX);
        native_path = NULL;
        if (strcmp(target, filename) != 0) {
            err = do_execve(target, argc, argv, envp);
            if (err != _ENOENT)
                goto err_free_envp;
            printk("native_offload: %s: no %s, running the guest's own file\n", filename, target);
        }
    }
    if (native_path) {
        // native_offload_exec calls do_exit() on success, which unwinds via
        // pthread_exit() and skips the err_free_{argv,envp} labels below.
        // Register pthread cleanup handlers so the ARGV_MAX-sized buffers are
        // freed on that unwind path; without them each native-offloaded exec
        // (ffmpeg, minis-open, …) leaks ~2 × ARGV_MAX per process.
        pthread_cleanup_push(free, envp);
        pthread_cleanup_push(free, argv);
        err = native_offload_exec(native_path, filename, argc, argv, envp);
        // Only reach here on fallback. Do not execute cleanups — the normal
        // err_free_{argv,envp} path below will free them.
        pthread_cleanup_pop(0);
        pthread_cleanup_pop(0);
        if (err == 0) {
            // Should not reach here (do_exit doesn't return), but just in case
            goto err_free_envp;
        }
        // Fall through to emulated exec on failure
        printk("native_offload: fallback to emulated exec for %s\n", filename);
    }

    err = do_execve(filename, argc, argv, envp);

err_free_envp:
    free(envp);
err_free_argv:
    free(argv);
    return err;
}
