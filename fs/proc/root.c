#include <sys/stat.h>
#include <inttypes.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/proc.h"
#include "fs/dev.h"
#include "platform/platform.h"
#include "kernel/random.h"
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
        proc_printf(buf, "CPU implementer\t: 0x00\n");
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

static void show_kb(struct proc_data *buf, const char *name, uint64_t value) {
    proc_printf(buf, "%s%8"PRIu64" kB\n", name, value / 1024);
}

static int proc_show_meminfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = get_mem_usage();
#if defined(GUEST_64BIT)
    // Cap reported memory to match sys_sysinfo limit.
    // Reporting full host RAM (e.g. 24GB) causes V8 to set heap_size_limit=4GB
    // which exhausts the emulator's limited address space.
    #define MEMINFO_MAX_RAM (4ULL * 1024 * 1024 * 1024)
    if (usage.total > MEMINFO_MAX_RAM)
        usage.total = MEMINFO_MAX_RAM;
    if (usage.free > MEMINFO_MAX_RAM)
        usage.free = MEMINFO_MAX_RAM;
#endif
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
            n[0] / 100, n[0] % 100, n[1] / 100, n[1] % 100, n[2] / 100, n[2] % 100, current->pid);
    return 0;
}

static int proc_readlink_self(struct proc_entry *UNUSED(entry), char *buf) {
    sprintf(buf, "%d/", current->pid);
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

int proc_show_mounts(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        const char *point = mount->point;
        if (point[0] == '\0')
            point = "/";

        proc_print_escaped(buf, mount->source);
        proc_printf(buf, " ");
        proc_print_escaped(buf, point);
        proc_printf(buf, " %s ", mount->fs->name);
        bool at_start = true;
        proc_printf_comma(buf, &at_start, "%s", mount->flags & MS_READONLY_ ? "ro" : "rw");
        if (mount->flags & MS_NOSUID_)
            proc_printf_comma(buf, &at_start, "nosuid");
        if (mount->flags & MS_NODEV_)
            proc_printf_comma(buf, &at_start, "nodev");
        if (mount->flags & MS_NOEXEC_)
            proc_printf_comma(buf, &at_start, "noexec");
        if (strcmp(mount->info, "") != 0)
            proc_printf_comma(buf, &at_start, "%s", mount->info);
        proc_printf(buf, " 0 0\n");
    };
    return 0;
}

// One line per mount, root first, as Linux writes it:
// ID PARENT MAJOR:MINOR ROOT POINT OPTIONS - TYPE SOURCE SUPER-OPTIONS
// The device numbers are what stat says of the mount's root, so a program can
// match a file's st_dev against this table. Each fs's stat can take its own
// locks, so the table is copied under mounts_lock and stat runs outside it.
int proc_show_mountinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mount *mount;
    lock(&mounts_lock);
    size_t count = 0;
    list_for_each_entry(&mounts, mount, mounts)
        count++;
    struct mount **table = malloc(count * sizeof(*table));
    if (table == NULL) {
        unlock(&mounts_lock);
        return _ENOMEM;
    }
    size_t n = 0;
    list_for_each_entry(&mounts, mount, mounts) {
        mount->refcount++;
        table[n++] = mount;
    }
    unlock(&mounts_lock);

    // The list is longest mount point first: walk it backwards for root first,
    // and a mount's parent is the next mount on from it whose point covers it.
    for (size_t i = n; i-- > 0;) {
        mount = table[i];
        int parent = 1; // root's parent: an ID not in the table, as on Linux
        for (size_t j = i + 1; j < n; j++) {
            size_t len = strlen(table[j]->point);
            if (strncmp(mount->point, table[j]->point, len) == 0 && mount->point[len] == '/') {
                parent = table[j]->id;
                break;
            }
        }
        struct statbuf stat = {};
        mount->fs->stat(mount, "", &stat);
        const char *point = mount->point[0] == '\0' ? "/" : mount->point;

        proc_printf(buf, "%d %d %d:%d / ", mount->id, parent, dev_major(stat.dev), dev_minor(stat.dev));
        proc_print_escaped(buf, point);
        proc_printf(buf, " %s", mount->flags & MS_READONLY_ ? "ro" : "rw");
        if (mount->flags & MS_NOSUID_)
            proc_printf(buf, ",nosuid");
        if (mount->flags & MS_NODEV_)
            proc_printf(buf, ",nodev");
        if (mount->flags & MS_NOEXEC_)
            proc_printf(buf, ",noexec");
        proc_printf(buf, " - %s ", mount->fs->name);
        proc_print_escaped(buf, mount->source);
        proc_printf(buf, " %s", mount->flags & MS_READONLY_ ? "ro" : "rw");
        if (strcmp(mount->info, "") != 0)
            proc_printf(buf, ",%s", mount->info);
        proc_printf(buf, "\n");
    }
    for (size_t i = 0; i < n; i++)
        mount_release(table[i]);
    free(table);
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

static struct proc_children proc_sys_kernel_random_children = PROC_CHILDREN({
    {"boot_id", .show = proc_show_boot_id},
    {"uuid", .show = proc_show_random_uuid},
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

static struct proc_children proc_sys_kernel_children = PROC_CHILDREN({
    {"cap_last_cap", .show = proc_show_cap_last_cap},
    {"hostname", .show = proc_show_hostname},
    {"osrelease", .show = proc_show_osrelease},
    {"ostype", .show = proc_show_ostype},
    {"overflowgid", .show = proc_show_overflowid},
    {"overflowuid", .show = proc_show_overflowid},
    {"pid_max", .show = proc_show_pid_max},
    {"random", S_IFDIR, .children = &proc_sys_kernel_random_children},
    {"threads-max", .show = proc_show_threads_max},
});
static struct proc_children proc_sys_vm_children = PROC_CHILDREN({
    {"max_map_count", .show = proc_show_max_map_count},
    {"overcommit_memory", .show = proc_show_overcommit_memory},
    {"swappiness", .show = proc_show_swappiness},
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
});
static struct proc_children proc_sys_net_core_children = PROC_CHILDREN({
    {"somaxconn", .show = proc_show_somaxconn},
});
static struct proc_children proc_sys_net_ipv4_children = PROC_CHILDREN({
    {"ip_local_port_range", .show = proc_show_ip_local_port_range},
});
static struct proc_children proc_sys_net_children = PROC_CHILDREN({
    {"core", S_IFDIR, .children = &proc_sys_net_core_children},
    {"ipv4", S_IFDIR, .children = &proc_sys_net_ipv4_children},
});
static struct proc_children proc_sys_children = PROC_CHILDREN({
    {"fs", S_IFDIR, .children = &proc_sys_fs_children},
    {"kernel", S_IFDIR, .children = &proc_sys_kernel_children},
    {"net", S_IFDIR, .children = &proc_sys_net_children},
    {"vm", S_IFDIR, .children = &proc_sys_vm_children},
});

// what mount(2) takes and Linux knows
static int proc_show_filesystems(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "nodev\tsysfs\nnodev\tproc\nnodev\ttmpfs\nnodev\tdevpts\n");
    return 0;
}

// Forward declaration for /proc/net
extern struct proc_children proc_net_children;
// [T-netfs-host-call] /proc/fs/netfs/<name> (fs/netfs.c)
extern struct proc_children proc_fs_children;

// in alphabetical order
struct proc_dir_entry proc_root_entries[] = {
    {"cpuinfo", .show = proc_show_cpuinfo},
    {"filesystems", .show = proc_show_filesystems},
    {"fs", S_IFDIR, .children = &proc_fs_children},
    {"ish", S_IFDIR, .children = &proc_ish_children},
    {"loadavg", .show = proc_show_loadavg},
    {"meminfo", .show = proc_show_meminfo},
    {"mounts", .show = proc_show_mounts},
    {"net", S_IFDIR, .children = &proc_net_children},
    {"self", S_IFLNK, .readlink = proc_readlink_self},
    {"stat", .show = proc_show_stat},
    {"sys", S_IFDIR, .children = &proc_sys_children},
    {"uptime", .show = proc_show_uptime},
    {"version", .show = proc_show_version},
};
#define PROC_ROOT_LEN sizeof(proc_root_entries)/sizeof(proc_root_entries[0])

static bool proc_root_readdir(struct proc_entry *UNUSED(entry), unsigned long *index, struct proc_entry *next_entry) {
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
        } while (pid <= MAX_PID && (task == NULL || !task_is_leader(task)));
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
    proc_printf(buf, "0x%016x\n", 0xf << 16);   // architecture: see the ID registers
    return 0;
}
static struct proc_children sys_cpu_identification_children = PROC_CHILDREN({
    {"midr_el1", .show = sys_show_midr},
});
static struct proc_children sys_cpu_regs_children = PROC_CHILDREN({
    {"identification", S_IFDIR, .children = &sys_cpu_identification_children},
});
#endif
static struct proc_children sys_cpu_n_children = PROC_CHILDREN({
#ifdef GUEST_ARM64
    {"regs", S_IFDIR, .children = &sys_cpu_regs_children},
#endif
    {"topology", S_IFDIR, .children = &sys_cpu_topology_children},
});
static void sys_cpu_n_getname(struct proc_entry *entry, char *buf) {
    sprintf(buf, "cpu%d", entry->fd);
}
static struct proc_dir_entry sys_cpu_n = {NULL, S_IFDIR, .getname = sys_cpu_n_getname, .children = &sys_cpu_n_children};
static struct proc_dir_entry sys_cpu_files[] = {
    {"kernel_max", .show = sys_show_kernel_max},
    {"offline", .show = sys_show_offline},
    {"online", .show = sys_show_cpu_list},
    {"possible", .show = sys_show_cpu_list},
    {"present", .show = sys_show_cpu_list},
};
#define SYS_CPU_FILES (sizeof(sys_cpu_files) / sizeof(sys_cpu_files[0]))
static bool sys_cpu_readdir(struct proc_entry *UNUSED(entry), unsigned long *index, struct proc_entry *next_entry) {
    if (*index < SYS_CPU_FILES)
        *next_entry = (struct proc_entry) {&sys_cpu_files[*index]};
    else if (*index < SYS_CPU_FILES + proc_cpu_count())
        *next_entry = (struct proc_entry) {&sys_cpu_n, .fd = *index - SYS_CPU_FILES};
    else
        return false;
    (*index)++;
    return true;
}

static struct proc_children sys_devices_system_children = PROC_CHILDREN({
    {"cpu", S_IFDIR, .readdir = sys_cpu_readdir},
});
static struct proc_children sys_devices_children = PROC_CHILDREN({
    {"system", S_IFDIR, .children = &sys_devices_system_children},
});
static struct proc_children sys_children = PROC_CHILDREN({
    {"devices", S_IFDIR, .children = &sys_devices_children},
});
struct proc_dir_entry sys_root = {NULL, S_IFDIR, .children = &sys_children};
