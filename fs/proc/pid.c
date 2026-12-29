#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/memory.h"
#include "kernel/calls.h"
#include "kernel/resource.h"
#include "fs/proc.h"
#include "fs/fd.h"
#include "fs/tty.h"
#include "kernel/fs.h"
#include "kernel/vdso.h"
#include "kernel/ns.h"
#include "util/sync.h"
#include "fs/path.h"
#include "kernel/cgroup.h"

static void proc_pid_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", proc_nr(entry->pid));
}

static struct task *proc_get_task(struct proc_entry *entry) {
    lock(&pids_lock);
    struct task *task = pid_get_task(entry->pid);
    // Also reject tasks that are mid-exit: sighand/group may already be freed.
    if (task != NULL && (task->exiting || task->sighand == NULL || task->group == NULL))
        task = NULL;
    if (task == NULL)
        unlock(&pids_lock);
    return task;
}
static void proc_put_task(struct task *UNUSED(task)) {
    unlock(&pids_lock);
}

// The task's fd table with a reference of the caller's own, or NULL once
// do_exit has detached it (under general_lock). Called with pids_lock held.
static struct fdtable *proc_task_files(struct task *task) {
    lock(&task->general_lock);
    struct fdtable *files = task->files;
    if (files != NULL)
        files->refcount++;
    unlock(&task->general_lock);
    return files;
}

struct mem_pages {
    unsigned long total;     // VmSize
    unsigned long resident;  // VmRSS
    unsigned long shared;
};

// Count mapped pages by walking the page table. Reporting all-zeros here
// breaks runtimes (e.g. Bun/JSC) that derive pool/lock sizes from the
// reported VM size and reject a value of 0 ("Invalid value for lock: 0").
//
// [T-ish-exit-mm-general-lock] general_lock, held by the caller, is what
// keeps task->mem alive while we walk it (do_exit unpublishes the mm under it).
static struct mem_pages proc_count_pages(struct task *task) {
    struct mem_pages n = {0};
    struct mem *mem = task->mem;
    if (mem == NULL)
        return n;
#ifdef GUEST_64BIT
    // O(1) from the counters pt_used_adjust keeps. The walk below held the
    // global pids_lock (proc_get_task) for the whole of a multi-GB address
    // space: ClickHouse reads /proc/thread-self/{stat,io} from every worker
    // thread per pipeline step, which serialized them (count query 1.4 -> 5 s).
    // mem_pt() only returns entries with data, so total == resident here too.
    n.total = n.resident = __atomic_load_n(&mem->resident, __ATOMIC_RELAXED);
    n.shared = __atomic_load_n(&mem->resident_shared, __ATOMIC_RELAXED);
    return n;
#else
    read_wrlock(&mem->lock);
    page_t page = 0;
    while (page < MEM_PAGES) {
        struct pt_entry *pt = mem_pt(mem, page);
        if (pt != NULL) {
            n.total++;
            // A page backed by real data (not a pure PROT_NONE
            // reservation / lazy anon) counts as resident.
            if (pt->data != NULL) {
                n.resident++;
                if (pt->flags & P_SHARED)
                    n.shared++;
            }
        }
        mem_next_page(mem, &page);
    }
    read_wrunlock(&mem->lock);
    return n;
#endif
}

static int proc_pid_stat_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    struct rusage_ rusage = rusage_get_group(task->group);
    lock(&task->general_lock);
    struct mem_pages pages = proc_count_pages(task);
    lock(&task->group->lock);
    lock(&task->sighand->lock);

    proc_printf(buf, "%d ", proc_nr(task->pid));
    proc_printf(buf, "(%.16s) ", task->comm);
    proc_printf(buf, "%c ",
            task->zombie ? 'Z' :
            task->group->stopped ? 'T' :
            'R'); // I have no visibility into sleep state at the moment
    proc_printf(buf, "%d ", task->parent ? proc_nr(task->parent->pid) : 0);
    proc_printf(buf, "%d ", proc_nr(task->group->pgid));
    proc_printf(buf, "%d ", proc_nr(task->group->sid));
    struct tty *tty = task->group->tty;
    proc_printf(buf, "%d ", tty ? dev_make(tty->driver->major, tty->num) : 0);
    proc_printf(buf, "%d ", tty ? proc_nr(tty->fg_group) : 0);
    proc_printf(buf, "%u ", 0); // flags

    // page faults (no data available)
    proc_printf(buf, "%lu ", 0l); // minor faults
    proc_printf(buf, "%lu ", 0l); // children minor faults
    proc_printf(buf, "%lu ", 0l); // major faults
    proc_printf(buf, "%lu ", 0l); // children major faults

    // what getrusage returns, in clock ticks: top and ps show it
    struct rusage_ *children = &task->group->children_rusage;
    proc_printf(buf, "%lu ", (unsigned long) clock_from_timeval(rusage.utime));
    proc_printf(buf, "%lu ", (unsigned long) clock_from_timeval(rusage.stime));
    proc_printf(buf, "%ld ", (long) clock_from_timeval(children->utime));
    proc_printf(buf, "%ld ", (long) clock_from_timeval(children->stime));

    proc_printf(buf, "%ld ", 20l + task->nice); // priority
    proc_printf(buf, "%ld ", (long) task->nice);
    proc_printf(buf, "%ld ", list_size(&task->group->threads));
    proc_printf(buf, "%ld ", 0l); // itimer value (deprecated, always 0)
    // codex keeps (pid, starttime) to know its background server again, and
    // refused to start with 0 ("failed to read start time for pid-managed
    // app-server"). In clock ticks (100 a second) since boot.
    proc_printf(buf, "%llu ", task->start_ticks);

    proc_printf(buf, "%lu ", pages.total << PAGE_BITS); // vsize
    proc_printf(buf, "%ld ", (long) pages.resident); // rss
    proc_printf(buf, "%lu ", 0l); // rss limit

    // bunch of shit that can only be accessed by a debugger
    proc_printf(buf, "%lu ", 0l); // startcode
    proc_printf(buf, "%lu ", 0l); // endcode
    proc_printf(buf, "%lu ", task->mm ? task->mm->stack_start : 0);
    proc_printf(buf, "%lu ", 0l); // kstkesp
    proc_printf(buf, "%lu ", 0l); // kstkeip

    proc_printf(buf, "%lu ", (unsigned long) task->pending & 0xffffffff);
    proc_printf(buf, "%lu ", (unsigned long) task->blocked & 0xffffffff);
    uint32_t ignored = 0;
    uint32_t caught = 0;
    for (int i = 0; i < 32; i++) {
        if (task->sighand->action[i].handler == SIG_IGN_)
            ignored |= 1ull << i;
        else if (task->sighand->action[i].handler != SIG_DFL_)
            caught |= 1ull << i;
    }
    proc_printf(buf, "%lu ", (unsigned long) ignored);
    proc_printf(buf, "%lu ", (unsigned long) caught);

    proc_printf(buf, "%lu ", 0l); // wchan (wtf)
    proc_printf(buf, "%lu ", 0l); // nswap
    proc_printf(buf, "%lu ", 0l); // cnswap
    proc_printf(buf, "%d ", task->exit_signal);
    proc_printf(buf, "%d", 0); // processor
    // rt_priority .. exit_code: all 52 fields, as parsers that index from
    // the end or check the count expect
    for (int i = 40; i <= 52; i++)
        proc_printf(buf, " %d", 0);
    proc_printf(buf, "\n");

    unlock(&task->sighand->lock);
    unlock(&task->group->lock);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static int proc_pid_statm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    struct mem_pages n = proc_count_pages(task);
    unlock(&task->general_lock);
    proc_put_task(task);

    // size, resident, shared, text, lib (always 0), data + stack, dirty (always 0)
    proc_printf(buf, "%lu %lu %lu 0 0 %lu 0\n", n.total, n.resident, n.shared, n.resident);
    return 0;
}

// What ps, top and psutil read of a process (its user, parent and memory)
static int proc_pid_status_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    const bool is_root = task_is_root(task);
    lock(&task->general_lock);
    struct mem_pages n = proc_count_pages(task);
    lock(&task->group->lock);
    lock(&task->sighand->lock);

    proc_printf(buf, "Name:\t%.16s\nUmask:\t%04o\n", task->comm, task->fs ? task->fs->umask : 0);
    proc_printf(buf, "State:\t%s\n", task->zombie ? "Z (zombie)" :
            task->group->stopped ? "T (stopped)" :
            task->blocking ? "S (sleeping)" : "R (running)");
    proc_printf(buf, "Tgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t%d\n",
            proc_nr(task->tgid), proc_nr(task->pid), task->parent ? proc_nr(task->parent->tgid) : 0,
            task->ptrace.traced && task->parent ? proc_nr(task->parent->pid) : 0);
    proc_printf(buf, "Uid:\t%u\t%u\t%u\t%u\n", uid_nr(task->uid), uid_nr(task->euid), uid_nr(task->suid), uid_nr(task->euid));
    proc_printf(buf, "Gid:\t%u\t%u\t%u\t%u\n", gid_nr(task->gid), gid_nr(task->egid), gid_nr(task->sgid), gid_nr(task->egid));
    struct fdtable *files = task->files;
    proc_printf(buf, "FDSize:\t%u\nGroups:\t", files ? files->size : 0);
    for (unsigned i = 0; i < task->ngroups; i++)
        proc_printf(buf, "%u ", gid_nr(task->groups[i]));
    proc_printf(buf, "\n");
    if (task->mem != NULL) {
        unsigned long kb = PAGE_SIZE / 1024;
        proc_printf(buf, "VmPeak:\t%8lu kB\nVmSize:\t%8lu kB\nVmLck:\t       0 kB\nVmPin:\t       0 kB\n",
                n.total * kb, n.total * kb);
        unsigned long hwm = __atomic_load_n(&task->mem->resident_peak, __ATOMIC_RELAXED);
        if (hwm < n.resident)
            hwm = n.resident;
        proc_printf(buf, "VmHWM:\t%8lu kB\nVmRSS:\t%8lu kB\nRssAnon:\t%8lu kB\nRssFile:\t       0 kB\nRssShmem:\t%8lu kB\n",
                hwm * kb, n.resident * kb, (n.resident - n.shared) * kb, n.shared * kb);
        proc_printf(buf, "VmData:\t%8lu kB\nVmStk:\t     132 kB\nVmExe:\t       0 kB\nVmLib:\t       0 kB\nVmPTE:\t       0 kB\nVmSwap:\t       0 kB\n",
                n.resident * kb);
    }
    static const char *const ns_lines[] = {"NStgid", "NSpid", "NSpgid", "NSsid"};
    const dword_t ns_ids[] = {task->tgid, task->pid, task->group->pgid, task->group->sid};
    for (int i = 0; i < 4; i++) {   // in this /proc's namespace, and in each further in
        proc_printf(buf, "%s:", ns_lines[i]);
        struct pid *pid = pid_get(ns_ids[i]);
        unsigned from = proc_ns != NULL ? proc_ns->level : 0, last = task->pid_ns != NULL ? task->pid_ns->level : 0;
        for (unsigned level = from; level <= last; level++)
            proc_printf(buf, "\t%d", level == 0 ? ns_ids[i] : pid != NULL ? pid->numbers[level] : 0);
        proc_printf(buf, "\n");
    }
    proc_printf(buf, "Threads:\t%lu\n", list_size(&task->group->threads));
    // pending signals / RLIMIT_SIGPENDING: procfs (Rust, procs) takes the
    // line as required and showed no Uid, Gid or State without it
    proc_printf(buf, "SigQ:\t0/%lu\n", (unsigned long) task->group->limits[RLIMIT_SIGPENDING_].cur);
    unsigned long long ignored = 0, caught = 0;
    for (int i = 0; i < NUM_SIGS; i++) {
        if (task->sighand->action[i].handler == SIG_IGN_)
            ignored |= 1ull << i;
        else if (task->sighand->action[i].handler != SIG_DFL_)
            caught |= 1ull << i;
    }
    proc_printf(buf, "SigPnd:\t%016llx\nShdPnd:\t%016llx\nSigBlk:\t%016llx\nSigIgn:\t%016llx\nSigCgt:\t%016llx\n",
            (unsigned long long) task->pending, 0ull, (unsigned long long) task->blocked, ignored, caught);
    unsigned long long permitted = is_root || task->uid == 0 || task->kept_setid ? ROOT_CAPS : 0;
    proc_printf(buf, "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\nCapAmb:\t%016llx\n",
            0ull, permitted, is_root ? permitted : 0ull, (unsigned long long) (ROOT_CAPS & ~task->dropped_caps), 0ull);
    proc_printf(buf, "NoNewPrivs:\t%d\nSeccomp:\t0\n", task->no_new_privs);
    qword_t cpus = task_affinity(task);
    if (cpus >> 32 != 0)
        proc_printf(buf, "Cpus_allowed:\t%08x,%08x\n", (dword_t) (cpus >> 32), (dword_t) cpus);
    else
        proc_printf(buf, "Cpus_allowed:\t%x\n", (dword_t) cpus);
    proc_printf(buf, "Cpus_allowed_list:");
    const char *before = "\t";
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(cpus >> cpu & 1))
            continue;
        int last = cpu;
        while (last < 63 && cpus >> (last + 1) & 1)
            last++;
        proc_printf(buf, last > cpu ? "%s%d-%d" : "%s%d", before, cpu, last);
        before = ",";
        cpu = last;
    }
    proc_printf(buf, "\n");
    proc_printf(buf, "voluntary_ctxt_switches:\t0\nnonvoluntary_ctxt_switches:\t0\n");

    unlock(&task->sighand->lock);
    unlock(&task->group->lock);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static int proc_pid_comm_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    proc_printf(buf, "%.16s\n", task->comm);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static int proc_pid_limits_show(struct proc_entry *entry, struct proc_data *buf) {
    static const struct { const char *name, *unit; } limits[RLIMIT_NLIMITS_] = {
        [RLIMIT_CPU_] = {"Max cpu time", "seconds"},
        [RLIMIT_FSIZE_] = {"Max file size", "bytes"},
        [RLIMIT_DATA_] = {"Max data size", "bytes"},
        [RLIMIT_STACK_] = {"Max stack size", "bytes"},
        [RLIMIT_CORE_] = {"Max core file size", "bytes"},
        [RLIMIT_RSS_] = {"Max resident set", "bytes"},
        [RLIMIT_NPROC_] = {"Max processes", "processes"},
        [RLIMIT_NOFILE_] = {"Max open files", "files"},
        [RLIMIT_MEMLOCK_] = {"Max locked memory", "bytes"},
        [RLIMIT_AS_] = {"Max address space", "bytes"},
        [RLIMIT_LOCKS_] = {"Max file locks", "locks"},
        [RLIMIT_SIGPENDING_] = {"Max pending signals", "signals"},
        [RLIMIT_MSGQUEUE_] = {"Max msgqueue size", "bytes"},
        [RLIMIT_NICE_] = {"Max nice priority", ""},
        [RLIMIT_RTPRIO_] = {"Max realtime priority", ""},
        [RLIMIT_RTTIME_] = {"Max realtime timeout", "us"},
    };
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    proc_printf(buf, "%-25s %-20s %-20s %-10s\n", "Limit", "Soft Limit", "Hard Limit", "Units");
    lock(&task->group->lock);
    for (int i = 0; i < RLIMIT_NLIMITS_; i++) {
        rlim_t_ values[2] = {task->group->limits[i].cur, task->group->limits[i].max};
        char text[2][24];
        for (int j = 0; j < 2; j++) {
            if (values[j] == RLIM_INFINITY_)
                strcpy(text[j], "unlimited");
            else
                snprintf(text[j], sizeof(text[j]), "%llu", (unsigned long long) values[j]);
        }
        proc_printf(buf, "%-25s %-20s %-20s %-10s\n", limits[i].name, text[0], text[1], limits[i].unit);
    }
    unlock(&task->group->lock);
    proc_put_task(task);
    return 0;
}

// [start, end) of a task's memory. A task in the middle of exec has only one
// of the two yet: nothing to show, as on Linux. Its size used to be taken all
// the same, and reading /proc/pid/cmdline gave ENOMEM, on which ps gives up.
static int proc_show_user_range(struct proc_entry *entry, struct proc_data *buf, size_t start_field, size_t end_field) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = 0;
    lock(&task->general_lock);
    if (task->mm == NULL)
        goto out_free_task;

    addr_t start = __atomic_load_n((addr_t *) ((char *) task->mm + start_field), __ATOMIC_RELAXED);
    addr_t end = __atomic_load_n((addr_t *) ((char *) task->mm + end_field), __ATOMIC_RELAXED);
    if (start == 0 || end <= start)
        goto out_free_task;
    size_t size = end - start;
    char *data = malloc(size);
    if (data == NULL) {
        err = _ENOMEM;
        goto out_free_task;
    }
    if (user_read_task(task, start, data, size) == 0)
        proc_buf_append(buf, data, size);
    free(data);

out_free_task:
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}

static int proc_pid_auxv_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_show_user_range(entry, buf, offsetof(struct mm, auxv_start), offsetof(struct mm, auxv_end));
}

static int proc_pid_cmdline_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_show_user_range(entry, buf, offsetof(struct mm, argv_start), offsetof(struct mm, argv_end));
}

static int proc_pid_environ_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_show_user_range(entry, buf, offsetof(struct mm, env_start), offsetof(struct mm, env_end));
}

// kB of one mapping (smaps) or of all of them (smaps_rollup), by kind.
struct smaps {
    unsigned long shared_clean, shared_dirty, private_clean, private_dirty, anon;
};

static void smaps_print(struct proc_data *buf, const struct smaps *m) {
    unsigned long pss_dirty = m->private_dirty + m->shared_dirty / 2;
    unsigned long rss = m->shared_clean + m->shared_dirty + m->private_clean + m->private_dirty;
    const struct { const char *name; unsigned long kb; } fields[] = {
        {"Rss:", rss},
        {"Pss:", pss_dirty + m->private_clean + m->shared_clean / 2},
        {"Pss_Dirty:", pss_dirty},
        {"Shared_Clean:", m->shared_clean}, {"Shared_Dirty:", m->shared_dirty},
        {"Private_Clean:", m->private_clean}, {"Private_Dirty:", m->private_dirty},
        {"Referenced:", rss}, {"Anonymous:", m->anon},
        {"KSM:", 0}, {"LazyFree:", 0}, {"AnonHugePages:", 0}, {"ShmemPmdMapped:", 0}, {"FilePmdMapped:", 0},
        {"Shared_Hugetlb:", 0}, {"Private_Hugetlb:", 0}, {"Swap:", 0}, {"SwapPss:", 0}, {"Locked:", 0},
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
        proc_printf(buf, "%-15s %8lu kB\n", fields[i].name, fields[i].kb);
}

// Same counting as VmRSS above: what is mapped is resident. Anonymous memory
// is dirty, a file's clean. ish copies most memory at fork, so it cannot tell
// which pages a child still has in common with its parent; Linux copies on
// write and counts them all as shared at first. A forked process shows its
// memory that way until it execs. (Redis forks, looks at Shared_Dirty of a
// page it wrote, takes 0 for a kernel that loses writes, and does not start.)
static struct smaps smaps_of(struct mm *mm, struct pt_entry *pt, unsigned long kb) {
    struct smaps m = {0};
    bool anon = pt->flags & P_ANONYMOUS;
    if (pt->flags & P_SHARED || mm->forked)
        *(anon ? &m.shared_dirty : &m.shared_clean) = kb;
    else
        *(anon ? &m.private_dirty : &m.private_clean) = kb;
    if (anon)
        m.anon = kb;
    return m;
}

enum maps_kind { MAPS, SMAPS, SMAPS_ROLLUP };
static void proc_maps_print(struct task *task, struct proc_data *buf, enum maps_kind kind);

void proc_maps_dump(struct task *task, struct proc_data *buf) {
    proc_maps_print(task, buf, MAPS);
}

static void proc_maps_print(struct task *task, struct proc_data *buf, enum maps_kind kind) {
    struct mem *mem = task->mem;
    if (mem == NULL)
        return;

    struct smaps sum = {0};
    read_wrlock(&mem->lock);
    page_t page = 0;
    while (page < MEM_PAGES) {
        // find a region
        while (page < MEM_PAGES && mem_pt(mem, page) == NULL) {
            mem_next_page(mem, &page);
        }
        if (page >= MEM_PAGES)
            break;
        page_t start = page;
        struct pt_entry *start_pt = mem_pt(mem, start);
        struct data *data = pt_data(start_pt);   // once: a thread of the task may be unmapping it (pt_unmap_fast)
        if (data == NULL) {
            page++;
            continue;
        }

        // find the end of said region
        while (page < MEM_PAGES) {
            struct pt_entry *pt = mem_pt(mem, page);
            if (pt == NULL)
                break;
            if ((pt->flags & P_RWX) != (start_pt->flags & P_RWX))
                break;
            // region continues if data is the same or both are anonymous
            if (!(pt->data == data || (pt->flags & P_ANONYMOUS && start_pt->flags & P_ANONYMOUS)))
                break;
            // [T-ish-maps-holes] the next page, not the next mapped one:
            // mem_next_page() skips the holes in between, and the region ran
            // on across them (T3 Code's maps showed one 190TB rwx line).
            page++;
        }
        page_t end = page;

        unsigned long kb = (unsigned long) (end - start) * (PAGE_SIZE / 1024);
        struct smaps region = smaps_of(task->mm, start_pt, kb);
        if (kind == SMAPS_ROLLUP) {
            sum.shared_clean += region.shared_clean;
            sum.shared_dirty += region.shared_dirty;
            sum.private_clean += region.private_clean;
            sum.private_dirty += region.private_dirty;
            sum.anon += region.anon;
            continue;
        }

        // output info
        char path[MAX_PATH] = "";
        if (start_pt->flags & P_GROWSDOWN) {
            strcpy(path, "[stack]");
        } else if (data->name != NULL) {
            strcpy(path, data->name);
        } else if (data->fd != NULL) {
            if (generic_getpath(data->fd, path) >= 0 && path[0] == '/')
                path_from_root(path);
        }
#ifdef GUEST_64BIT
        proc_printf(buf, "%012llx-%012llx %c%c%c%c %08lx 00:00 %-10d %s\n",
                (unsigned long long)(start << PAGE_BITS),
                (unsigned long long)(end << PAGE_BITS),
#else
        proc_printf(buf, "%08x-%08x %c%c%c%c %08lx 00:00 %-10d %s\n",
                start << PAGE_BITS, end << PAGE_BITS,
#endif
                start_pt->flags & P_READ ? 'r' : '-',
                start_pt->flags & P_WRITE ? 'w' : '-',
                start_pt->flags & P_EXEC ? 'x' : '-',
                start_pt->flags & P_SHARED ? '-' : 'p',
                (unsigned long) data->file_offset, // offset
                0, // inode
                path);
        if (kind == SMAPS) {
            proc_printf(buf, "Size:           %8lu kB\nKernelPageSize: %8d kB\nMMUPageSize:    %8d kB\n",
                    kb, (int) (PAGE_SIZE / 1024), (int) (PAGE_SIZE / 1024));
            smaps_print(buf, &region);
            proc_printf(buf, "THPeligible:           0\nVmFlags:%s%s%s%s mr mw me\n",
                    start_pt->flags & P_READ ? " rd" : "", start_pt->flags & P_WRITE ? " wr" : "",
                    start_pt->flags & P_EXEC ? " ex" : "", start_pt->flags & P_SHARED ? " sh" : "");
        }
    }
    read_wrunlock(&mem->lock);
    if (kind == SMAPS_ROLLUP) {
        proc_printf(buf, "%012llx-%012llx ---p 00000000 00:00 0                          [rollup]\n",
                0ull, (unsigned long long) MEM_PAGES << PAGE_BITS);
        smaps_print(buf, &sum);
    }
}

static int proc_pid_maps_kind_show(struct proc_entry *entry, struct proc_data *buf, enum maps_kind kind) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-ish-exit-mm-general-lock]
    proc_maps_print(task, buf, kind);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}

static int proc_pid_maps_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_maps_kind_show(entry, buf, MAPS);
}
static int proc_pid_smaps_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_maps_kind_show(entry, buf, SMAPS);
}
static int proc_pid_smaps_rollup_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_pid_maps_kind_show(entry, buf, SMAPS_ROLLUP);
}

static ssize_t proc_pid_mem_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-ish-exit-mm-general-lock]
    int result = user_read_task(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}

static ssize_t proc_pid_mem_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);   // [T-ish-exit-mm-general-lock]
    int result = user_write_task_ptrace(task, (addr_t)offset, buf->data, buf->size);
    unlock(&task->general_lock);
    proc_put_task(task);
    return result ? -1 : buf->size;
}


static struct proc_dir_entry proc_pid_fd;
static struct proc_dir_entry proc_pid_fdinfo_file;

// The open descriptors of a task, as entries of the given kind: the links in
// fd/ or the files in fdinfo/.
static bool proc_pid_fds_readdir(struct proc_dir_entry *meta, struct proc_entry *entry,
        unsigned long *index, struct proc_entry *next_entry) {
    struct task *task = proc_get_task(entry);
    // Task exited while its /proc/<pid>/fd dir was being iterated (e.g.
    // `find /proc` racing short-lived children). This function returns bool —
    // the old `return _ESRCH` here (-3) read as TRUE, so proc_readdir consumed
    // a next_entry that was never filled in (meta == NULL) and crashed in
    // proc_entry_getname (EXC_BAD_ACCESS at 0x10). No task = no more entries.
    if (task == NULL)
        return false;
    // Retain the fdtable, then drop pids_lock BEFORE taking files->lock, to
    // avoid the pids_lock -> files->lock ordering (proc_get_task holds
    // pids_lock). Other paths take files->lock and then pids_lock (e.g. via
    // proc_entry_stat); holding both here in the opposite order deadlocked
    // claude-cli startup when 20+ bun workers scan /proc/self/fd at once.
    struct fdtable *files = proc_task_files(task);
    proc_put_task(task); // releases pids_lock
    if (files == NULL) // exiting: do_exit detached it
        return false;
    lock(&files->lock);
    while (*index < files->size && files->files[*index] == NULL)
        (*index)++;
    fd_t f = (*index)++;
    bool any_left = (unsigned) f < files->size;
    unlock(&files->lock);
    fdtable_release(files);
    *next_entry = (struct proc_entry) {meta, .pid = entry->pid, .fd = f};
    return any_left;
}

static bool proc_pid_fd_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    return proc_pid_fds_readdir(&proc_pid_fd, entry, index, next_entry);
}

static bool proc_pid_fdinfo_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    return proc_pid_fds_readdir(&proc_pid_fdinfo_file, entry, index, next_entry);
}

static void proc_pid_fd_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", entry->fd);
}

static int proc_pid_fd_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    // Retain the fd under files->lock, then drop BOTH files->lock and
    // pids_lock (held by proc_get_task) before calling generic_getpath.
    // getpath can take other subsystem locks (mounts, real fs), and holding
    // pids_lock across it created a lock-ordering hazard against paths that
    // take those locks first and then pids_lock — an intermittent deadlock
    // during claude-cli startup when 20+ bun worker threads all scan
    // /proc/self/fd concurrently. Also: fd may be NULL if another thread
    // closed the descriptor (return ENOENT, not a host crash).
    struct fdtable *files = proc_task_files(task);
    proc_put_task(task); // releases pids_lock
    struct fd *fd = NULL;
    if (files != NULL) {
        lock(&files->lock);
        fd = fdtable_get(files, entry->fd);
        if (fd != NULL)
            fd = fd_retain(fd);
        unlock(&files->lock);
        fdtable_release(files);
    }
    if (fd == NULL)
        return _ENOENT;
    int err = generic_getpath(fd, buf);
    fd_close(fd);
    return err;
}

// The open file a path names when its last component is a /proc/<pid>/fd/N
// (or /proc/<pid>/task/<tid>/fd/N) link, reached directly or through links
// such as /dev/stdin, whose target has no path of its own: a pipe, socket,
// eventfd and the like, listed as unknown:[...]. Linux follows these magic
// links to the file itself; iSH followed their text, so stat and open of
// /proc/self/fd/0 on a pipe were ENOENT (Chromium's sandbox ProcUtil CHECKs
// fstatat of every /proc/self/fd entry, and bash's <(...) opens /dev/fd/N).
// NULL when the path is anything else, or when the target has a real path,
// which the normal walk already follows. A retained fd otherwise.
struct fd *proc_magic_fd(struct fd *at, const char *path_raw) {
    char path[MAX_PATH];
    if (path_normalize(at, path_raw, path, N_SYMLINK_NOFOLLOW) < 0)
        return NULL;
    for (int hops = 0; hops < 8; hops++) {
        char trimmed[MAX_PATH];
        strcpy(trimmed, path);
        struct mount *mount = find_mount_and_trim_path(trimmed);
        if (mount->fs == &procfs) {
            struct pid_ns *ns_seen = mount->data;
            mount_release(mount);
            int pid, tid, fd_no, len = 0;
            char kind[20] = "";
            if ((sscanf(trimmed, "/%d/ns/%19[a-z_]%n", &pid, kind, &len) == 2 && trimmed[len] == '\0') ||
                    (sscanf(trimmed, "/%d/task/%d/ns/%19[a-z_]%n", &tid, &pid, kind, &len) == 3 && trimmed[len] == '\0')) {
                int type = ns_type_by_name(kind);
                struct task *task = type < 0 ? NULL : proc_get_task(&(struct proc_entry) {.pid = pid_from_in(ns_seen, pid)});
                if (task == NULL)
                    return NULL;
                struct ns *ns = may_look_into(task) ? ns_of(task, type) : NULL;
                proc_put_task(task);
                struct fd *fd = ns != NULL ? ns_open(ns) : NULL;
                return IS_ERR(fd) ? NULL : fd;
            }
            if (!(sscanf(trimmed, "/%d/fd/%d%n", &pid, &fd_no, &len) == 2 && trimmed[len] == '\0') &&
                    !(sscanf(trimmed, "/%d/task/%d/fd/%d%n", &pid, &tid, &fd_no, &len) == 3 && trimmed[len] == '\0'))
                return NULL;
            struct proc_entry entry = {.pid = pid_from_in(ns_seen, pid), .fd = fd_no};
            struct task *task = proc_get_task(&entry);
            if (task == NULL)
                return NULL;
            struct fdtable *files = may_look_into(task) ? proc_task_files(task) : NULL;
            proc_put_task(task);
            struct fd *fd = NULL;
            if (files != NULL) {
                lock(&files->lock);
                fd = fdtable_get(files, fd_no);
                if (fd != NULL)
                    fd = fd_retain(fd);
                unlock(&files->lock);
                fdtable_release(files);
            }
            if (fd == NULL)
                return NULL;
            char target[MAX_PATH];
            if (generic_getpath(fd, target) >= 0 && target[0] == '/') {
                fd_close(fd);
                return NULL;
            }
            return fd;
        }
        // another link on the way (/dev/stdin -> /proc/self/fd/0)
        char target[MAX_PATH];
        int n = mount->fs->readlink ? mount->fs->readlink(mount, trimmed, target, sizeof(target) - 1) : _EINVAL;
        mount_release(mount);
        if (n < 0)
            return NULL;
        target[n] = '\0';
        char next[MAX_PATH];
        if (target[0] == '/') {
            strcpy(next, target);
        } else {
            char *slash = strrchr(path, '/');
            size_t dir_len = slash ? (size_t) (slash - path) : 0;
            if (dir_len + 1 + strlen(target) + 1 > sizeof(next))
                return NULL;
            memcpy(next, path, dir_len);
            next[dir_len] = '/';
            strcpy(next + dir_len + 1, target);
        }
        if (path_normalize(AT_PWD, next, path, N_SYMLINK_NOFOLLOW) < 0)
            return NULL;
    }
    return NULL;
}

// /proc/<pid>/fdinfo/<n>: the position, the open flags (O_CLOEXEC included
// when the descriptor has it), the mount ID that /proc/<pid>/mountinfo lists
// and the inode, as Linux writes them.
static int proc_pid_fdinfo_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    // Same lock order as the fd/ readdir: drop pids_lock before files->lock.
    struct fdtable *files = proc_task_files(task);
    proc_put_task(task);
    if (files == NULL)
        return _ESRCH;
    lock(&files->lock);
    struct fd *fd = fdtable_get(files, entry->fd);
    bool cloexec = false;
    if (fd != NULL) {
        fd = fd_retain(fd);
        cloexec = bit_test(entry->fd, files->cloexec);
    }
    unlock(&files->lock);
    fdtable_release(files);
    if (fd == NULL)
        return _ENOENT;

    long long pos = fd->offset;
    if (fd->ops->lseek != NULL && (fd->type == S_IFREG || fd->type == S_IFDIR)) {
        off_t_ off = fd->ops->lseek(fd, 0, LSEEK_CUR);
        if (off >= 0)
            pos = off;
    }
    unsigned flags = fd_getflags(fd) | (cloexec ? O_CLOEXEC_ : 0);
    struct statbuf stat = {};
    fd->mount->fs->fstat(fd, &stat);
    proc_printf(buf, "pos:\t%lld\nflags:\t0%o\nmnt_id:\t%d\nino:\t%llu\n",
            pos, flags, fd->place != NULL ? fd->place->id : 0, (unsigned long long) stat.inode);
    if (fd->ops->kind != NULL && strcmp(fd->ops->kind, "pidfd") == 0)
        proc_printf(buf, "Pid:\t%d\n", proc_nr(fd->pidfd.pid));
    fd_close(fd);
    return 0;
}

static int proc_pid_exe_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    int err;
    if (task->mm == NULL || task->mm->exefile == NULL)
        err = _ENOENT;
    else
        err = generic_getpath(task->mm->exefile, buf);
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}

static void proc_pid_task_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "%d", proc_nr(entry->pid));
}

static int proc_pid_task_readlink(struct proc_entry *entry, char *buf) {
    sprintf(buf, "/proc/%d", entry->pid);
    return 0;
}

static struct proc_dir_entry proc_pid_task;

// The threads by number, the smallest that is not below *index next.
static bool proc_pid_task_readdir(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return false;
    pid_t_ next = 0;
    struct task *t;
    list_for_each_entry(&task->group->threads, t, group_links) {
        if (t->pid >= (pid_t_) *index && (next == 0 || t->pid < next))
            next = t->pid;
    }
    proc_put_task(task);
    if (next == 0)
        return false;
    *next_entry = (struct proc_entry) {&proc_pid_task, .pid = next};
    *index = next + 1;
    return true;
}

// 2 + the number of threads, as Linux (sandbox::ThreadHelpers::
// IsSingleThreaded counts them this way)
static unsigned proc_pid_task_nlink(struct task *task) {
    unsigned n = 0;
    if (task != NULL && task->group != NULL) {
        struct task *t;
        list_for_each_entry(&task->group->threads, t, group_links)
            n++;
    }
    return 2 + (n ? n : 1);
}

static int proc_pid_cwd_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = _ENOENT;   // a zombie has none
    lock(&task->general_lock);
    if (task->fs != NULL) {
        lock(&task->fs->lock);
        err = generic_getpath(task->fs->pwd, buf);
        unlock(&task->fs->lock);
    }
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}


// Its control group, as the reader's namespace sees it.
static int proc_pid_cgroup_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    struct cgroup *group = cgroup_of(task);
    proc_put_task(task);
    char path[MAX_PATH];
    int err = cgroup_path(group, cgroup_current_root(), path, sizeof(path));
    if (err == 0)
        proc_printf(buf, "0::%s%s\n", path, group->dead ? " (deleted)" : "");
    cgroup_release(group);
    return err;
}

static int proc_pid_oom_score_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int adj = task->group->oom_score_adj;
    proc_put_task(task);
    // as Linux has it for a small process
    proc_printf(buf, "%d\n", adj == -1000 ? 0 : 666 + adj * 2 / 3);
    return 0;
}
// daemons, browsers and session managers set it, for themselves and children
static ssize_t proc_pid_oom_score_adj_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    char text[16];
    int size = snprintf(text, sizeof(text), "%d\n", task->group->oom_score_adj);
    proc_put_task(task);
    if (offset < 0 || offset >= size)
        return 0;
    size_t n = size - offset < (off_t) buf->size ? (size_t) (size - offset) : buf->size;
    memcpy(buf->data, text + offset, n);
    return n;
}
static ssize_t proc_pid_oom_score_adj_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t UNUSED(offset)) {
    char text[16], *end;
    if (buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    text[buf->size] = '\0';
    long adj = strtol(text, &end, 10);
    if (end == text || (*end != '\0' && *end != '\n') || adj < -1000 || adj > 1000)
        return _EINVAL;
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    task->group->oom_score_adj = adj;
    proc_put_task(task);
    return buf->size;
}

static int proc_pid_root_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int err = _ENOENT;
    lock(&task->general_lock);
    if (task->fs != NULL) {
        lock(&task->fs->lock);
        err = generic_getpath(task->fs->root, buf);
        unlock(&task->fs->lock);
    }
    unlock(&task->general_lock);
    proc_put_task(task);
    return err;
}

// /proc/<pid>/net: the process's network namespace's view, the one view
// here (fs/proc/net.c); Go's procfs and node_exporter read it there
extern struct proc_children proc_pid_net_children;


// /proc/<pid>/io: calls to and bytes through the read and write syscalls
// (struct task), the thread group's for a process and the thread's own under
// task/. read_bytes and write_bytes, what reached storage, are not accounted.
static int proc_pid_io_show(struct proc_entry *entry, struct proc_data *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    uint64_t rchar = 0, wchar = 0, syscr = 0, syscw = 0;
    if (task->pid == task->tgid) {
        struct task *t;
        list_for_each_entry(&task->group->threads, t, group_links) {
            rchar += t->io_rchar;
            wchar += t->io_wchar;
            syscr += t->io_syscr;
            syscw += t->io_syscw;
        }
    } else {
        rchar = task->io_rchar;
        wchar = task->io_wchar;
        syscr = task->io_syscr;
        syscw = task->io_syscw;
    }
    proc_put_task(task);
    proc_printf(buf, "rchar: %llu\nwchar: %llu\nsyscr: %llu\nsyscw: %llu\n"
            "read_bytes: 0\nwrite_bytes: 0\ncancelled_write_bytes: 0\n",
            (unsigned long long) rchar, (unsigned long long) wchar,
            (unsigned long long) syscr, (unsigned long long) syscw);
    return 0;
}

// /proc/<pid>/ns: programs compare them between processes (nsenter, podman,
// systemd-detect-virt) and tell a container by a difference. Opened they are a
// file for setns() (proc_magic_fd).
static int proc_pid_ns_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    struct ns *ns = ns_of(task, ns_type_by_name(entry->meta->name));
    proc_put_task(task);
    if (ns == NULL)
        return _ESRCH;
    sprintf(buf, "%s:[%u]", ns->type->name, ns->number);
    ns_release(ns);
    return 0;
}
// Of these there is only the one that Linux begins with.
#define PROC_NS_LINK(file, text) \
    static int proc_pid_ns_##file##_readlink(struct proc_entry *UNUSED(entry), char *buf) { \
        strcpy(buf, text); \
        return 0; \
    }
static int proc_pid_ns_pid_for_children_readlink(struct proc_entry *entry, char *buf) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    lock(&task->general_lock);
    struct ns *ns = task->nsproxy != NULL ? task->nsproxy->ns[NS_PID] : pid_ns_type.first;
    sprintf(buf, "pid:[%u]", ns->number);
    unlock(&task->general_lock);
    proc_put_task(task);
    return 0;
}
PROC_NS_LINK(time, "time:[4026531834]")
PROC_NS_LINK(time_for_children, "time:[4026531834]")
static struct proc_children proc_pid_ns_children = PROC_CHILDREN({
    {"cgroup", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"ipc", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"mnt", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"net", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"pid", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"pid_for_children", S_IFLNK, .readlink = proc_pid_ns_pid_for_children_readlink, .inside = true},
    {"time", S_IFLNK, .readlink = proc_pid_ns_time_readlink, .inside = true},
    {"time_for_children", S_IFLNK, .readlink = proc_pid_ns_time_for_children_readlink, .inside = true},
    {"user", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
    {"uts", S_IFLNK, .readlink = proc_pid_ns_readlink, .inside = true},
});

// Fixed answers: no cpusets, no
// wait channel to name, the default personality and core dump filter, no
// scheduler statistics.
#define PROC_PID_TEXT(file, text) \
    static int proc_pid_##file##_show(struct proc_entry *UNUSED(entry), struct proc_data *buf) { \
        proc_printf(buf, "%s\n", text); \
        return 0; \
    }
PROC_PID_TEXT(coredump_filter, "00000033")
PROC_PID_TEXT(cpuset, "/")
PROC_PID_TEXT(personality, "00000000")
PROC_PID_TEXT(schedstat, "0 0 0")
PROC_PID_TEXT(wchan, "0")

// oom_adj: oom_score_adj on the old scale, -17..15 for -1000..1000
static ssize_t proc_pid_oom_adj_pread(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    int adj = task->group->oom_score_adj;
    proc_put_task(task);
    char text[16];
    int size = snprintf(text, sizeof(text), "%d\n", adj == -1000 ? -17 : adj * 17 / 1000);
    if (offset < 0 || offset >= size)
        return 0;
    size_t n = size - offset < (off_t) buf->size ? (size_t) (size - offset) : buf->size;
    memcpy(buf->data, text + offset, n);
    return n;
}
static ssize_t proc_pid_oom_adj_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t UNUSED(offset)) {
    char text[16], *end;
    if (buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    text[buf->size] = '\0';
    long adj = strtol(text, &end, 10);
    if (end == text || (*end != '\0' && *end != '\n') || adj < -17 || adj > 15)
        return _EINVAL;
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return _ESRCH;
    task->group->oom_score_adj = adj == -17 ? -1000 : (int) (adj * 1000 / 17);
    proc_put_task(task);
    return buf->size;
}

// The maps of the task's user namespace (kernel/user_ns.c), and whether
// setgroups() is there in it.
static struct ns *proc_user_ns(struct proc_entry *entry) {
    struct task *task = proc_get_task(entry);
    if (task == NULL)
        return NULL;
    struct ns *ns = ns_of(task, NS_USER);
    proc_put_task(task);
    return ns;
}
static int proc_show_id_map(struct proc_entry *entry, struct proc_data *buf, bool groups) {
    struct ns *ns = proc_user_ns(entry);
    if (ns == NULL)
        return _ESRCH;
    user_ns_show_map(ns, groups, buf);
    ns_release(ns);
    return 0;
}
static int proc_pid_uid_map_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_show_id_map(entry, buf, false);
}
static int proc_pid_gid_map_show(struct proc_entry *entry, struct proc_data *buf) {
    return proc_show_id_map(entry, buf, true);
}
static ssize_t proc_write_id_map(struct proc_entry *entry, struct proc_data *buf, off_t offset, bool groups) {
    char text[4096];
    if (offset != 0 || buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    text[buf->size] = '\0';
    struct ns *ns = proc_user_ns(entry);
    if (ns == NULL)
        return _ESRCH;
    int err = user_ns_write_map(ns, groups, text);
    ns_release(ns);
    return err < 0 ? err : (ssize_t) buf->size;
}
static ssize_t proc_pid_uid_map_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    return proc_write_id_map(entry, buf, offset, false);
}
static ssize_t proc_pid_gid_map_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    return proc_write_id_map(entry, buf, offset, true);
}
static int proc_pid_setgroups_show(struct proc_entry *entry, struct proc_data *buf) {
    struct ns *ns = proc_user_ns(entry);
    if (ns == NULL)
        return _ESRCH;
    proc_printf(buf, "%s\n", user_ns_has_setgroups(ns) ? "allow" : "deny");
    ns_release(ns);
    return 0;
}
static ssize_t proc_pid_setgroups_pwrite(struct proc_entry *entry, struct proc_data *buf, off_t offset) {
    char text[8] = "";
    if (offset != 0 || buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    size_t len = strcspn(text, "\n \t");
    bool on = len == 5 && memcmp(text, "allow", 5) == 0;
    if ((!on && !(len == 4 && memcmp(text, "deny", 4) == 0)) || text[len + strspn(text + len, "\n \t")] != '\0')
        return _EINVAL;
    struct ns *ns = proc_user_ns(entry);
    if (ns == NULL)
        return _ESRCH;
    int err = user_ns_set_setgroups(ns, on);
    ns_release(ns);
    return err < 0 ? err : (ssize_t) buf->size;
}

struct proc_children proc_pid_children = PROC_CHILDREN({
    {"auxv", .show = proc_pid_auxv_show, .inside = true},
    {"cgroup", .show = proc_pid_cgroup_show},
    {"cmdline", .show = proc_pid_cmdline_show},
    {"comm", .show = proc_pid_comm_show},
    {"cwd", S_IFLNK, .readlink = proc_pid_cwd_readlink, .inside = true},
    {"environ", S_IFREG | 0400, .show = proc_pid_environ_show, .inside = true},
    {"exe", S_IFLNK, .readlink = proc_pid_exe_readlink, .inside = true},
    {"fd", S_IFDIR, .readdir = proc_pid_fd_readdir, .inside = true},
    {"fdinfo", S_IFDIR, .readdir = proc_pid_fdinfo_readdir, .inside = true},
    {"limits", .show = proc_pid_limits_show},
    {"maps", .show = proc_pid_maps_show, .inside = true},
    {"mem", .pread = proc_pid_mem_pread, .pwrite = proc_pid_mem_pwrite, .inside = true},
    {"mountinfo", .show = proc_show_mountinfo},
    {"mounts", .show = proc_show_mounts},
    {"oom_score", .show = proc_pid_oom_score_show},
    {"oom_score_adj", S_IFREG | 0644, .pread = proc_pid_oom_score_adj_pread, .pwrite = proc_pid_oom_score_adj_pwrite},
    {"root", S_IFLNK, .readlink = proc_pid_root_readlink, .inside = true},
    {"smaps", .show = proc_pid_smaps_show, .inside = true},
    {"smaps_rollup", .show = proc_pid_smaps_rollup_show, .inside = true},
    {"stat", .show = proc_pid_stat_show},
    {"statm", .show = proc_pid_statm_show},
    {"net", S_IFDIR, .children = &proc_pid_net_children},
    {"coredump_filter", .show = proc_pid_coredump_filter_show},
    {"cpuset", .show = proc_pid_cpuset_show},
    {"gid_map", S_IFREG | 0644, .show = proc_pid_gid_map_show, .pwrite = proc_pid_gid_map_pwrite, .by_opener = true},
    {"io", S_IFREG | 0400, .show = proc_pid_io_show, .inside = true},
    {"ns", S_IFDIR, .children = &proc_pid_ns_children},
    {"oom_adj", S_IFREG | 0644, .pread = proc_pid_oom_adj_pread, .pwrite = proc_pid_oom_adj_pwrite},
    {"personality", .show = proc_pid_personality_show, .inside = true},
    {"schedstat", .show = proc_pid_schedstat_show},
    {"setgroups", S_IFREG | 0644, .show = proc_pid_setgroups_show, .pwrite = proc_pid_setgroups_pwrite, .by_opener = true},
    {"uid_map", S_IFREG | 0644, .show = proc_pid_uid_map_show, .pwrite = proc_pid_uid_map_pwrite, .by_opener = true},
    {"wchan", .show = proc_pid_wchan_show},
    {"status", .show = proc_pid_status_show},
    {"task", S_IFDIR, .readdir = proc_pid_task_readdir, .nlink = proc_pid_task_nlink},
});

struct proc_dir_entry proc_pid = {NULL, S_IFDIR,
    .children = &proc_pid_children, .getname = proc_pid_getname};

static struct proc_dir_entry proc_pid_fd = {NULL, S_IFLNK,
    .getname = proc_pid_fd_getname, .readlink = proc_pid_fd_readlink, .inside = true};

static struct proc_dir_entry proc_pid_fdinfo_file = {NULL, S_IFREG,
    .getname = proc_pid_fd_getname, .show = proc_pid_fdinfo_show};

static struct proc_dir_entry proc_pid_task = {NULL, S_IFLNK,
    .getname = proc_pid_task_getname, .readlink = proc_pid_task_readlink};
