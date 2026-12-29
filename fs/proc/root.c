#include <sys/stat.h>
#if __APPLE__
#include <sys/sysctl.h>
#endif
#include <inttypes.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/video.h"
#include "fs/proc.h"
#include "fs/dev.h"
#include "platform/platform.h"
#include "kernel/mm.h"
#include "kernel/random.h"
#include "kernel/ns.h"
#include "util/sync.h"

static int proc_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s version %s %s\n", uts.system, uts.release, uts.version);
    return 0;
}

static unsigned proc_cpu_count(void) {
    unsigned cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const char *e = getenv("ISH_FAKE_NCPU");
    if (e) { int n = atoi(e); if (n > 0) cpus = n; }
    return cpus > 0 ? cpus : 1;
}

// In Linux's layout: a "cpu" line of 10 fields, a line per cpu, then intr,
// ctxt, btime, processes, procs_running, procs_blocked and softirq.
// procps-ng's libproc2 rejects a /proc/stat without the per-cpu lines, so
// `ps -o lstart` failed with "Unable to get system boot time" and codex,
// which runs `ps -o lstart= -p PID` to know its background server again,
// would not start its TUI. The host gives totals only: they are shared out
// evenly over the cpus.
static int proc_show_stat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct cpu_usage usage = get_cpu_usage();
    unsigned cpus = proc_cpu_count();
    proc_printf(buf, "cpu  %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" 0 0 0 0 0 0\n",
            usage.user_ticks, usage.nice_ticks, usage.system_ticks, usage.idle_ticks);
    for (unsigned i = 0; i < cpus; i++)
        proc_printf(buf, "cpu%u %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" 0 0 0 0 0 0\n", i,
                usage.user_ticks / cpus, usage.nice_ticks / cpus,
                usage.system_ticks / cpus, usage.idle_ticks / cpus);
    proc_printf(buf, "intr 0\n");
    proc_printf(buf, "ctxt 0\n");

    // calculate btime (boot time in seconds since epoch) by subtracting uptime from current time
    struct timespec boot_time = timespec_subtract(timespec_now(CLOCK_REALTIME), timespec_now(CLOCK_MONOTONIC));
    proc_printf(buf, "btime %ld\n", boot_time.tv_sec);
    proc_printf(buf, "processes 0\n");
    proc_printf(buf, "procs_running 1\n");
    proc_printf(buf, "procs_blocked 0\n");
    proc_printf(buf, "softirq 0 0 0 0 0 0 0 0 0 0 0\n");
    return 0;
}

static int proc_show_cpuinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned cpus = proc_cpu_count();
    for (unsigned i = 0; i < cpus; i++) {
        proc_printf(buf, "processor\t: %u\n", i);
#ifdef GUEST_ARM64
        // ARM64 format
        proc_printf(buf, "BogoMIPS\t: 48.00\n");
        // Include crypto features that iSH ARM64 emulates
        extern uint32_t guest_arm64_hwcap(void);
        static const char *const names[] = {"fp", "asimd", "evtstrm", "aes", "pmull", "sha1", "sha2",
            "crc32", "atomics", [20] = "asimddp", [21] = "sha512"};
        proc_printf(buf, "Features\t:");
        for (unsigned bit = 0; bit < array_size(names); bit++)
            if (names[bit] != NULL && guest_arm64_hwcap() >> bit & 1)
                proc_printf(buf, " %s", names[bit]);
        proc_printf(buf, "\n");
#if __APPLE__
        // the chip's name as the host gives it (fastfetch, neofetch, lscpu
        // and inxi show it); not on iOS, which has no such sysctl
        char brand[128];
        size_t brand_len = sizeof(brand) - 1;
        if (sysctlbyname("machdep.cpu.brand_string", brand, &brand_len, NULL, 0) == 0 && brand_len > 1) {
            brand[brand_len] = '\0';
            proc_printf(buf, "model name\t: %s\n", brand);
        }
        proc_printf(buf, "CPU implementer\t: 0x61\n");   // Apple
#else
        proc_printf(buf, "CPU implementer\t: 0x00\n");
#endif
        proc_printf(buf, "CPU architecture: 8\n");
        proc_printf(buf, "CPU variant\t: 0x0\n");
        proc_printf(buf, "CPU part\t: 0x000\n");
        proc_printf(buf, "CPU revision\t: 0\n");
#else
        // x86 format
        proc_printf(buf, "vendor_id\t: iSH\n");
#endif
        proc_printf(buf, "\n");
    }
    return 0;
}

// what the guest is told it has (kernel/mm.h): the host's allowance for this
// process and its live headroom when a feed is installed, host RAM capped
// otherwise
static struct mem_usage guest_mem_usage(void) {
    struct mem_usage usage = get_mem_usage();
#if defined(GUEST_64BIT)
    usage.total = ish_guest_ram_bytes();
    usage.free = ish_guest_free_bytes(usage.free);
#endif
#if ANON_MMAP_LIMIT_PAGES > 0
    // What the guest's processes hold (the anonymous-page ledger, as
    // sysinfo counts it): free is at most what they have not taken, so
    // free/top/glances show memory in use rather than none.
    extern _Atomic long anon_page_count;
    long used_pages = atomic_load(&anon_page_count);
    uint64_t used = (uint64_t) (used_pages > 0 ? used_pages : 0) * 4096;
    uint64_t not_taken = used < usage.total ? usage.total - used : 0;
    if (usage.free > not_taken)
        usage.free = not_taken;
#endif
    if (usage.free > usage.total)
        usage.free = usage.total;
    return usage;
}

static void show_kb(struct proc_data *buf, const char *name, uint64_t value) {
    proc_printf(buf, "%s%8"PRIu64" kB\n", name, value / 1024);
}

static int proc_show_meminfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = guest_mem_usage();
    show_kb(buf, "MemTotal:       ", usage.total);
    show_kb(buf, "MemFree:        ", usage.free);
    // what a program may still have: the JVM sizes its heap from this, and
    // without it falls back to assuming 128 GB
    show_kb(buf, "MemAvailable:   ", usage.free);
    show_kb(buf, "MemShared:      ", usage.free);
    // a bunch of crap busybox top needs to see or else it gets stack garbage
    show_kb(buf, "Shmem:          ", 0);
    show_kb(buf, "Buffers:        ", 0);
    show_kb(buf, "Cached:         ", 0);
    show_kb(buf, "Active:         ", 0);   // psutil warns at every use without these
    show_kb(buf, "Inactive:       ", 0);
    show_kb(buf, "SwapTotal:      ", 0);
    show_kb(buf, "SwapFree:       ", 0);
    show_kb(buf, "Dirty:          ", 0);
    show_kb(buf, "Writeback:      ", 0);
    show_kb(buf, "AnonPages:      ", 0);
    show_kb(buf, "Mapped:         ", 0);
    show_kb(buf, "Slab:           ", 0);
    return 0;
}

// Seconds since boot, to the hundredth, as CLOCK_BOOTTIME counts them for the
// guest (sys_clock_gettime). (get_uptime() counts whole seconds: read as
// hundredths, the clock ran 100 times slow.)
static int proc_show_uptime(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct timespec up = timespec_now(CLOCK_MONOTONIC);
    unsigned long sec = (unsigned long) up.tv_sec, hundredths = (unsigned long) (up.tv_nsec / 10000000);
    proc_printf(buf, "%lu.%02lu %lu.%02lu\n", sec, hundredths, sec, hundredths);
    return 0;
}

static int proc_show_loadavg(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    double load[3] = {0};
#ifndef _WIN32
    if (getloadavg(load, 3) < 0)
        memset(load, 0, sizeof(load));
#endif
    // Hundredths by hand. Tasks running / tasks, last pid: not kept
    unsigned long n[3];
    for (int i = 0; i < 3; i++)
        n[i] = (unsigned long) (load[i] * 100 + 0.5);
    proc_printf(buf, "%lu.%02lu %lu.%02lu %lu.%02lu 1/1 %d\n",
            n[0] / 100, n[0] % 100, n[1] / 100, n[1] % 100, n[2] / 100, n[2] % 100, proc_nr(current->pid));
    return 0;
}

static int proc_readlink_self(struct proc_entry *UNUSED(entry), char *buf) {
    // Linux: the bare pid, no trailing slash. prometheus/procfs
    // (node_exporter) does strconv.Atoi(readlink("/proc/self")) and
    // panicked on "40/".
    if (proc_nr(current->tgid) == 0)
        return _ENOENT;     // another namespace's /proc
    // (the first thread may have ended before the others)
    sprintf(buf, "%d", proc_nr(current->group->leader->exiting ? current->pid : current->tgid));
    return 0;
}

static void proc_print_escaped(struct proc_data *buf, const char *str) {
    for (size_t i = 0; str[i]; i++) {
        switch (str[i]) {
            case '\t': case ' ': case '\\':
                proc_printf(buf, "\\%03o", str[i]);
                break;
            default:
                proc_printf(buf, "%c", str[i]);
        }
    }
}

#define proc_printf_comma(buf, at_start, format, ...) do { \
    proc_printf((buf), "%s" format, *(at_start) ? "" : ",", ##__VA_ARGS__); \
    *(at_start) = false; \
} while (0)

// What a process has mounted: the places of its namespace that are under its
// root, the root first, by the paths it knows. free_mount_table() after.
struct mount_table {
    size_t count;
    struct vfsmount **places;
    int *parents;       // the ids of what they are mounted on
    char **points;
};
static void free_mount_table(struct mount_table *table) {
    for (size_t i = 0; i < table->count; i++) {
        vfsmount_release(table->places[i]);
        free(table->points[i]);
    }
    free(table->places);
    free(table->parents);
    free(table->points);
}
static int get_mount_table(struct proc_entry *entry, struct mount_table *table) {
    struct ns *ns = NULL;
    struct fs_info *fs = NULL;
    lock(&pids_lock);
    struct task *task = entry->pid != 0 ? pid_get_task(entry->pid) : current;
    if (task != NULL) {
        ns = ns_of(task, NS_MNT);
        lock(&task->general_lock);
        fs = task->fs;
        if (fs != NULL)
            fs->refcount++;
        unlock(&task->general_lock);
    }
    unlock(&pids_lock);
    if (ns == NULL || fs == NULL) {
        if (ns != NULL)
            ns_release(ns);
        if (fs != NULL)
            fs_info_release(fs);
        return _EINVAL;
    }
    // (from another namespace the root is nowhere: all of them then)
    char root[MAX_PATH];
    if (fs_root_path(fs, root) < 0 || strcmp(root, "/") == 0 || root[1] == '\1')
        root[0] = '\0';
    fs_info_release(fs);

    size_t len = strlen(root);
    struct vfsmount *place;
    struct list *mounts = &((struct mnt_ns *) ns)->mounts;
    lock(&mounts_lock);
    size_t count = list_size(mounts);
    *table = (struct mount_table) {0, calloc(count + 1, sizeof(void *)), calloc(count + 1, sizeof(int)), calloc(count + 1, sizeof(char *))};
    // The list has the longest first; what is mounted on something comes after that here.
    list_for_each_entry_reverse(mounts, place, mounts) {
        if (table->places == NULL || table->parents == NULL || table->points == NULL)
            break;
        if (strncmp(place->point, root, len) != 0 || (place->point[len] != '/' && place->point[len] != '\0'))
            continue;
        char *point = strdup(place->point[len] != '\0' ? place->point + len : "/");
        if (point == NULL)
            break;
        place->refcount++;
        table->parents[table->count] = place->parent != NULL ? place->parent->id : 1;  // an ID not in the table, as on Linux
        table->points[table->count] = point;
        table->places[table->count++] = place;
    }
    unlock(&mounts_lock);
    ns_release(ns);
    return 0;
}

static void proc_print_mount_flags(struct proc_data *buf, struct vfsmount *place) {
    proc_printf(buf, "%s%s%s%s", vfsmount_readonly(place) ? "ro" : "rw", place->flags & MS_NOSUID_ ? ",nosuid" : "",
            place->flags & MS_NODEV_ ? ",nodev" : "", place->flags & MS_NOEXEC_ ? ",noexec" : "");
}

int proc_show_mounts(struct proc_entry *entry, struct proc_data *buf) {
    struct mount_table table;
    int err = get_mount_table(entry, &table);
    if (err < 0)
        return err;
    for (size_t i = 0; i < table.count; i++) {
        struct mount *mount = table.places[i]->mount;
        proc_print_escaped(buf, mount->source);
        proc_printf(buf, " ");
        proc_print_escaped(buf, table.points[i]);
        proc_printf(buf, " %s ", mount->fs->name);
        proc_print_mount_flags(buf, table.places[i]);
        proc_printf(buf, "%s%s 0 0\n", mount->info[0] != '\0' ? "," : "", mount->info);
    }
    free_mount_table(&table);
    return 0;
}

// One line per mount, as Linux writes it:
// ID PARENT MAJOR:MINOR ROOT POINT OPTIONS - TYPE SOURCE SUPER-OPTIONS
// The device numbers are what stat says of the mount's root, so a program can
// match a file's st_dev against this table. Each fs's stat can take its own
// locks, so it runs without mounts_lock.
int proc_show_mountinfo(struct proc_entry *entry, struct proc_data *buf) {
    struct mount_table table;
    int err = get_mount_table(entry, &table);
    if (err < 0)
        return err;
    for (size_t i = 0; i < table.count; i++) {
        struct vfsmount *place = table.places[i];
        struct mount *mount = place->mount;
        struct statbuf stat = {};
        mount->fs->stat(mount, place->root, &stat);
        proc_printf(buf, "%d %d %d:%d ", place->id, table.parents[i], dev_major(stat.dev), dev_minor(stat.dev));
        proc_print_escaped(buf, place->root[0] != '\0' ? place->root : "/");
        proc_printf(buf, " ");
        proc_print_escaped(buf, table.points[i]);
        proc_printf(buf, " ");
        proc_print_mount_flags(buf, place);
        proc_printf(buf, " - %s ", mount->fs->name);
        proc_print_escaped(buf, mount->source);
        proc_printf(buf, " %s%s%s\n", mount->flags & MS_READONLY_ ? "ro" : "rw", mount->info[0] != '\0' ? "," : "", mount->info);
    }
    free_mount_table(&table);
    return 0;
}

// /proc/sys/kernel/overflow{uid,gid}: the IDs an unmapped user or group shows
// as. bwrap reads them before it sets up a sandbox and stops when they are
// missing.
static int proc_show_overflowid(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "65534\n");
    return 0;
}

// [T-ish-proc-random-uuid] /proc/sys/kernel/random/{boot_id,uuid}: random
// v4 UUIDs, boot_id fixed for the life of this ish. T3 Code's server reads
// boot_id at startup and exits when it is missing; systemd tools and others
// read it too.
static void proc_print_uuid(struct proc_data *buf, const unsigned char u[16]) {
    proc_printf(buf, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
            u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
            u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static void make_uuid(unsigned char u[16]) {
    get_random((char *) u, 16);
    u[6] = (u[6] & 0x0f) | 0x40;
    u[8] = (u[8] & 0x3f) | 0x80;
}

static int proc_show_boot_id(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static lock_t boot_id_lock = LOCK_INITIALIZER;
    static unsigned char boot_id[16];
    static bool have_boot_id;
    lock(&boot_id_lock);
    if (!have_boot_id) {
        make_uuid(boot_id);
        have_boot_id = true;
    }
    unsigned char u[16];
    memcpy(u, boot_id, sizeof(u));
    unlock(&boot_id_lock);
    proc_print_uuid(buf, u);
    return 0;
}

static int proc_show_random_uuid(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned char u[16];
    make_uuid(u);
    proc_print_uuid(buf, u);
    return 0;
}

// Settings programs read, with the values Linux boots with: iSH enforces none
// of them. Writing one is refused, as it is to a process without the
// capability, except drop_caches, whose flush nobody needs is accepted.
#define SYSCTL_TEXT(name, text) \
    static int proc_show_##name(struct proc_entry *UNUSED(entry), struct proc_data *buf) { \
        proc_printf(buf, "%s\n", text); \
        return 0; \
    }
// the pool is always full since Linux 5.18 (and here: the host's generator)
SYSCTL_TEXT(entropy_avail, "256")
SYSCTL_TEXT(poolsize, "256")
SYSCTL_TEXT(urandom_min_reseed_secs, "60")
SYSCTL_TEXT(write_wakeup_threshold, "256")
static struct proc_children proc_sys_kernel_random_children = PROC_CHILDREN({
    {"boot_id", .show = proc_show_boot_id},
    {"entropy_avail", .show = proc_show_entropy_avail},
    {"poolsize", .show = proc_show_poolsize},
    {"urandom_min_reseed_secs", .show = proc_show_urandom_min_reseed_secs},
    {"uuid", .show = proc_show_random_uuid},
    {"write_wakeup_threshold", .show = proc_show_write_wakeup_threshold},
});

// Limits and settings that programs look at: iSH's own where it has one, the
// others as Linux starts out.
#define SYSCTL(name, format, ...) \
    static int proc_show_##name(struct proc_entry *UNUSED(entry), struct proc_data *buf) { \
        proc_printf(buf, format "\n", __VA_ARGS__); \
        return 0; \
    }
SYSCTL(cap_last_cap, "%d", 40)
SYSCTL(ostype, "%s", "Linux")
SYSCTL(pid_max, "%d", MAX_PID)
SYSCTL(threads_max, "%d", MAX_PID)
SYSCTL(max_map_count, "%d", 1048576)
SYSCTL(overcommit_memory, "%d", 1)      // nothing is refused for the sum
SYSCTL(swappiness, "%d", 60)
SYSCTL(file_max, "%lld", 9223372036854775807ll)
SYSCTL(nr_open, "%d", 1048576)
SYSCTL(pipe_max_size, "%d", 1048576)
SYSCTL(max_queued_events, "%d", 16384)
SYSCTL(max_user_instances, "%d", 128)
SYSCTL(max_user_watches, "%d", 65536)
SYSCTL(somaxconn, "%d", 4096)
SYSCTL(ip_local_port_range, "%d\t%d", 32768, 60999)
static int proc_show_hostname(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.hostname);
    return 0;
}
static int proc_show_osrelease(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.release);
    return 0;
}


SYSCTL_TEXT(core_pattern, "core")
SYSCTL_TEXT(dmesg_restrict, "0")
static int proc_show_domainname(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.domain);
    return 0;
}
SYSCTL_TEXT(kptr_restrict, "1")
SYSCTL_TEXT(msgmax, "8192")
SYSCTL_TEXT(msgmnb, "16384")
SYSCTL_TEXT(msgmni, "32000")
SYSCTL_TEXT(ngroups_max, "65536")
SYSCTL_TEXT(perf_event_paranoid, "2")
SYSCTL_TEXT(sem, "32000\t1024000000\t500\t32000")
SYSCTL_TEXT(shmall, "18446744073692774399")
SYSCTL_TEXT(shmmax, "18446744073692774399")
SYSCTL_TEXT(shmmni, "4096")
SYSCTL_TEXT(ptrace_scope, "0")
static int proc_show_kernel_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.version);
    return 0;
}
static struct proc_children proc_sys_kernel_yama_children = PROC_CHILDREN({
    {"ptrace_scope", .show = proc_show_ptrace_scope},
});

SYSCTL_TEXT(dirty_background_ratio, "10")
SYSCTL_TEXT(dirty_ratio, "20")
SYSCTL_TEXT(min_free_kbytes, "67584")
SYSCTL_TEXT(mmap_min_addr, "65536")
SYSCTL_TEXT(nr_hugepages, "0")
SYSCTL_TEXT(overcommit_ratio, "50")
SYSCTL_TEXT(page_cluster, "3")
SYSCTL_TEXT(vfs_cache_pressure, "100")
SYSCTL_TEXT(zone_reclaim_mode, "0")
// echo 3 > drop_caches: taken, there is no cache of ours to drop
static ssize_t proc_drop_caches_pread(struct proc_entry *UNUSED(entry), struct proc_data *buf, off_t offset) {
    static const char text[] = "0\n";
    if (offset < 0 || offset >= (off_t) (sizeof(text) - 1))
        return 0;
    size_t n = sizeof(text) - 1 - offset < buf->size ? sizeof(text) - 1 - offset : buf->size;
    memcpy(buf->data, text + offset, n);
    return n;
}
static ssize_t proc_drop_caches_pwrite(struct proc_entry *UNUSED(entry), struct proc_data *buf, off_t UNUSED(offset)) {
    return buf->size;
}

SYSCTL_TEXT(aio_max_nr, "65536")
SYSCTL_TEXT(aio_nr, "0")
SYSCTL_TEXT(lease_break_time, "45")
SYSCTL_TEXT(protected_fifos, "0")
SYSCTL_TEXT(protected_hardlinks, "1")
SYSCTL_TEXT(protected_regular, "0")
SYSCTL_TEXT(protected_symlinks, "1")
SYSCTL_TEXT(suid_dumpable, "0")
SYSCTL_TEXT(mq_msg_max, "10")
SYSCTL_TEXT(mq_msgsize_max, "8192")
SYSCTL_TEXT(mq_queues_max, "256")
// as Linux sizes it: a 25th of memory in 128-byte watches
static int proc_show_epoll_max_user_watches(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%llu\n", (unsigned long long) (ish_guest_ram_bytes() / 25 / 128));
    return 0;
}
// open files, none on a free list, the limit: the descriptors of every
// process, each table taken with a reference of our own and pids_lock dropped
// before its lock, in the order fs/proc/pid.c keeps
static int proc_show_file_nr(struct proc_entry *entry, struct proc_data *buf) {
    unsigned long open = 0;
    for (pid_t_ pid = 1; pid <= MAX_PID; pid++) {
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        struct fdtable *files = NULL;
        if (task != NULL && task_is_leader(task)) {
            lock(&task->general_lock);
            files = task->files;
            if (files != NULL)
                files->refcount++;
            unlock(&task->general_lock);
        }
        unlock(&pids_lock);
        if (files == NULL)
            continue;
        lock(&files->lock);
        for (unsigned i = 0; i < files->size; i++)
            if (files->files[i] != NULL)
                open++;
        unlock(&files->lock);
        fdtable_release(files);
    }
    proc_printf(buf, "%lu\t0\t", open);
    return proc_show_file_max(entry, buf);
}
static struct proc_children proc_sys_fs_epoll_children = PROC_CHILDREN({
    {"max_user_watches", .show = proc_show_epoll_max_user_watches},
});
static struct proc_children proc_sys_fs_mqueue_children = PROC_CHILDREN({
    {"msg_max", .show = proc_show_mq_msg_max},
    {"msgsize_max", .show = proc_show_mq_msgsize_max},
    {"queues_max", .show = proc_show_mq_queues_max},
});

SYSCTL_TEXT(netdev_max_backlog, "1000")
SYSCTL_TEXT(optmem_max, "20480")
SYSCTL_TEXT(rmem_default, "212992")
SYSCTL_TEXT(rmem_max, "212992")
SYSCTL_TEXT(wmem_default, "212992")
SYSCTL_TEXT(wmem_max, "212992")
SYSCTL_TEXT(ip_default_ttl, "64")
SYSCTL_TEXT(ip_forward, "0")
SYSCTL_TEXT(ip_local_reserved_ports, "")
SYSCTL_TEXT(ip_unprivileged_port_start, "1024")
SYSCTL_TEXT(ping_group_range, "0\t2147483647")
SYSCTL_TEXT(tcp_available_congestion_control, "reno cubic")
SYSCTL_TEXT(tcp_congestion_control, "cubic")
SYSCTL_TEXT(tcp_fastopen, "1")
SYSCTL_TEXT(tcp_fin_timeout, "60")
SYSCTL_TEXT(tcp_keepalive_intvl, "75")
SYSCTL_TEXT(tcp_keepalive_probes, "9")
SYSCTL_TEXT(tcp_keepalive_time, "7200")
SYSCTL_TEXT(tcp_max_syn_backlog, "1024")
SYSCTL_TEXT(tcp_max_tw_buckets, "16384")
SYSCTL_TEXT(tcp_mtu_probing, "0")
SYSCTL_TEXT(tcp_rmem, "4096\t131072\t6291456")
SYSCTL_TEXT(tcp_sack, "1")
SYSCTL_TEXT(tcp_syncookies, "1")
SYSCTL_TEXT(tcp_timestamps, "1")
SYSCTL_TEXT(tcp_tw_reuse, "2")
SYSCTL_TEXT(tcp_window_scaling, "1")
SYSCTL_TEXT(tcp_wmem, "4096\t16384\t4194304")
SYSCTL_TEXT(udp_rmem_min, "4096")
SYSCTL_TEXT(udp_wmem_min, "4096")
SYSCTL_TEXT(bindv6only, "0")
SYSCTL_TEXT(disable_ipv6, "0")
SYSCTL_TEXT(ipv6_forwarding, "0")
SYSCTL_TEXT(max_dgram_qlen, "512")
#define IPV6_CONF_IF_FILES \
    {"disable_ipv6", .show = proc_show_disable_ipv6}, \
    {"forwarding", .show = proc_show_ipv6_forwarding},
static struct proc_children proc_sys_net_ipv6_conf_all_children = PROC_CHILDREN({ IPV6_CONF_IF_FILES });
static struct proc_children proc_sys_net_ipv6_conf_default_children = PROC_CHILDREN({ IPV6_CONF_IF_FILES });
static struct proc_children proc_sys_net_ipv6_conf_lo_children = PROC_CHILDREN({ IPV6_CONF_IF_FILES });
static struct proc_children proc_sys_net_ipv6_conf_children = PROC_CHILDREN({
    {"all", S_IFDIR, .children = &proc_sys_net_ipv6_conf_all_children},
    {"default", S_IFDIR, .children = &proc_sys_net_ipv6_conf_default_children},
    {"lo", S_IFDIR, .children = &proc_sys_net_ipv6_conf_lo_children},
});
static struct proc_children proc_sys_net_ipv6_children = PROC_CHILDREN({
    {"bindv6only", .show = proc_show_bindv6only},
    {"conf", S_IFDIR, .children = &proc_sys_net_ipv6_conf_children},
});
static struct proc_children proc_sys_net_unix_children = PROC_CHILDREN({
    {"max_dgram_qlen", .show = proc_show_max_dgram_qlen},
});

static struct proc_children proc_sys_kernel_children = PROC_CHILDREN({
    {"cap_last_cap", .show = proc_show_cap_last_cap},
    {"hostname", .show = proc_show_hostname},
    {"osrelease", .show = proc_show_osrelease},
    {"ostype", .show = proc_show_ostype},
    {"overflowgid", .show = proc_show_overflowid},
    {"overflowuid", .show = proc_show_overflowid},
    {"pid_max", .show = proc_show_pid_max},
    {"random", S_IFDIR, .children = &proc_sys_kernel_random_children},
    {"core_pattern", .show = proc_show_core_pattern},
    {"dmesg_restrict", .show = proc_show_dmesg_restrict},
    {"domainname", .show = proc_show_domainname},
    {"kptr_restrict", .show = proc_show_kptr_restrict},
    {"msgmax", .show = proc_show_msgmax},
    {"msgmnb", .show = proc_show_msgmnb},
    {"msgmni", .show = proc_show_msgmni},
    {"ngroups_max", .show = proc_show_ngroups_max},
    {"perf_event_paranoid", .show = proc_show_perf_event_paranoid},
    {"sem", .show = proc_show_sem},
    {"shmall", .show = proc_show_shmall},
    {"shmmax", .show = proc_show_shmmax},
    {"shmmni", .show = proc_show_shmmni},
    {"version", .show = proc_show_kernel_version},
    {"yama", S_IFDIR, .children = &proc_sys_kernel_yama_children},
    {"threads-max", .show = proc_show_threads_max},
});
static struct proc_children proc_sys_vm_children = PROC_CHILDREN({
    {"max_map_count", .show = proc_show_max_map_count},
    {"overcommit_memory", .show = proc_show_overcommit_memory},
    {"swappiness", .show = proc_show_swappiness},
    {"dirty_background_ratio", .show = proc_show_dirty_background_ratio},
    {"dirty_ratio", .show = proc_show_dirty_ratio},
    {"drop_caches", S_IFREG | 0644, .pread = proc_drop_caches_pread, .pwrite = proc_drop_caches_pwrite},
    {"min_free_kbytes", .show = proc_show_min_free_kbytes},
    {"mmap_min_addr", .show = proc_show_mmap_min_addr},
    {"nr_hugepages", .show = proc_show_nr_hugepages},
    {"overcommit_ratio", .show = proc_show_overcommit_ratio},
    {"page-cluster", .show = proc_show_page_cluster},
    {"vfs_cache_pressure", .show = proc_show_vfs_cache_pressure},
    {"zone_reclaim_mode", .show = proc_show_zone_reclaim_mode},
});
static struct proc_children proc_sys_fs_inotify_children = PROC_CHILDREN({
    {"max_queued_events", .show = proc_show_max_queued_events},
    {"max_user_instances", .show = proc_show_max_user_instances},
    {"max_user_watches", .show = proc_show_max_user_watches},
});
static struct proc_children proc_sys_fs_children = PROC_CHILDREN({
    {"file-max", .show = proc_show_file_max},
    {"inotify", S_IFDIR, .children = &proc_sys_fs_inotify_children},
    {"nr_open", .show = proc_show_nr_open},
    {"pipe-max-size", .show = proc_show_pipe_max_size},
    {"aio-max-nr", .show = proc_show_aio_max_nr},
    {"aio-nr", .show = proc_show_aio_nr},
    {"epoll", S_IFDIR, .children = &proc_sys_fs_epoll_children},
    {"file-nr", .show = proc_show_file_nr},
    {"lease-break-time", .show = proc_show_lease_break_time},
    {"mqueue", S_IFDIR, .children = &proc_sys_fs_mqueue_children},
    {"overflowgid", .show = proc_show_overflowid},
    {"overflowuid", .show = proc_show_overflowid},
    {"protected_fifos", .show = proc_show_protected_fifos},
    {"protected_hardlinks", .show = proc_show_protected_hardlinks},
    {"protected_regular", .show = proc_show_protected_regular},
    {"protected_symlinks", .show = proc_show_protected_symlinks},
    {"suid_dumpable", .show = proc_show_suid_dumpable},
});
static struct proc_children proc_sys_net_core_children = PROC_CHILDREN({
    {"somaxconn", .show = proc_show_somaxconn},
    {"netdev_max_backlog", .show = proc_show_netdev_max_backlog},
    {"optmem_max", .show = proc_show_optmem_max},
    {"rmem_default", .show = proc_show_rmem_default},
    {"rmem_max", .show = proc_show_rmem_max},
    {"wmem_default", .show = proc_show_wmem_default},
    {"wmem_max", .show = proc_show_wmem_max},
});
static struct proc_children proc_sys_net_ipv4_children = PROC_CHILDREN({
    {"ip_local_port_range", .show = proc_show_ip_local_port_range},
    {"ip_default_ttl", .show = proc_show_ip_default_ttl},
    {"ip_forward", .show = proc_show_ip_forward},
    {"ip_local_reserved_ports", .show = proc_show_ip_local_reserved_ports},
    {"ip_unprivileged_port_start", .show = proc_show_ip_unprivileged_port_start},
    {"ping_group_range", .show = proc_show_ping_group_range},
    {"tcp_available_congestion_control", .show = proc_show_tcp_available_congestion_control},
    {"tcp_congestion_control", .show = proc_show_tcp_congestion_control},
    {"tcp_fastopen", .show = proc_show_tcp_fastopen},
    {"tcp_fin_timeout", .show = proc_show_tcp_fin_timeout},
    {"tcp_keepalive_intvl", .show = proc_show_tcp_keepalive_intvl},
    {"tcp_keepalive_probes", .show = proc_show_tcp_keepalive_probes},
    {"tcp_keepalive_time", .show = proc_show_tcp_keepalive_time},
    {"tcp_max_syn_backlog", .show = proc_show_tcp_max_syn_backlog},
    {"tcp_max_tw_buckets", .show = proc_show_tcp_max_tw_buckets},
    {"tcp_mtu_probing", .show = proc_show_tcp_mtu_probing},
    {"tcp_rmem", .show = proc_show_tcp_rmem},
    {"tcp_sack", .show = proc_show_tcp_sack},
    {"tcp_syncookies", .show = proc_show_tcp_syncookies},
    {"tcp_timestamps", .show = proc_show_tcp_timestamps},
    {"tcp_tw_reuse", .show = proc_show_tcp_tw_reuse},
    {"tcp_window_scaling", .show = proc_show_tcp_window_scaling},
    {"tcp_wmem", .show = proc_show_tcp_wmem},
    {"udp_rmem_min", .show = proc_show_udp_rmem_min},
    {"udp_wmem_min", .show = proc_show_udp_wmem_min},
});
static struct proc_children proc_sys_net_children = PROC_CHILDREN({
    {"core", S_IFDIR, .children = &proc_sys_net_core_children},
    {"ipv4", S_IFDIR, .children = &proc_sys_net_ipv4_children},
    {"ipv6", S_IFDIR, .children = &proc_sys_net_ipv6_children},
    {"unix", S_IFDIR, .children = &proc_sys_net_unix_children},
});
// How many namespaces there may be; programs look here whether there are any.
SYSCTL_TEXT(max_namespaces, "15000")
static struct proc_children proc_sys_user_children = PROC_CHILDREN({
    {"max_ipc_namespaces", .show = proc_show_max_namespaces},
    {"max_mnt_namespaces", .show = proc_show_max_namespaces},
    {"max_net_namespaces", .show = proc_show_max_namespaces},
    {"max_pid_namespaces", .show = proc_show_max_namespaces},
    {"max_user_namespaces", .show = proc_show_max_namespaces},
    {"max_uts_namespaces", .show = proc_show_max_namespaces},
});
static struct proc_children proc_sys_children = PROC_CHILDREN({
    {"fs", S_IFDIR, .children = &proc_sys_fs_children},
    {"kernel", S_IFDIR, .children = &proc_sys_kernel_children},
    {"net", S_IFDIR, .children = &proc_sys_net_children},
    {"user", S_IFDIR, .children = &proc_sys_user_children},
    {"vm", S_IFDIR, .children = &proc_sys_vm_children},
});


// Block devices, swap, modules and locks: none here, and the files say so in
// the shape Linux gives them, so that iostat, swapon, lsmod, lslocks, free
// and vmstat run and find nothing. No stall accounting either (pressure).
static int proc_show_cmdline(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "ish\n");
    return 0;
}
static int proc_show_empty(struct proc_entry *UNUSED(entry), struct proc_data *UNUSED(buf)) {
    return 0;
}
static int proc_show_swaps(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    return 0;
}
static int proc_show_partitions(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "major minor  #blocks  name\n\n");
    return 0;
}
static int proc_show_cgroups(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // (hierarchy 0: they are in the one of version 2)
    proc_printf(buf, "#subsys_name\thierarchy\tnum_cgroups\tenabled\ncpu\t0\t1\t1\ncpuacct\t0\t1\t1\nmemory\t0\t1\t1\npids\t0\t1\t1\n");
    return 0;
}
static int proc_show_interrupts(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "           ");
    for (unsigned i = 0; i < proc_cpu_count(); i++)
        proc_printf(buf, "CPU%-8u", i);
    proc_printf(buf, "\n");
    return 0;
}
// An empty directory: /sys/block and the like, which lsblk, blkid and
// psutil's disk counters look through; there are no block devices here.
bool proc_readdir_none(struct proc_entry *UNUSED(entry), uint64_t *UNUSED(index), struct proc_entry *UNUSED(next_entry)) {
    return false;
}
static int proc_show_softirqs(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static const char *const names[] = {"HI", "TIMER", "NET_TX", "NET_RX", "BLOCK", "IRQ_POLL", "TASKLET", "SCHED", "HRTIMER", "RCU"};
    proc_printf(buf, "                    ");
    for (unsigned i = 0; i < proc_cpu_count(); i++)
        proc_printf(buf, "CPU%-8u", i);
    proc_printf(buf, "\n");
    for (size_t j = 0; j < sizeof(names) / sizeof(names[0]); j++) {
        proc_printf(buf, "%12s:", names[j]);
        for (unsigned i = 0; i < proc_cpu_count(); i++)
            proc_printf(buf, " %10u", 0);
        proc_printf(buf, "\n");
    }
    return 0;
}
// One zone holding the guest's RAM; the per-order and per-cpu detail of a
// real allocator is not there to give.
static int proc_show_zoneinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = guest_mem_usage();
    uint64_t pages = usage.total / 4096, free = usage.free / 4096;
    proc_printf(buf, "Node 0, zone   Normal\n"
                     "  per-node stats\n"
                     "      nr_inactive_anon %llu\n"
                     "      nr_active_anon 0\n"
                     "      nr_inactive_file 0\n"
                     "      nr_active_file 0\n"
                     "  pages free     %llu\n"
                     "        min      0\n"
                     "        low      0\n"
                     "        high     0\n"
                     "        spanned  %llu\n"
                     "        present  %llu\n"
                     "        managed  %llu\n"
                     "        cma      0\n"
                     "        protection: (0, 0, 0, 0)\n"
                     "  pagesets\n"
                     "  node_unreclaimable:  0\n"
                     "  start_pfn:           0\n",
                (unsigned long long) (pages - free), (unsigned long long) free,
                (unsigned long long) pages, (unsigned long long) pages, (unsigned long long) pages);
    return 0;
}
static int proc_show_buddyinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // no page allocator of our own to report on: one zone, no free-list counts
    proc_printf(buf, "Node 0, zone   Normal      0      0      0      0      0      0      0      0      0      0      0\n");
    return 0;
}
// The device drivers there are (fs/dev.c), by major number.
static int proc_show_devices(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Character devices:\n  1 mem\n  4 tty\n  5 /dev/tty\n%s128 ptm\n136 pts\n240 ish\n\nBlock devices:\n",
            video_has_codecs() ? " 81 video4linux\n" : "");
    return 0;
}
static int proc_show_pressure(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
            "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n");
    return 0;
}
static struct proc_children proc_pressure_children = PROC_CHILDREN({
    {"cpu", .show = proc_show_pressure},
    {"io", .show = proc_show_pressure},
    {"memory", .show = proc_show_pressure},
});
// the CPUs' running time as /proc/stat has it, nothing waiting or sliced
static int proc_show_schedstat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct timespec now = timespec_now(CLOCK_MONOTONIC);
    proc_printf(buf, "version 15\ntimestamp %llu\n",
            (unsigned long long) now.tv_sec * 100 + now.tv_nsec / 10000000);
    struct cpu_usage usage = get_cpu_usage();
    unsigned cpus = proc_cpu_count();
    unsigned long long running_ns = (usage.user_ticks + usage.nice_ticks + usage.system_ticks) / cpus * 10000000ull;
    for (unsigned i = 0; i < cpus; i++)
        proc_printf(buf, "cpu%u 0 0 0 0 0 0 %llu 0 0\n", i, running_ns);
    return 0;
}
// the counters vmstat, psutil and node_exporter read; pages of 4096
static int proc_show_vmstat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = guest_mem_usage();
    unsigned long long free_pages = usage.free / 4096, used_pages = (usage.total - usage.free) / 4096;
    proc_printf(buf, "nr_free_pages %llu\n", free_pages);
    proc_printf(buf, "nr_zone_inactive_anon 0\nnr_zone_active_anon %llu\nnr_zone_inactive_file 0\nnr_zone_active_file 0\n"
            "nr_zone_unevictable 0\nnr_mlock 0\nnr_inactive_anon 0\nnr_active_anon %llu\nnr_inactive_file 0\n"
            "nr_active_file 0\nnr_unevictable 0\nnr_anon_pages %llu\nnr_mapped 0\nnr_file_pages 0\nnr_dirty 0\n"
            "nr_writeback 0\nnr_shmem 0\nnr_slab_reclaimable 0\nnr_slab_unreclaimable 0\nnr_page_table_pages 0\n"
            "nr_kernel_stack 0\nnr_dirty_threshold 0\nnr_dirty_background_threshold 0\n"
            "pgpgin 0\npgpgout 0\npswpin 0\npswpout 0\npgalloc_normal 0\npgfree 0\npgfault 0\npgmajfault 0\n"
            "pgscan_kswapd 0\npgscan_direct 0\npgsteal_kswapd 0\npgsteal_direct 0\noom_kill 0\n",
            used_pages, used_pages, used_pages);
    return 0;
}
// /proc/thread-self: the calling thread
static int proc_readlink_thread_self(struct proc_entry *UNUSED(entry), char *buf) {
    if (proc_nr(current->tgid) == 0)
        return _ENOENT;
    sprintf(buf, "%d/task/%d", proc_nr(current->tgid), proc_nr(current->pid));
    return 0;
}

// what mount(2) takes and Linux knows
static int proc_show_filesystems(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // The types of /proc/mounts, the disk-backed ones without "nodev":
    // psutil's disk_partitions (glances, many monitors) lists a mount only
    // when its type is a disk type here.
    proc_printf(buf, "nodev\tsysfs\nnodev\tproc\nnodev\ttmpfs\nnodev\tdevpts\nnodev\tcgroup2\n\tfake\n\treal\n");
    return 0;
}

// Forward declaration for /proc/net
extern struct proc_children proc_net_children;
// [T-netfs-host-call] /proc/fs/netfs/<name> (fs/netfs.c)
extern struct proc_children proc_fs_children;

// in alphabetical order
struct proc_dir_entry proc_root_entries[] = {
    {"buddyinfo", .show = proc_show_buddyinfo},
    {"cgroups", .show = proc_show_cgroups},
    {"cmdline", .show = proc_show_cmdline},
    {"cpuinfo", .show = proc_show_cpuinfo},
    {"crypto", .show = proc_show_empty},
    {"devices", .show = proc_show_devices},
    {"diskstats", .show = proc_show_empty},
    {"filesystems", .show = proc_show_filesystems},
    {"fs", S_IFDIR, .children = &proc_fs_children},
    {"interrupts", .show = proc_show_interrupts},
    {"ish", S_IFDIR, .children = &proc_ish_children},
    {"loadavg", .show = proc_show_loadavg},
    {"locks", .show = proc_show_empty},
    {"meminfo", .show = proc_show_meminfo},
    {"modules", .show = proc_show_empty},
    {"mounts", .show = proc_show_mounts},
    {"net", S_IFDIR, .children = &proc_net_children},
    {"partitions", .show = proc_show_partitions},
    {"pressure", S_IFDIR, .children = &proc_pressure_children},
    {"schedstat", .show = proc_show_schedstat},
    {"self", S_IFLNK, .readlink = proc_readlink_self},
    {"softirqs", .show = proc_show_softirqs},
    {"stat", .show = proc_show_stat},
    {"swaps", .show = proc_show_swaps},
    {"sys", S_IFDIR, .children = &proc_sys_children},
    {"thread-self", S_IFLNK, .readlink = proc_readlink_thread_self},
    {"uptime", .show = proc_show_uptime},
    {"version", .show = proc_show_version},
    {"vmstat", .show = proc_show_vmstat},
    {"zoneinfo", .show = proc_show_zoneinfo},
};
#define PROC_ROOT_LEN sizeof(proc_root_entries)/sizeof(proc_root_entries[0])

static bool proc_root_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next_entry) {
    if (*index < PROC_ROOT_LEN) {
        *next_entry = (struct proc_entry) {&proc_root_entries[*index], *index, NULL, NULL, 0, 0};
        (*index)++;
        return true;
    }

    pid_t_ pid = *index - PROC_ROOT_LEN;
    if (pid <= MAX_PID) {
        // Processes only. The other threads are there too when asked for by
        // number, but not listed: ps and pgrep took each for a process.
        lock(&pids_lock);
        struct task *task;
        do {
            pid++;
            task = pid <= MAX_PID ? pid_get_task(pid) : NULL;
        } while (pid <= MAX_PID && (task == NULL || !task_is_leader(task) || proc_nr(pid) == 0));
        unlock(&pids_lock);
        if (pid > MAX_PID)
            return false;
        *next_entry = (struct proc_entry) {&proc_pid, .pid = pid};
        *index = pid + PROC_ROOT_LEN;
        return true;
    }

    return false;
}

// Any task by its number, a thread too.
static bool proc_root_lookup(const char *name, struct proc_entry *next_entry) {
    pid_t_ pid = 0;
    if (*name < '1' || *name > '9')
        return false;
    for (; *name >= '0' && *name <= '9' && pid <= MAX_PID; name++)
        pid = pid * 10 + (*name - '0');
    if (*name != '\0' || pid > MAX_PID)
        return false;
    lock(&pids_lock);
    pid = pid_from_in(proc_ns, pid);
    bool found = pid_get_task(pid) != NULL;
    unlock(&pids_lock);
    if (found)
        *next_entry = (struct proc_entry) {&proc_pid, .pid = pid};
    return found;
}

struct proc_dir_entry proc_root = {NULL, S_IFDIR, .readdir = proc_root_readdir, .lookup = proc_root_lookup};

// === /sys ===
// Only what programs ask for before they size their thread pools: which CPUs
// there are, and that each is a core of one package. PyTorch's cpuinfo, for
// one, gives up without the lists. What is not known here (caches, clock
// rates) is not there, as on many machines.
static int sys_show_cpu_list(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned cpus = proc_cpu_count();
    proc_printf(buf, cpus > 1 ? "0-%u\n" : "%u\n", cpus - 1);
    return 0;
}
static int sys_show_kernel_max(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%u\n", proc_cpu_count() - 1);
    return 0;
}
static int sys_show_offline(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "\n");
    return 0;
}
// (the number of the CPU is in entry->fd)
static int sys_show_core_id(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%d\n", entry->fd);
    return 0;
}
static int sys_show_package_id(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0\n");
    return 0;
}

// The same two as masks: hex, in groups of 32 CPUs, the highest first.
static void sys_print_mask(struct proc_data *buf, unsigned first, unsigned last) {
    for (int group = (proc_cpu_count() - 1) / 32; group >= 0; group--) {
        dword_t mask = 0;
        for (unsigned cpu = first; cpu <= last; cpu++)
            if (cpu / 32 == (unsigned) group)
                mask |= 1u << cpu % 32;
        proc_printf(buf, "%08x%s", mask, group > 0 ? "," : "\n");
    }
}
static int sys_show_core_mask(struct proc_entry *entry, struct proc_data *buf) {
    sys_print_mask(buf, entry->fd, entry->fd);
    return 0;
}
static int sys_show_package_mask(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    sys_print_mask(buf, 0, proc_cpu_count() - 1);
    return 0;
}

static struct proc_children sys_cpu_topology_children = PROC_CHILDREN({
    {"core_id", .show = sys_show_core_id},
    {"core_siblings", .show = sys_show_package_mask},
    {"core_siblings_list", .show = sys_show_cpu_list},
    {"physical_package_id", .show = sys_show_package_id},
    {"thread_siblings", .show = sys_show_core_mask},
    {"thread_siblings_list", .show = sys_show_core_id},
});
#ifdef GUEST_ARM64
// as /proc/cpuinfo has it: implementer, variant, part and revision 0. oneDNN
// (in PyTorch) complains on every start if it is missing.
static int sys_show_midr(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    extern bool guest_arm64_id_register(uint32_t key, uint64_t *value);
    uint64_t midr = 0;
    guest_arm64_id_register(1 << 14, &midr);   // op0=3 op1=0 CRn=0 CRm=0 op2=0: what MRS gives
    proc_printf(buf, "0x%016llx\n", (unsigned long long) midr);
    return 0;
}
static struct proc_children sys_cpu_identification_children = PROC_CHILDREN({
    {"midr_el1", .show = sys_show_midr},
});
static struct proc_children sys_cpu_regs_children = PROC_CHILDREN({
    {"identification", S_IFDIR, .children = &sys_cpu_identification_children},
});
#endif

// Caches, per CPU: L1 data, L1 instruction, L2 (index0..2), the sizes the
// host's (its smallest core's on a mixed one) and the line 128 bytes on Apple
// silicon. hwloc, OpenBLAS, PyTorch's cpuinfo and lscpu read them; L2 is
// shared by the host's cluster of cores. (entry->fd is the CPU, entry->pid the
// index.)
struct sys_cache {
    unsigned level;
    const char *type;
    const char *host_key;
    uint64_t fallback;
    bool shared;
};
static const struct sys_cache sys_caches[] = {
    {1, "Data", "hw.l1dcachesize", 64 << 10, false},
    {1, "Instruction", "hw.l1icachesize", 128 << 10, false},
    {2, "Unified", "hw.l2cachesize", 4 << 20, true},
};
static uint64_t sys_host_value(const char *key, uint64_t fallback) {
#if __APPLE__
    uint64_t value = 0;
    size_t len = sizeof(value);
    if (sysctlbyname(key, &value, &len, NULL, 0) == 0 && value != 0)
        return value;
#else
    (void) key;
#endif
    return fallback;
}
static void sys_cache_span(struct proc_entry *entry, unsigned *first, unsigned *last) {
    unsigned cpu = entry->fd, cpus = proc_cpu_count();
    if (!sys_caches[entry->pid].shared) {
        *first = *last = cpu;
        return;
    }
    unsigned per = (unsigned) sys_host_value("hw.perflevel0.cpusperl2", cpus);
    if (per == 0 || per > cpus)
        per = cpus;
    *first = cpu - cpu % per;
    *last = *first + per - 1 < cpus ? *first + per - 1 : cpus - 1;
}
static int sys_show_cache_level(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%u\n", sys_caches[entry->pid].level);
    return 0;
}
static int sys_show_cache_type(struct proc_entry *entry, struct proc_data *buf) {
    proc_printf(buf, "%s\n", sys_caches[entry->pid].type);
    return 0;
}
static int sys_show_cache_size(struct proc_entry *entry, struct proc_data *buf) {
    const struct sys_cache *cache = &sys_caches[entry->pid];
    proc_printf(buf, "%lluK\n", (unsigned long long) (sys_host_value(cache->host_key, cache->fallback) >> 10));
    return 0;
}
static int sys_show_cache_line(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
#if __APPLE__
    uint64_t fallback = 128;
#else
    uint64_t fallback = 64;
#endif
    proc_printf(buf, "%llu\n", (unsigned long long) sys_host_value("hw.cachelinesize", fallback));
    return 0;
}
static int sys_show_cache_id(struct proc_entry *entry, struct proc_data *buf) {
    unsigned first, last;
    sys_cache_span(entry, &first, &last);
    proc_printf(buf, "%u\n", first);
    return 0;
}
static int sys_show_cache_shared_list(struct proc_entry *entry, struct proc_data *buf) {
    unsigned first, last;
    sys_cache_span(entry, &first, &last);
    if (first == last)
        proc_printf(buf, "%u\n", first);
    else
        proc_printf(buf, "%u-%u\n", first, last);
    return 0;
}
static int sys_show_cache_shared_map(struct proc_entry *entry, struct proc_data *buf) {
    unsigned first, last;
    sys_cache_span(entry, &first, &last);
    sys_print_mask(buf, first, last);
    return 0;
}
static struct proc_children sys_cache_index_children = PROC_CHILDREN({
    {"coherency_line_size", .show = sys_show_cache_line},
    {"id", .show = sys_show_cache_id},
    {"level", .show = sys_show_cache_level},
    {"shared_cpu_list", .show = sys_show_cache_shared_list},
    {"shared_cpu_map", .show = sys_show_cache_shared_map},
    {"size", .show = sys_show_cache_size},
    {"type", .show = sys_show_cache_type},
});
static void sys_cache_index_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "index%d", entry->pid);
}
static struct proc_dir_entry sys_cache_index = {NULL, S_IFDIR,
    .getname = sys_cache_index_getname, .children = &sys_cache_index_children};
static bool sys_cache_readdir(struct proc_entry *entry, uint64_t *index, struct proc_entry *next_entry) {
    if (*index >= array_size(sys_caches))
        return false;
    *next_entry = (struct proc_entry) {&sys_cache_index, .pid = (pid_t_) *index, .fd = entry->fd};
    (*index)++;
    return true;
}
static struct proc_children sys_cpu_n_children = PROC_CHILDREN({
#ifdef GUEST_ARM64
    {"regs", S_IFDIR, .children = &sys_cpu_regs_children},
#endif
    {"cache", S_IFDIR, .readdir = sys_cache_readdir},
    {"topology", S_IFDIR, .children = &sys_cpu_topology_children},
});
static void sys_cpu_n_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "cpu%d", entry->fd);
}
static struct proc_dir_entry sys_cpu_n = {NULL, S_IFDIR, .getname = sys_cpu_n_getname, .children = &sys_cpu_n_children};

// no CPU is isolated or tickless; no SMT to control
SYSCTL_TEXT(smt_active, "0")
SYSCTL_TEXT(smt_control, "notsupported")
static struct proc_children sys_cpu_smt_children = PROC_CHILDREN({
    {"active", .show = proc_show_smt_active},
    {"control", .show = proc_show_smt_control},
});
static struct proc_dir_entry sys_cpu_files[] = {
    {"isolated", .show = sys_show_offline},
    {"kernel_max", .show = sys_show_kernel_max},
    {"nohz_full", .show = sys_show_offline},
    {"offline", .show = sys_show_offline},
    {"online", .show = sys_show_cpu_list},
    {"possible", .show = sys_show_cpu_list},
    {"present", .show = sys_show_cpu_list},
    {"smt", S_IFDIR, .children = &sys_cpu_smt_children},
};
#define SYS_CPU_FILES (sizeof(sys_cpu_files) / sizeof(sys_cpu_files[0]))
static bool sys_cpu_readdir(struct proc_entry *UNUSED(entry), uint64_t *index, struct proc_entry *next_entry) {
    if (*index < SYS_CPU_FILES)
        *next_entry = (struct proc_entry) {&sys_cpu_files[*index]};
    else if (*index < SYS_CPU_FILES + proc_cpu_count())
        *next_entry = (struct proc_entry) {&sys_cpu_n, .fd = *index - SYS_CPU_FILES};
    else
        return false;
    (*index)++;
    return true;
}


// NUMA: the one node, with every CPU and all the memory (numactl, hwloc, the
// JVM's and OpenBLAS's topology scans)
SYSCTL_TEXT(node_zero, "0")
SYSCTL_TEXT(node_distance, "10")
static int sys_show_node_meminfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = guest_mem_usage();
    proc_printf(buf, "Node 0 MemTotal:       %llu kB\nNode 0 MemFree:        %llu kB\nNode 0 MemUsed:        %llu kB\n",
            (unsigned long long) usage.total / 1024, (unsigned long long) usage.free / 1024,
            (unsigned long long) (usage.total - usage.free) / 1024);
    return 0;
}
static struct proc_children sys_node0_children = PROC_CHILDREN({
    {"cpulist", .show = sys_show_cpu_list},
    {"cpumap", .show = sys_show_package_mask},
    {"distance", .show = proc_show_node_distance},
    {"meminfo", .show = sys_show_node_meminfo},
});
static struct proc_children sys_node_children = PROC_CHILDREN({
    {"has_cpu", .show = proc_show_node_zero},
    {"has_memory", .show = proc_show_node_zero},
    {"has_normal_memory", .show = proc_show_node_zero},
    {"node0", S_IFDIR, .children = &sys_node0_children},
    {"online", .show = proc_show_node_zero},
    {"possible", .show = proc_show_node_zero},
});
// transparent huge pages: none, said the way Linux says it (Redis, valkey and
// MongoDB read the choice and warn when it is [always])
SYSCTL_TEXT(thp_enabled, "always madvise [never]")
SYSCTL_TEXT(thp_defrag, "always defer defer+madvise madvise [never]")
SYSCTL_TEXT(thp_shmem_enabled, "always within_size advise [never] deny force")
SYSCTL_TEXT(thp_hpage_pmd_size, "2097152")
SYSCTL_TEXT(thp_use_zero_page, "1")
static struct proc_children sys_thp_children = PROC_CHILDREN({
    {"defrag", .show = proc_show_thp_defrag},
    {"enabled", .show = proc_show_thp_enabled},
    {"hpage_pmd_size", .show = proc_show_thp_hpage_pmd_size},
    {"shmem_enabled", .show = proc_show_thp_shmem_enabled},
    {"use_zero_page", .show = proc_show_thp_use_zero_page},
});
static struct proc_children sys_kernel_mm_children = PROC_CHILDREN({
    {"transparent_hugepage", S_IFDIR, .children = &sys_thp_children},
});
static struct proc_children sys_kernel_children = PROC_CHILDREN({
    {"mm", S_IFDIR, .children = &sys_kernel_mm_children},
});
// the machine, as the host names it, where a device tree would (fastfetch's Host line)
static int sys_show_dt_model(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    char model[64] = "";
#if __APPLE__
    size_t len = sizeof(model) - 1;
    if (sysctlbyname("hw.model", model, &len, NULL, 0) != 0 || model[0] == '\0')
        strcpy(model, "Apple");
#else
    strcpy(model, "ish");
#endif
    proc_printf(buf, "%s\n", model);
    return 0;
}
static struct proc_children sys_dt_base_children = PROC_CHILDREN({
    {"model", .show = sys_show_dt_model},
});
static struct proc_children sys_devicetree_children = PROC_CHILDREN({
    {"base", S_IFDIR, .children = &sys_dt_base_children},
});
static struct proc_children sys_firmware_children = PROC_CHILDREN({
    {"devicetree", S_IFDIR, .children = &sys_devicetree_children},
});
static struct proc_children sys_devices_system_children = PROC_CHILDREN({
    {"cpu", S_IFDIR, .readdir = sys_cpu_readdir},
    {"node", S_IFDIR, .children = &sys_node_children},
});
static struct proc_children sys_virtual_children = PROC_CHILDREN({
    {"video4linux", S_IFDIR, .readdir = sys_video_devices_readdir},
});
static struct proc_children sys_devices_children = PROC_CHILDREN({
    {"system", S_IFDIR, .children = &sys_devices_system_children},
    {"virtual", S_IFDIR, .children = &sys_virtual_children},
});
// /sys/class/net (fs/proc/net.c)
extern struct proc_children sys_class_children;
static struct proc_children sys_dev_children = PROC_CHILDREN({
    {"block", S_IFDIR, .readdir = proc_readdir_none},
    {"char", S_IFDIR, .readdir = sys_video_numbers_readdir},
});
// Where the control groups are mounted.
static struct proc_children sys_fs_children = PROC_CHILDREN({
    {"cgroup", S_IFDIR, .readdir = proc_readdir_none},
});
static struct proc_children sys_children = PROC_CHILDREN({
    {"block", S_IFDIR, .readdir = proc_readdir_none},
    {"class", S_IFDIR, .children = &sys_class_children},
    {"dev", S_IFDIR, .children = &sys_dev_children},
    {"devices", S_IFDIR, .children = &sys_devices_children},
    {"firmware", S_IFDIR, .children = &sys_firmware_children},
    {"fs", S_IFDIR, .children = &sys_fs_children},
    {"kernel", S_IFDIR, .children = &sys_kernel_children},
});
struct proc_dir_entry sys_root = {NULL, S_IFDIR, .children = &sys_children};
