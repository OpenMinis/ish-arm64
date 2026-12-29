#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/notify.h"
#include "fs/path.h"
#include "fs/poll.h"
#include "fs/proc.h"
#include "kernel/calls.h"
#include "kernel/cgroup.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/mm.h"
#include "kernel/task.h"

// "cgroup2": a directory for each group, and in it the files that say what it
// uses and take what it may.

struct cgroup_file {
    const char *name;
    unsigned controller;    // the file is there if the group has it; 0: always
    bool not_root;          // the root has no such file
    void (*show)(struct cgroup *group, struct proc_data *buf);
    int (*write)(struct cgroup *group, char *text);
};

struct cgroup_open {
    struct cgroup *group;
    int file;
    struct proc_data text;
    // cgroup.events: it is in the group's list, and has changed since it was read
    struct fd *fd;
    struct list events;
    _Atomic bool changed;
};

static const struct fd_ops cgroupfs_fdops;
#define FOLDER (CGROUP_FILES - 1)   // the place of the directory itself in cgroup->files

static unsigned controllers(struct cgroup *group) {
    return group->parent != NULL ? group->parent->enabled : CGROUP_CONTROLLERS;
}

// ==== What the files say ====

static const char *const controller_names[] = {"cpu", "memory", "pids"};
static void show_controllers(struct proc_data *buf, unsigned which) {
    const char *space = "";
    for (int i = 0; i < 3; i++)
        if (which & 1u << i)
            proc_printf(buf, "%s%s", space, controller_names[i]), space = " ";
    if (which != 0)
        proc_printf(buf, "\n");
}
static void show_available(struct cgroup *group, struct proc_data *buf) { show_controllers(buf, controllers(group)); }
static void show_enabled(struct cgroup *group, struct proc_data *buf) { show_controllers(buf, group->enabled); }

static void show_number(struct proc_data *buf, long number) {
    if (number == CGROUP_MAX)
        proc_printf(buf, "max\n");
    else
        proc_printf(buf, "%ld\n", number);
}
#define SHOW_NUMBER(field) static void show_##field(struct cgroup *group, struct proc_data *buf) { show_number(buf, group->field); }
SHOW_NUMBER(max_depth)
SHOW_NUMBER(max_descendants)
SHOW_NUMBER(pids)
SHOW_NUMBER(pids_max)
SHOW_NUMBER(pids_peak)
SHOW_NUMBER(memory_min)
SHOW_NUMBER(memory_low)
SHOW_NUMBER(memory_high)
SHOW_NUMBER(memory_max)
SHOW_NUMBER(swap_max)
SHOW_NUMBER(cpu_weight)

static int by_number(const void *a, const void *b) {
    dword_t x = *(const dword_t *) a, y = *(const dword_t *) b;
    return x < y ? -1 : x > y;
}
// The root counts nobody: who is in no other one is in it.
static void show_tasks(struct cgroup *group, struct proc_data *buf, bool threads) {
    dword_t *ids = NULL;
    size_t count = 0, room = 0;
    lock(&pids_lock);
    for (dword_t id = 1; id <= MAX_PID; id++) {
        struct task *task = pid_get_task(id);
        if (task == NULL || task->exiting || (task->cgroup != NULL ? task->cgroup : &cgroup_root) != group)
            continue;
        if (count == room) {
            dword_t *more = realloc(ids, (room = room * 2 + 64) * sizeof(*ids));
            if (more == NULL)
                break;
            ids = more;
        }
        ids[count++] = pid_nr(threads ? task->pid : task->tgid);
    }
    unlock(&pids_lock);
    qsort(ids, count, sizeof(*ids), by_number);
    for (size_t i = 0; i < count; i++)
        if (i == 0 || ids[i] != ids[i - 1])
            proc_printf(buf, "%u\n", ids[i]);
    free(ids);
}
static void show_procs(struct cgroup *group, struct proc_data *buf) { show_tasks(group, buf, false); }
static void show_threads(struct cgroup *group, struct proc_data *buf) { show_tasks(group, buf, true); }

static void show_type(struct cgroup *UNUSED(group), struct proc_data *buf) { proc_printf(buf, "domain\n"); }
static void show_freeze(struct cgroup *group, struct proc_data *buf) { proc_printf(buf, "%d\n", group->freeze); }
static void show_events(struct cgroup *group, struct proc_data *buf) {
    lock(&cgroup_lock);
    bool populated = group->living != 0, frozen = cgroup_is_frozen(group);
    unlock(&cgroup_lock);
    proc_printf(buf, "populated %d\nfrozen %d\n", populated, frozen);
}
static int count_below(struct cgroup *group) {
    int count = 0;
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        count += 1 + count_below(child);
    return count;
}
static void show_stat(struct cgroup *group, struct proc_data *buf) {
    lock(&cgroup_lock);
    int count = count_below(group);
    unlock(&cgroup_lock);
    proc_printf(buf, "nr_descendants %d\nnr_dying_descendants 0\n", count);
}
static void show_pids_events(struct cgroup *group, struct proc_data *buf) { proc_printf(buf, "max %ld\n", group->pids_events); }

static void show_cpu_stat(struct cgroup *group, struct proc_data *buf) {
    uint64_t user = 0, system = 0;
    if (group == &cgroup_root) {
        struct rusage_ usage = rusage_of_all();
        user = (uint64_t) usage.utime.sec * 1000000 + usage.utime.usec;
        system = (uint64_t) usage.stime.sec * 1000000 + usage.stime.usec;
    } else {
        lock(&pids_lock);
        lock(&cgroup_lock);
        cgroup_cpu_usage(group, &user, &system);
        unlock(&cgroup_lock);
        unlock(&pids_lock);
    }
    proc_printf(buf, "usage_usec %llu\nuser_usec %llu\nsystem_usec %llu\n",
            (unsigned long long) (user + system), (unsigned long long) user, (unsigned long long) system);
    if (group != &cgroup_root && controllers(group) & CGROUP_CPU)
        proc_printf(buf, "nr_periods %llu\nnr_throttled %llu\nthrottled_usec %llu\nnr_bursts 0\nburst_usec 0\n",
                (unsigned long long) group->periods, (unsigned long long) group->periods_throttled, (unsigned long long) group->throttled_us);
}
static void show_cpu_max(struct cgroup *group, struct proc_data *buf) {
    if (group->cpu_quota == CGROUP_MAX)
        proc_printf(buf, "max %ld\n", group->cpu_period);
    else
        proc_printf(buf, "%ld %ld\n", group->cpu_quota, group->cpu_period);
}

static long long bytes_touched(struct cgroup *group) {
    return (long long) cgroup_touched(group) * PAGE_SIZE;
}
static void show_memory_current(struct cgroup *group, struct proc_data *buf) { proc_printf(buf, "%lld\n", bytes_touched(group)); }
static void show_memory_peak(struct cgroup *group, struct proc_data *buf) {
    bytes_touched(group);
    proc_printf(buf, "%lld\n", (long long) group->touched_peak * PAGE_SIZE);
}
static void show_memory_stat(struct cgroup *group, struct proc_data *buf) {
    long long anon = bytes_touched(group);
    proc_printf(buf, "anon %lld\nfile 0\nkernel 0\nkernel_stack 0\npagetables 0\nsock 0\nshmem 0\nfile_mapped 0\nfile_dirty 0\nfile_writeback 0\n"
            "inactive_anon %lld\nactive_anon 0\ninactive_file 0\nactive_file 0\nunevictable 0\nslab 0\npgfault 0\npgmajfault 0\n", anon, anon);
}
static void show_memory_events(struct cgroup *group, struct proc_data *buf) {
    proc_printf(buf, "low 0\nhigh 0\nmax %ld\noom %ld\noom_kill %ld\noom_group_kill %ld\n",
            group->events_max, group->events_oom, group->events_oom_kill, group->oom_group ? group->events_oom_kill : 0);
}
static void show_zero(struct cgroup *UNUSED(group), struct proc_data *buf) { proc_printf(buf, "0\n"); }
static void show_swap_events(struct cgroup *UNUSED(group), struct proc_data *buf) { proc_printf(buf, "high 0\nmax 0\nfail 0\n"); }
static void show_oom_group(struct cgroup *group, struct proc_data *buf) { proc_printf(buf, "%d\n", group->oom_group); }

// ==== What is written to them ====

// The next word of the text, NULL at its end.
static char *word(char **rest) {
    char *at = *rest + strspn(*rest, " \t\n");
    size_t len = strcspn(at, " \t\n");
    if (len == 0)
        return NULL;
    *rest = at + len;
    if (**rest != '\0')
        *(*rest)++ = '\0';
    return at;
}
static bool number(const char *text, long *n) {
    char *end;
    if (text == NULL || *text < '0' || *text > '9')
        return false;
    unsigned long long value = strtoull(text, &end, 10);
    *n = value >= LONG_MAX ? CGROUP_MAX - 1 : (long) value;
    return *end == '\0';
}
static int number_or_max(char *text, long *n) {
    char *first = word(&text);
    if (first == NULL || word(&text) != NULL)
        return _EINVAL;
    if (strcmp(first, "max") == 0)
        *n = CGROUP_MAX;
    else if (!number(first, n))
        return _EINVAL;
    return 0;
}
static int bytes_or_max(char *text, long *n) {
    char *first = word(&text), *end;
    if (first == NULL || word(&text) != NULL)
        return _EINVAL;
    if (strcmp(first, "max") == 0) {
        *n = CGROUP_MAX;
        return 0;
    }
    if (*first < '0' || *first > '9')
        return _EINVAL;
    unsigned long long value = strtoull(first, &end, 10);
    int shift = 0;
    switch (*end) {
        case 'k': case 'K': shift = 10; break;
        case 'm': case 'M': shift = 20; break;
        case 'g': case 'G': shift = 30; break;
        case 't': case 'T': shift = 40; break;
    }
    if (shift != 0)
        end++;
    if (*end != '\0')
        return _EINVAL;
    *n = value > (unsigned long long) LONG_MAX >> shift ? CGROUP_MAX : (long) (value << shift) & ~((long) PAGE_SIZE - 1);
    return 0;
}

static int write_max_depth(struct cgroup *group, char *text) { return number_or_max(text, &group->max_depth); }
static int write_max_descendants(struct cgroup *group, char *text) { return number_or_max(text, &group->max_descendants); }
static int write_pids_max(struct cgroup *group, char *text) { return number_or_max(text, &group->pids_max); }
static int write_memory_min(struct cgroup *group, char *text) { return bytes_or_max(text, &group->memory_min); }
static int write_memory_low(struct cgroup *group, char *text) { return bytes_or_max(text, &group->memory_low); }
static int write_memory_high(struct cgroup *group, char *text) { return bytes_or_max(text, &group->memory_high); }
static int write_swap_max(struct cgroup *group, char *text) { return bytes_or_max(text, &group->swap_max); }
static int write_memory_max(struct cgroup *group, char *text) {
    int err = bytes_or_max(text, &group->memory_max);
    if (err == 0) {
        lock(&cgroup_lock);
        cgroup_watch();
        unlock(&cgroup_lock);
    }
    return err;
}
static int write_oom_group(struct cgroup *group, char *text) {
    long on;
    if (!number(word(&text), &on) || on > 1)
        return _EINVAL;
    group->oom_group = on;
    return 0;
}
static int write_cpu_weight(struct cgroup *group, char *text) {
    long weight;
    if (!number(word(&text), &weight))
        return _EINVAL;
    if (weight < 1 || weight > 10000)
        return _ERANGE;
    group->cpu_weight = weight;
    return 0;
}
static int write_cpu_max(struct cgroup *group, char *text) {
    char *first = word(&text), *second = first != NULL ? word(&text) : NULL;
    long quota = CGROUP_MAX, period = group->cpu_period;
    if (first == NULL || (strcmp(first, "max") != 0 && !number(first, &quota)) || (second != NULL && !number(second, &period)) || word(&text) != NULL)
        return _EINVAL;
    if (period < 1000 || period > 1000000 || quota < 1000)
        return _EINVAL;
    cgroup_limit_cpu(group, quota, period);
    return 0;
}
static int write_freeze(struct cgroup *group, char *text) {
    long on;
    if (!number(word(&text), &on) || on > 1)
        return _EINVAL;
    lock(&cgroup_lock);
    cgroup_freeze(group, on);
    unlock(&cgroup_lock);
    return 0;
}
static int write_kill(struct cgroup *group, char *text) {
    long on;
    if (!number(word(&text), &on) || on != 1)
        return _ERANGE;
    cgroup_kill(group);
    return 0;
}
static int write_type(struct cgroup *UNUSED(group), char *text) {
    char *type = word(&text);
    return type != NULL && strcmp(type, "threaded") == 0 ? _EOPNOTSUPP : _EINVAL;
}

static int write_enabled(struct cgroup *group, char *text) {
    unsigned on = 0, off = 0;
    for (char *each; (each = word(&text)) != NULL;) {
        unsigned which = 0;
        for (int i = 0; i < 3; i++)
            if (strcmp(each + 1, controller_names[i]) == 0)
                which = 1u << i;
        if (which == 0 || (*each != '+' && *each != '-'))
            return _EINVAL;
        *(*each == '+' ? &on : &off) |= which;
        *(*each == '+' ? &off : &on) &= ~which;
    }
    int err = 0;
    lock(&cgroup_lock);
    on &= ~group->enabled;
    if (on & ~controllers(group))
        err = _ENOENT;
    else if (on != 0 && group != &cgroup_root && !list_empty(&group->members) && (on & CGROUP_MEMORY || !cgroup_may_mix(group)))
        err = _EBUSY;       // it has processes of its own
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        if (child->enabled & off)
            err = _EBUSY;
    if (err == 0)
        group->enabled = (group->enabled | on) & ~off;
    unlock(&cgroup_lock);
    return err;
}

static void file_stat(struct cgroup *group, int file, struct statbuf *stat);
static int procs_file(void);

// Who moves a process has to have the right to do that where both groups are
// below, too: so nobody takes one out of what was given to somebody else.
static int may_move(struct cgroup *from, struct cgroup *to) {
    struct cgroup *common = from;
    while (!cgroup_is_in(to, common))
        common = common->parent;
    struct statbuf stat;
    file_stat(common, procs_file(), &stat);
    return access_check(&stat, AC_W);
}

static int write_tasks(struct cgroup *group, char *text, bool thread) {
    long nr;
    if (!number(word(&text), &nr))
        return _EINVAL;
    struct mm *mm = NULL;
    lock(&pids_lock);
    struct task *task = nr == 0 ? current : pid_get_task(pid_from(nr));
    int err = task == NULL || task->exiting ? _ESRCH : 0;
    if (err == 0) {
        struct cgroup *from = task->cgroup != NULL ? task->cgroup : &cgroup_root;
        if (thread)
            err = from == group ? 0 : _EOPNOTSUPP;      // a process is in one group
        else if (from != group && (err = may_move(from, group)) == 0)
            err = cgroup_attach(task->group, group, &mm);
    }
    unlock(&pids_lock);
    if (mm != NULL)
        cgroup_mem_move(mm, group);
    return err;
}
static int write_procs(struct cgroup *group, char *text) { return write_tasks(group, text, false); }
static int write_threads(struct cgroup *group, char *text) { return write_tasks(group, text, true); }

struct cgroup *cgroup_of_fd(fd_t f) {
    struct fd *fd = f_get_retained(f);
    if (fd == NULL)
        return ERR_PTR(_EBADF);
    struct cgroup_open *open = fd->ops == &cgroupfs_fdops ? fd->fs_data : NULL;
    struct cgroup *group = ERR_PTR(_EBADF);
    if (open != NULL && open->file == FOLDER) {
        struct cgroup *from = cgroup_of(current);
        struct statbuf stat;
        file_stat(open->group, procs_file(), &stat);
        int err = open->group->dead ? _ENOENT : access_check(&stat, AC_W);
        if (err == 0)
            err = may_move(from, open->group);
        cgroup_release(from);
        group = err < 0 ? ERR_PTR(err) : cgroup_retain(open->group);
    }
    fd_close(fd);
    return group;
}

static const struct cgroup_file files[] = {
    {"cgroup.controllers", 0, false, show_available, NULL},
    {"cgroup.events", 0, true, show_events, NULL},
    {"cgroup.freeze", 0, true, show_freeze, write_freeze},
    {"cgroup.kill", 0, true, NULL, write_kill},
    {"cgroup.max.depth", 0, false, show_max_depth, write_max_depth},
    {"cgroup.max.descendants", 0, false, show_max_descendants, write_max_descendants},
    {"cgroup.procs", 0, false, show_procs, write_procs},
    {"cgroup.stat", 0, false, show_stat, NULL},
    {"cgroup.subtree_control", 0, false, show_enabled, write_enabled},
    {"cgroup.threads", 0, false, show_threads, write_threads},
    {"cgroup.type", 0, true, show_type, write_type},
    {"cpu.max", CGROUP_CPU, true, show_cpu_max, write_cpu_max},
    {"cpu.stat", 0, false, show_cpu_stat, NULL},
    {"cpu.weight", CGROUP_CPU, true, show_cpu_weight, write_cpu_weight},
    {"memory.current", CGROUP_MEMORY, true, show_memory_current, NULL},
    {"memory.events", CGROUP_MEMORY, true, show_memory_events, NULL},
    {"memory.events.local", CGROUP_MEMORY, true, show_memory_events, NULL},
    {"memory.high", CGROUP_MEMORY, true, show_memory_high, write_memory_high},
    {"memory.low", CGROUP_MEMORY, true, show_memory_low, write_memory_low},
    {"memory.max", CGROUP_MEMORY, true, show_memory_max, write_memory_max},
    {"memory.min", CGROUP_MEMORY, true, show_memory_min, write_memory_min},
    {"memory.oom.group", CGROUP_MEMORY, true, show_oom_group, write_oom_group},
    {"memory.peak", CGROUP_MEMORY, true, show_memory_peak, NULL},
    {"memory.stat", CGROUP_MEMORY, true, show_memory_stat, NULL},
    {"memory.swap.current", CGROUP_MEMORY, true, show_zero, NULL},
    {"memory.swap.events", CGROUP_MEMORY, true, show_swap_events, NULL},
    {"memory.swap.max", CGROUP_MEMORY, true, show_swap_max, write_swap_max},
    {"pids.current", CGROUP_PIDS, true, show_pids, NULL},
    {"pids.events", CGROUP_PIDS, true, show_pids_events, NULL},
    {"pids.max", CGROUP_PIDS, true, show_pids_max, write_pids_max},
    {"pids.peak", CGROUP_PIDS, true, show_pids_peak, NULL},
};
#define FILES ((int) (sizeof(files) / sizeof(files[0])))
_Static_assert(sizeof(files) / sizeof(files[0]) < CGROUP_FILES, "CGROUP_FILES");
#define EVENTS 1

static int procs_file(void) {
    return 6;
}

static bool has_file(struct cgroup *group, int file) {
    if (group == &cgroup_root && files[file].not_root)
        return false;
    return files[file].controller == 0 || controllers(group) & files[file].controller;
}

// ==== The file system ====

// A path in the mount: the group, retained, and which file of it, or FOLDER.
static int look_up(struct mount *mount, const char *path, struct cgroup **found, int *file) {
    struct cgroup *group = mount->data;
    *file = FOLDER;
    char name[MAX_NAME + 1];
    int err = 0;
    lock(&cgroup_lock);
    while (err == 0 && path_next_component(&path, name, &err)) {
        if (*file != FOLDER) {
            err = _ENOTDIR;
            break;
        }
        struct cgroup *child, *next = NULL;
        list_for_each_entry(&group->children, child, siblings)
            if (strcmp(child->name, name) == 0)
                next = child;
        if (next != NULL) {
            group = next;
            continue;
        }
        err = _ENOENT;
        for (int i = 0; i < FILES; i++) {
            if (strcmp(files[i].name, name) == 0 && has_file(group, i)) {
                *file = i;
                err = 0;
            }
        }
    }
    if (err == 0)
        *found = cgroup_retain(group);
    unlock(&cgroup_lock);
    return err;
}

static void file_stat(struct cgroup *group, int file, struct statbuf *stat) {
    mode_t_ mode = file == FOLDER ? S_IFDIR | 0755 : S_IFREG | (files[file].show != NULL ? 0444 : 0) | (files[file].write != NULL ? 0200 : 0);
    if (group->files[file].mode != 0)
        mode = (mode & S_IFMT) | (group->files[file].mode & 07777);
    *stat = (struct statbuf) {
        .dev = dev_make(0, 5), .inode = group->id * CGROUP_FILES + file, .mode = mode, .blksize = 4096,
        .nlink = file == FOLDER ? 2 : 1, .uid = group->files[file].uid, .gid = group->files[file].gid,
    };
}


static int cgroupfs_mount(struct mount *mount) {
    mount->data = cgroup_retain(cgroup_current_root());
    return 0;
}
static int cgroupfs_umount(struct mount *mount) {
    cgroup_release(mount->data);
    return 0;
}

static struct fd *cgroupfs_open(struct mount *mount, const char *path, int flags, int UNUSED(mode)) {
    struct cgroup *group;
    int file, err = look_up(mount, path, &group, &file);
    if (err == _ENOENT && flags & O_CREAT_)
        err = _EACCES;
    if (err < 0)
        return ERR_PTR(err);
    if (flags & O_CREAT_ && flags & O_EXCL_) {
        cgroup_release(group);
        return ERR_PTR(_EEXIST);
    }
    struct cgroup_open *open = calloc(1, sizeof(*open));
    struct fd *fd = open != NULL ? fd_create(&cgroupfs_fdops) : NULL;
    if (fd == NULL) {
        free(open);
        cgroup_release(group);
        return ERR_PTR(_ENOMEM);
    }
    open->group = group;
    open->file = file;
    open->fd = fd;
    fd->fs_data = open;
    if (file == EVENTS) {
        lock(&cgroup_lock);
        list_add(&group->events_fds, &open->events);
        unlock(&cgroup_lock);
    }
    return fd;
}
static int cgroupfs_close(struct fd *fd) {
    struct cgroup_open *open = fd->fs_data;
    if (open->file == EVENTS) {
        lock(&cgroup_lock);
        list_remove(&open->events);
        unlock(&cgroup_lock);
    }
    cgroup_release(open->group);
    free(open->text.data);
    free(open);
    return 0;
}

static int cgroupfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct cgroup *group;
    int file, err = look_up(mount, path, &group, &file);
    if (err < 0)
        return err;
    file_stat(group, file, stat);
    cgroup_release(group);
    return 0;
}
static int cgroupfs_fstat(struct fd *fd, struct statbuf *stat) {
    struct cgroup_open *open = fd->fs_data;
    file_stat(open->group, open->file, stat);
    return 0;
}

static int set_attr(struct cgroup *group, int file, struct attr attr) {
    switch (attr.type) {
        case attr_uid: group->files[file].uid = attr.uid; break;
        case attr_gid: group->files[file].gid = attr.gid; break;
        case attr_mode: group->files[file].mode = (attr.mode & 07777) | S_IFREG; break;
        case attr_size: break;      // "echo x > file"
    }
    return 0;
}
static int cgroupfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct cgroup *group;
    int file, err = look_up(mount, path, &group, &file);
    if (err < 0)
        return err;
    err = set_attr(group, file, attr);
    cgroup_release(group);
    return err;
}
static int cgroupfs_fsetattr(struct fd *fd, struct attr attr) {
    struct cgroup_open *open = fd->fs_data;
    return set_attr(open->group, open->file, attr);
}

// The group a path would be in, retained, and its name there.
static int folder_of(struct mount *mount, const char *path, struct cgroup **group, const char **name) {
    char folder[MAX_PATH];
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return _EEXIST;
    memcpy(folder, path, slash - path);
    folder[slash - path] = '\0';
    *name = slash + 1;
    int file, err = look_up(mount, folder, group, &file);
    if (err == 0 && file != FOLDER) {
        cgroup_release(*group);
        err = _ENOTDIR;
    }
    return err;
}

static int cgroupfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct cgroup *there, *parent, *made;
    const char *name;
    int file, err = look_up(mount, path, &there, &file);
    if (err == 0) {
        cgroup_release(there);
        return _EEXIST;
    }
    err = folder_of(mount, path, &parent, &name);
    if (err < 0)
        return err;
    if (strchr(name, '\n') != NULL)
        err = _EINVAL;
    lock(&cgroup_lock);
    if (err == 0)
        err = cgroup_make(parent, name, &made);
    if (err == 0) {
        // who made it has the say in it
        for (int i = 0; i < CGROUP_FILES; i++) {
            made->files[i].uid = current->euid;
            made->files[i].gid = current->egid;
        }
        made->files[FOLDER].mode = (mode & 07777) | S_IFREG;
    }
    unlock(&cgroup_lock);
    cgroup_release(parent);
    return err;
}
static int cgroupfs_rmdir(struct mount *mount, const char *path) {
    struct cgroup *group;
    int file, err = look_up(mount, path, &group, &file);
    if (err < 0)
        return err;
    lock(&cgroup_lock);
    err = file != FOLDER ? _ENOTDIR : group == mount->data ? _EBUSY : cgroup_remove(group);
    unlock(&cgroup_lock);
    cgroup_release(group);
    return err;
}

static int cgroupfs_getpath(struct fd *fd, char *buf) {
    struct cgroup_open *open = fd->fs_data;
    int err = cgroup_path(open->group, fd->mount->data, buf, MAX_PATH);
    if (err < 0)
        return err;
    size_t len = strcmp(buf, "/") == 0 ? 0 : strlen(buf);
    buf[len] = '\0';
    if (open->file != FOLDER && len + strlen(files[open->file].name) + 2 > MAX_PATH)
        return _ENAMETOOLONG;
    if (open->file != FOLDER)
        sprintf(buf + len, "/%s", files[open->file].name);
    return 0;
}

static ssize_t cgroupfs_pread(struct fd *fd, void *buf, size_t size, off_t off) {
    struct cgroup_open *open = fd->fs_data;
    if (open->file == FOLDER)
        return _EISDIR;
    if (files[open->file].show == NULL)
        return _EINVAL;
    lock(&fd->lock);
    if (off == 0 || open->text.data == NULL) {
        // (gone: an open file of a group that was removed)
        if (open->group->dead) {
            unlock(&fd->lock);
            return _ENODEV;
        }
        open->text.size = 0;
        open->changed = false;
        files[open->file].show(open->group, &open->text);
    }
    size_t left = (size_t) off < open->text.size ? open->text.size - off : 0;
    if (size > left)
        size = left;
    if (size != 0)
        memcpy(buf, open->text.data + off, size);
    unlock(&fd->lock);
    return size;
}
static ssize_t cgroupfs_read(struct fd *fd, void *buf, size_t size) {
    ssize_t res = cgroupfs_pread(fd, buf, size, fd->offset);
    if (res > 0)
        fd->offset += res;
    return res;
}
static ssize_t cgroupfs_pwrite(struct fd *fd, const void *buf, size_t size, off_t UNUSED(off)) {
    struct cgroup_open *open = fd->fs_data;
    char text[512];
    if (open->file == FOLDER || files[open->file].write == NULL)
        return _EINVAL;
    if (size >= sizeof(text))
        return _E2BIG;
    if (open->group->dead)
        return _ENODEV;
    memcpy(text, buf, size);
    text[size] = '\0';
    int err = files[open->file].write(open->group, text);
    return err < 0 ? err : (ssize_t) size;
}
static ssize_t cgroupfs_write(struct fd *fd, const void *buf, size_t size) {
    return cgroupfs_pwrite(fd, buf, size, 0);
}

static int cgroupfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct cgroup_open *open = fd->fs_data;
    if (open->file != FOLDER)
        return _ENOTDIR;
    struct cgroup *group = open->group;
    struct statbuf stat;
    lock(&cgroup_lock);
    int res = 0;
    if (fd->offset < 2) {
        file_stat(fd->offset == 1 && group->parent != NULL ? group->parent : group, FOLDER, &stat);
        strcpy(entry->name, fd->offset == 0 ? "." : "..");
        res = 1;
    }
    while (res == 0 && fd->offset - 2 < (unsigned) FILES) {
        int file = fd->offset - 2;
        if (has_file(group, file) && !group->dead) {
            file_stat(group, file, &stat);
            strcpy(entry->name, files[file].name);
            res = 1;
            break;
        }
        fd->offset++;
    }
    if (res == 0) {
        unsigned long at = fd->offset - 2 - FILES;
        struct cgroup *child;
        list_for_each_entry(&group->children, child, siblings) {
            if (at-- != 0)
                continue;
            file_stat(child, FOLDER, &stat);
            snprintf(entry->name, sizeof(entry->name), "%s", child->name);
            res = 1;
            break;
        }
    }
    unlock(&cgroup_lock);
    if (res == 1) {
        entry->inode = stat.inode;
        fd->offset++;
    }
    return res;
}

static off_t_ cgroupfs_lseek(struct fd *fd, off_t_ off, int whence) {
    struct cgroup_open *open = fd->fs_data;
    int err = generic_seek(fd, off, whence, open->text.size);
    return err < 0 ? err : (off_t_) fd->offset;
}

static int cgroupfs_poll(struct fd *fd) {
    struct cgroup_open *open = fd->fs_data;
    return POLL_READ | POLL_WRITE | (open->changed ? POLL_PRI | POLL_ERR : 0);
}

// For who waits with poll(), and for who has it watched by inotify wherever it
// is mounted.
struct event_path { struct cgroup *group; };
static void event_at(struct vfsmount *place, void *arg) {
    struct event_path *event = arg;
    char path[MAX_PATH], full[MAX_PATH];
    if (!cgroup_is_in(event->group, place->mount->data) || place->ns == NULL ||
            cgroup_path(event->group, place->mount->data, path, sizeof(path)) < 0 || strncmp(path, place->root, strlen(place->root)) != 0)
        return;
    const char *rest = path + strlen(place->root);
    if (snprintf(full, sizeof(full), "%s%s/%s", place->point, strcmp(rest, "/") == 0 ? "" : rest, files[EVENTS].name) < (int) sizeof(full))
        inotify_path_event_in(place->ns->ns.number, full, IN_MODIFY_);
}
void cgroup_events_changed(struct cgroup *group) {
    struct cgroup_open *open;
    list_for_each_entry(&group->events_fds, open, events) {
        open->changed = true;
        poll_wakeup_later(open->fd, POLL_PRI | POLL_ERR);
    }
    if (inotify_active())
        mounts_of(&cgroupfs, event_at, &(struct event_path) {group});
}

const struct fs_ops cgroupfs = {
    .name = "cgroup2", .magic = 0x63677270,
    .anybody = true,
    .mount = cgroupfs_mount,
    .umount = cgroupfs_umount,
    .open = cgroupfs_open,
    .close = cgroupfs_close,
    .stat = cgroupfs_stat,
    .fstat = cgroupfs_fstat,
    .setattr = cgroupfs_setattr,
    .fsetattr = cgroupfs_fsetattr,
    .mkdir = cgroupfs_mkdir,
    .rmdir = cgroupfs_rmdir,
    .getpath = cgroupfs_getpath,
};
static const struct fd_ops cgroupfs_fdops = {
    .read = cgroupfs_read,
    .pread = cgroupfs_pread,
    .write = cgroupfs_write,
    .pwrite = cgroupfs_pwrite,
    .lseek = cgroupfs_lseek,
    .readdir = cgroupfs_readdir,
    .poll = cgroupfs_poll,
};
