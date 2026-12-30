#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "kernel/cgroup.h"
#include "kernel/clone.h"
#include "kernel/memory.h"
#include "kernel/mm.h"
#include "kernel/resource.h"
#include "kernel/signal.h"
#if ISH_HVF
#include "kernel/hvf.h"
#endif
#include "kernel/task.h"

struct cgroup cgroup_root = {
    .refs = 1, .id = 1, .name = "",
    .children = LIST_INITIALIZER(cgroup_root.children),
    .members = LIST_INITIALIZER(cgroup_root.members),
    .events_fds = LIST_INITIALIZER(cgroup_root.events_fds),
    .max_depth = CGROUP_MAX, .max_descendants = CGROUP_MAX,
    .pids_max = CGROUP_MAX, .memory_max = CGROUP_MAX, .memory_high = CGROUP_MAX, .swap_max = CGROUP_MAX,
    .cpu_weight = 100, .cpu_quota = CGROUP_MAX, .cpu_period = 100000,
};
lock_t cgroup_lock = LOCK_INITIALIZER;
// Whoever is not to run waits for this one.
static cond_t cgroup_goes_on;
static cond_t watch_cond;

struct cgroup *cgroup_retain(struct cgroup *group) {
    if (group == NULL)
        group = &cgroup_root;
    group->refs++;
    return group;
}
void cgroup_release(struct cgroup *group) {
    while (group != NULL && group != &cgroup_root && --group->refs == 0) {
        struct cgroup *parent = group->parent;
        free(group->name);
        free(group);
        group = parent;
    }
}

bool cgroup_is_in(struct cgroup *group, struct cgroup *outer) {
    while (group != NULL && group != outer)
        group = group->parent;
    return group != NULL;
}

struct cgroup *cgroup_of(struct task *task) {
    lock(&cgroup_lock);
    struct cgroup *group = cgroup_retain(task->cgroup);
    unlock(&cgroup_lock);
    return group;
}

static uint64_t now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

// ==== The tree ====

int cgroup_make(struct cgroup *parent, const char *name, struct cgroup **made) {
    if (parent->dead)
        return _ENOENT;
    long depth = 1;
    for (struct cgroup *up = parent; up != NULL; up = up->parent, depth++) {
        if (depth > up->max_depth)
            return _EAGAIN;
        if (up->max_descendants != CGROUP_MAX) {
            long count = 0;
            struct cgroup *at = up;     // all below it
            for (;;) {
                if (!list_empty(&at->children)) {
                    at = list_first_entry(&at->children, struct cgroup, siblings);
                } else {
                    while (at != up && at->siblings.next == &at->parent->children)
                        at = at->parent;
                    if (at == up)
                        break;
                    at = list_entry(at->siblings.next, struct cgroup, siblings);
                }
                count++;
            }
            if (count >= up->max_descendants)
                return _EAGAIN;
        }
    }
    struct cgroup *group = calloc(1, sizeof(*group));
    if (group == NULL || (group->name = strdup(name)) == NULL) {
        free(group);
        return _ENOMEM;
    }
    static uint64_t last_id = 1;
    if (last_id == 1) {     // nobody can wait before there is one
        cond_init(&cgroup_goes_on);
        cond_init(&watch_cond);
    }
    group->refs = 1;        // the tree's
    group->id = ++last_id;
    group->parent = cgroup_retain(parent);
    group->level = parent->level + 1;
    list_init(&group->children);
    list_init(&group->members);
    list_init(&group->events_fds);
    group->max_depth = group->max_descendants = CGROUP_MAX;
    group->pids_max = CGROUP_MAX;
    group->memory_high = group->memory_max = group->swap_max = CGROUP_MAX;
    group->cpu_weight = 100;
    group->cpu_quota = CGROUP_MAX;
    group->cpu_period = 100000;
    list_add_tail(&parent->children, &group->siblings);
    *made = group;
    return 0;
}

int cgroup_remove(struct cgroup *group) {
    if (group == &cgroup_root || !list_empty(&group->children) || !list_empty(&group->members))
        return _EBUSY;
    if (group->dead)
        return _ENOENT;
    group->dead = true;
    list_remove(&group->siblings);
    cgroup_release(group);
    return 0;
}

int cgroup_path(struct cgroup *group, struct cgroup *root, char *buf, size_t size) {
    // up from the root of the namespace to where both are below
    struct cgroup *common = root;
    size_t len = 0;
    while (!cgroup_is_in(group, common)) {
        if (len + 4 > size)
            return _ENAMETOOLONG;
        memcpy(buf + len, "/..", 3);
        len += 3;
        common = common->parent;
    }
    size_t rest = 0;
    for (struct cgroup *at = group; at != common; at = at->parent)
        rest += strlen(at->name) + 1;
    if (len + rest + 2 > size)
        return _ENAMETOOLONG;
    if (len + rest == 0)
        buf[len++] = '/';
    size_t end = len + rest;
    buf[end] = '\0';
    for (struct cgroup *at = group; at != common; at = at->parent) {
        size_t n = strlen(at->name);
        end -= n + 1;
        buf[end] = '/';
        memcpy(buf + end + 1, at->name, n);
    }
    return 0;
}

static void call_in(struct cgroup *group);
// Whether there is a group at all that is to stand still.
static _Atomic bool any_pause;
static bool must_pause(struct cgroup *group) {
    for (; group != NULL; group = group->parent)
        if (group->freeze || group->throttled)
            return true;
    return false;
}

// ==== Events ====

static bool is_populated(struct cgroup *group) {
    return group->living != 0;
}

// Whether every task has stopped, or waits in the kernel, where it stays.
bool cgroup_is_frozen(struct cgroup *group) {
    bool freeze = false;
    for (struct cgroup *up = group; up != NULL; up = up->parent)
        freeze = freeze || up->freeze;
    if (!freeze)
        return false;
    struct cgroup *at = group;
    for (;;) {
        struct task *task;
        list_for_each_entry(&at->members, task, cgroup_members)
            if (!task->cgroup_paused && !(task->cgroup_still && task->in_kernel))
                return false;
        if (!list_empty(&at->children)) {
            at = list_first_entry(&at->children, struct cgroup, siblings);
            continue;
        }
        while (at != group && at->siblings.next == &at->parent->children)
            at = at->parent;
        if (at == group)
            return true;
        at = list_entry(at->siblings.next, struct cgroup, siblings);
    }
}

// It and those around it: does cgroup.events say something else by now?
static void look_at_events(struct cgroup *group) {
    for (; group != NULL && group != &cgroup_root; group = group->parent) {
        bool populated = is_populated(group), frozen = cgroup_is_frozen(group);
        if (populated == group->was_populated && frozen == group->was_frozen)
            continue;
        group->was_populated = populated;
        group->was_frozen = frozen;
        cgroup_events_changed(group);
    }
}


static void task_times(struct task *task, uint64_t *user, uint64_t *system) {
    struct rusage_ usage = rusage_of(task);
    *user = (uint64_t) usage.utime.sec * 1000000 + usage.utime.usec;
    *system = (uint64_t) usage.stime.sec * 1000000 + usage.stime.usec;
}

// Who is in the kernel stays there or stands still when it comes out: nothing is
// to be seen of it any more once it has nothing left to do.
static void look_at_freeze(struct cgroup *group, bool begins) {
    struct task *task;
    list_for_each_entry(&group->members, task, cgroup_members) {
        uint64_t user, system;
        task_times(task, &user, &system);
        task->cgroup_still = !begins && task->in_kernel && task->cgroup_looked == user + system;
        task->cgroup_looked = user + system;
    }
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        look_at_freeze(child, begins);
    look_at_events(group);
}

// ==== Tasks ====

static int may_have(struct cgroup *group) {
    if (group->dead)
        return _ENODEV;
    if (group != &cgroup_root && group->enabled != 0 && !cgroup_may_mix(group))
        return _EBUSY;      // its processes are in its children
    return 0;
}

static void add_tasks(struct cgroup *group, long living, long pids) {
    for (struct cgroup *up = group; up != NULL && up != &cgroup_root; up = up->parent) {
        up->living += living;
        up->pids += pids;
        if (up->pids > up->pids_peak)
            up->pids_peak = up->pids;
    }
}

// What it has used since it is in its group goes to that.
static void settle_time(struct task *task) {
    uint64_t user, system;
    task_times(task, &user, &system);
    for (struct cgroup *up = task->cgroup; up != NULL && up != &cgroup_root; up = up->parent) {
        up->cpu_user += user - task->cgroup_user;
        up->cpu_system += system - task->cgroup_system;
    }
    task->cgroup_user = user;
    task->cgroup_system = system;
}

int cgroup_fork(struct task *task, struct cgroup *into) {
    // (copied from the parent's, without a reference)
    task->cgroup = NULL;
    task->cgroup_paused = false;
    task->cgroup_user = task->cgroup_system = 0;
    if (current == NULL || (current->cgroup == NULL && into == NULL))
        return 0;
    int err = 0;
    lock(&cgroup_lock);
    struct cgroup *group = into != NULL ? into : current->cgroup;
    if (into != NULL)
        err = may_have(into);
    if (group != NULL && group != &cgroup_root && err == 0) {
        for (struct cgroup *up = group; up != NULL && up != &cgroup_root && err == 0; up = up->parent) {
            if (up->pids >= up->pids_max) {
                up->pids_events++;
                err = _EAGAIN;
            }
        }
        if (err == 0) {
            task->cgroup = cgroup_retain(group);
            list_add_tail(&group->members, &task->cgroup_members);
            add_tasks(group, 1, 1);
            look_at_events(group);
        }
    }
    unlock(&cgroup_lock);
    return err;
}

void cgroup_exit(struct task *task) {
    if (task->cgroup == NULL)
        return;
    lock(&cgroup_lock);
    if (!list_null(&task->cgroup_members)) {
        settle_time(task);
        list_remove(&task->cgroup_members);
        memset(&task->cgroup_members, 0, sizeof(task->cgroup_members));
        add_tasks(task->cgroup, -1, 0);
        look_at_events(task->cgroup);
    }
    unlock(&cgroup_lock);
}

void cgroup_forget(struct task *task) {
    if (task->cgroup == NULL)
        return;
    lock(&cgroup_lock);
    struct cgroup *group = task->cgroup;
    bool living = !list_null(&task->cgroup_members);    // it never began
    if (living)
        list_remove(&task->cgroup_members);
    add_tasks(group, living ? -1 : 0, -1);
    if (living)
        look_at_events(group);
    task->cgroup = NULL;
    unlock(&cgroup_lock);
    cgroup_release(group);
}

// Processes are where nothing is below, or they would compete with groups for
// memory. For processes and time that is no matter, as long as nobody is below.
bool cgroup_may_mix(struct cgroup *group) {
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        if (child->living != 0)
            return false;
    return !(group->enabled & CGROUP_MEMORY);
}

// The whole process, with what it has mapped. As on Linux nobody looks at the
// limits: they are for what comes.
int cgroup_attach(struct tgroup *process, struct cgroup *to, struct mm **moved) {
    struct mm *mm = NULL;
    struct task *task;
    lock(&cgroup_lock);
    int err = may_have(to);
    list_for_each_entry(&process->threads, task, group_links) {
        struct cgroup *from = task->cgroup != NULL ? task->cgroup : &cgroup_root;
        if (err < 0 || from == to || task->exiting)
            continue;
        settle_time(task);
        if (from != &cgroup_root) {
            list_remove(&task->cgroup_members);
            memset(&task->cgroup_members, 0, sizeof(task->cgroup_members));
            add_tasks(from, -1, -1);
        }
        task->cgroup = NULL;
        if (to != &cgroup_root) {
            task->cgroup = cgroup_retain(to);
            list_add_tail(&to->members, &task->cgroup_members);
            add_tasks(to, 1, 1);
            task->cgroup_still = false;
            if (must_pause(to)) {
                call_in(to);
                cgroup_watch();
            }
        }
        look_at_events(from);
        look_at_events(to);
        if (from != &cgroup_root)
            cgroup_release(from);
        if (mm == NULL) {
            lock(&task->general_lock);
            if ((mm = task->mm) != NULL)
                mm_retain(mm);
            unlock(&task->general_lock);
        }
    }
    // Who waited in a frozen one may go on now.
    notify(&cgroup_goes_on);
    unlock(&cgroup_lock);
    *moved = mm;
    return err;
}

void cgroup_mem_move(struct mm *mm, struct cgroup *to) {
    write_wrlock(&mm->mem.lock);
    long pages = mm->mem.charged;
    cgroup_mem_charge(&mm->mem, -pages);
    cgroup_release(mm->mem.cgroup);
    mm->mem.cgroup = to != &cgroup_root ? cgroup_retain(to) : NULL;
    cgroup_mem_charge(&mm->mem, pages);
    write_wrunlock(&mm->mem.lock);
    mm_release(mm);
}

// ==== Standing still ====

bool cgroup_is_paused(void) {
    if (!any_pause)
        return false;
    lock(&cgroup_lock);
    bool paused = current->cgroup != NULL && must_pause(current->cgroup);
    unlock(&cgroup_lock);
    return paused;
}

static bool is_killed(void) {
    return current->group->doing_group_exit || sigset_has(current->pending, SIGKILL_);
}

void cgroup_pause(void) {
    lock(&cgroup_lock);
    current->cgroup_paused = true;
    if (current->cgroup != NULL && must_pause(current->cgroup))
        look_at_events(current->cgroup);
    while (current->cgroup != NULL && must_pause(current->cgroup) && !is_killed()) {
        // (a signal wakes it, too)
        struct timespec look = {1, 0};
        wait_for_ignore_signals(&cgroup_goes_on, &cgroup_lock, &look);
    }
    current->cgroup_paused = false;
    unlock(&cgroup_lock);
}

// Out of the program and into cgroup_pause() with all of them.
static void call_in(struct cgroup *group) {
    struct task *task;
    list_for_each_entry(&group->members, task, cgroup_members) {
        cpu_poke(&task->cpu);
#if ISH_HVF
        hvf_kick(task);
#endif
    }
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        call_in(child);
}

void cgroup_freeze(struct cgroup *group, bool on) {
    group->freeze = on;
    if (on) {
        any_pause = true;
        call_in(group);
    }
    look_at_freeze(group, true);
    cgroup_watch();
}

// (Signals go without cgroup_lock: who stands still waits with that.)
static void all_processes(struct cgroup *group, struct tgroup ***all, size_t *count, size_t *room) {
    struct task *task;
    list_for_each_entry(&group->members, task, cgroup_members) {
        if (*count == *room) {
            struct tgroup **more = realloc(*all, (*room * 2 + 64) * sizeof(**all));
            if (more == NULL)
                return;
            *all = more;
            *room = *room * 2 + 64;
        }
        if (*count == 0 || (*all)[*count - 1] != task->group)
            (*all)[(*count)++] = task->group;
    }
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        all_processes(child, all, count, room);
}
void cgroup_kill(struct cgroup *group) {
    struct tgroup **all = NULL;
    size_t count = 0, room = 0;
    lock(&pids_lock);
    lock(&cgroup_lock);
    all_processes(group, &all, &count, &room);
    unlock(&cgroup_lock);
    for (size_t i = 0; i < count; i++)
        if (!list_empty(&all[i]->threads))
            send_process_signal_locked(all[i], SIGKILL_, SIGINFO_NIL);
    unlock(&pids_lock);
    free(all);
}

// ==== Memory ====
//
// What a process maps is counted as it is mapped, which costs nothing much; but
// what counts is what it has touched. That is looked at when somebody asks, and
// for a group with a limit once more is mapped than that.

void cgroup_mem_begin(struct mem *mem, struct mem *of) {
    static _Atomic uint64_t last_family;
    mem->charged = 0;
    mem->family = of != NULL ? of->family : ++last_family;
    mem->cgroup = NULL;
    if (current != NULL && current->cgroup != NULL)
        mem->cgroup = cgroup_of(current);
    if (mem->cgroup == &cgroup_root)
        mem->cgroup = NULL;
}

void cgroup_mem_end(struct mem *mem) {
    struct cgroup *group = mem->cgroup;
    if (group == NULL)
        return;
    cgroup_mem_charge(mem, -mem->charged);
    mem->cgroup = NULL;
    cgroup_release(group);
}

void cgroup_mem_charge(struct mem *mem, long pages) {
    mem->charged += pages;
    for (struct cgroup *up = mem->cgroup; up != NULL; up = up->parent)
        up->mapped += pages;
}

// What is in memory of a group, process by process. A page that several have since
// a fork() counts for the first of them alone.
struct user_of_memory { struct mm *mm; pid_t_ pid; long touched; int oom_score_adj; };
struct look { struct user_of_memory *users; size_t count, room; };

static void collect(struct cgroup *group, struct look *look) {
    struct task *task;
    list_for_each_entry(&group->members, task, cgroup_members) {
        lock(&task->general_lock);
        struct mm *mm = task->mm;
        for (size_t i = look->count; i-- > 0 && mm != NULL;)     // (threads: the last one's)
            if (look->users[i].mm == mm)
                mm = NULL;
        if (mm != NULL && look->count == look->room) {
            size_t room = look->room * 2 + 16;
            struct user_of_memory *more = realloc(look->users, room * sizeof(*more));
            if (more == NULL)
                mm = NULL;
            else
                look->users = more, look->room = room;
        }
        if (mm != NULL) {
            mm_retain(mm);
            look->users[look->count++] = (struct user_of_memory) {.mm = mm, .pid = task->tgid, .oom_score_adj = task->group->oom_score_adj};
        }
        unlock(&task->general_lock);
    }
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        collect(child, look);
}

static long look_at_memory(struct cgroup *group, struct look *look) {
    lock(&pids_lock);
    lock(&cgroup_lock);
    collect(group, look);
    unlock(&cgroup_lock);
    unlock(&pids_lock);
    long touched = 0;
    for (size_t i = 0; i < look->count; i++) {
        struct mem *mem = &look->users[i].mm->mem, *first = NULL;
        for (size_t j = 0; j < i && first == NULL; j++)
            if (look->users[j].mm->mem.family == mem->family)
                first = &look->users[j].mm->mem;
        touched += look->users[i].touched = mem_touched(mem, first);
    }
    for (size_t i = 0; i < look->count; i++)
        mm_release(look->users[i].mm);
    lock(&cgroup_lock);
    group->touched = touched;
    group->touched_at = now_us();
    if (touched > group->touched_peak)
        group->touched_peak = touched;
    unlock(&cgroup_lock);
    return touched;
}

long cgroup_touched(struct cgroup *group) {
    lock(&cgroup_lock);
    long touched = group->touched;
    bool fresh = group->touched_at != 0 && now_us() - group->touched_at < 50000;
    unlock(&cgroup_lock);
    if (fresh)
        return touched;
    struct look look = {};
    touched = look_at_memory(group, &look);
    free(look.users);
    return touched;
}

// The process with the most in memory goes, by oom_score_adj; or all, if they are
// to go together.
static void see_to_memory(struct cgroup *group) {
    struct look look = {};
    long most = group->memory_max / PAGE_SIZE;
    bool over = look_at_memory(group, &look) > most && group->memory_max != CGROUP_MAX;
    struct user_of_memory *victim = NULL;
    long worst = -1;
    for (size_t i = 0; i < look.count && over; i++) {
        struct user_of_memory *user = &look.users[i];
        long score = user->touched + user->oom_score_adj * (most / 1000);
        if (user->oom_score_adj == -1000 || (score < 0 ? 0 : score) <= worst)
            continue;
        worst = score < 0 ? 0 : score;
        victim = user;
    }
    lock(&pids_lock);
    struct task *task = victim != NULL ? pid_get_task(victim->pid) : NULL;
    if (task != NULL && task->group->doing_group_exit)
        task = NULL;        // it is about to go, and with it what it has
    lock(&cgroup_lock);
    if (over && !group->memory_over)
        group->events_max++, group->events_oom++;
    group->memory_over = over;
    for (struct cgroup *up = group; task != NULL && up != &cgroup_root; up = up->parent)
        up->events_oom_kill++;
    bool all = group->oom_group;
    unlock(&cgroup_lock);
    if (task != NULL && !all)
        send_process_signal_locked(task->group, SIGKILL_, SIGINFO_NIL);
    unlock(&pids_lock);
    if (task != NULL && all)
        cgroup_kill(group);
    free(look.users);
}

// ==== CPU time ====

static void living_times(struct cgroup *group, uint64_t *user, uint64_t *system) {
    struct task *task;
    list_for_each_entry(&group->members, task, cgroup_members) {
        uint64_t u, s;
        task_times(task, &u, &s);
        // (a thread that has not begun yet shows nothing)
        *user += u > task->cgroup_user ? u - task->cgroup_user : 0;
        *system += s > task->cgroup_system ? s - task->cgroup_system : 0;
    }
    struct cgroup *child;
    list_for_each_entry(&group->children, child, siblings)
        living_times(child, user, system);
}

void cgroup_cpu_usage(struct cgroup *group, uint64_t *user, uint64_t *system) {
    *user = group->cpu_user;
    *system = group->cpu_system;
    living_times(group, user, system);
}

// ==== Who sees to the limits ====

#define TICK_US 10000

// What is used counts from here on, not from when somebody comes to look.
void cgroup_limit_cpu(struct cgroup *group, long quota, long period) {
    lock(&pids_lock);
    lock(&cgroup_lock);
    group->cpu_quota = group->cpu_left = quota;
    group->cpu_period = period;
    group->period_us = 0;
    group->was_throttled = false;
    uint64_t user, system;
    cgroup_cpu_usage(group, &user, &system);
    group->cpu_seen = user + system;
    group->cpu_seen_at = now_us();
    cgroup_watch();
    unlock(&cgroup_lock);
    unlock(&pids_lock);
}

static bool look_at_time(struct cgroup *group) {
    if (group->cpu_quota == CGROUP_MAX) {
        bool was = group->throttled;
        group->throttled = false;
        return was;
    }
    uint64_t user, system, now = now_us(), passed = now - group->cpu_seen_at;
    cgroup_cpu_usage(group, &user, &system);
    uint64_t used = user + system > group->cpu_seen ? user + system - group->cpu_seen : 0;
    group->cpu_seen += used;
    group->cpu_seen_at = now;
    // The quota comes in as time passes, never more of it than one period's.
    group->cpu_left += (int64_t) ((double) group->cpu_quota * passed / group->cpu_period) - (int64_t) used;
    if (group->cpu_left > group->cpu_quota)
        group->cpu_left = group->cpu_quota;
    bool was = group->throttled;
    group->throttled = group->cpu_left <= 0;
    group->was_throttled |= group->throttled;
    if (group->throttled && !was) {
        any_pause = true;
        call_in(group);
    }
    group->period_us += passed;
    while (group->period_us >= (uint64_t) group->cpu_period) {
        group->period_us -= group->cpu_period;
        group->periods++;
        group->periods_throttled += group->was_throttled;
        group->was_throttled = group->throttled;
    }
    if (group->throttled)
        group->throttled_us += passed;
    return was && !group->throttled;
}

// What there is to look at: 1 time, or freezing, which is soon; 2 memory. 4 for a
// group that stands still.
static int look_at_all(struct cgroup *group, struct cgroup **full, bool *goes_on) {
    int what = group->freeze || group->throttled ? 4 : 0;
    struct cgroup *child;
    if (group != &cgroup_root) {
        if (group->cpu_quota != CGROUP_MAX || group->throttled) {
            what |= 1;
            *goes_on |= look_at_time(group);
        }
        if (group->freeze && !group->was_frozen) {
            what |= 1;
            look_at_freeze(group, false);
        }
        if (group->memory_max != CGROUP_MAX) {
            what |= 2;
            // (each in turn, where there are several)
            if (group->mapped <= group->memory_max / PAGE_SIZE)
                group->memory_over = false;
            else if (*full == NULL || (*full)->touched_at > group->touched_at)
                *full = group;
        }
    }
    list_for_each_entry(&group->children, child, siblings)
        what |= look_at_all(child, full, goes_on);
    return what;
}

static bool watching;
static bool watch_again;

static void *watch(void *UNUSED(arg)) {
#ifndef _WIN32
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
#endif
#ifdef __APPLE__
    // It does little, but that in time: who is over the limit keeps the host busy.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (;;) {
        struct cgroup *full = NULL;
        bool goes_on = false;
        lock(&pids_lock);
        lock(&cgroup_lock);
        int what = look_at_all(&cgroup_root, &full, &goes_on);
        if (goes_on)
            notify(&cgroup_goes_on);
        any_pause = what & 4;
        if (full != NULL)
            cgroup_retain(full);
        unlock(&pids_lock);
        if ((what & 3) == 0) {
            while (!watch_again)
                wait_for_ignore_signals(&watch_cond, &cgroup_lock, NULL);
        }
        watch_again = false;
        unlock(&cgroup_lock);
        uint64_t tick_us = what & 1 ? TICK_US : 10 * TICK_US;
        if (full != NULL) {
            // More is mapped than may be used. What is, is seen at the cost of a
            // look at all of it, which is to be small beside the rest.
            uint64_t began = now_us();
            see_to_memory(full);
            cgroup_release(full);
            uint64_t took = now_us() - began;
            tick_us = what & 1 || took * 20 < TICK_US ? TICK_US : took * 20 < 500000 ? took * 20 : 500000;
        }
        struct timespec tick = {0, (long) tick_us * 1000};
        nanosleep(&tick, NULL);
    }
    return NULL;
}

void cgroup_watch(void) {
    watch_again = true;
    notify(&watch_cond);
    notify(&cgroup_goes_on);
    if (!watching) {
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        watching = pthread_create(&thread, &attr, watch, NULL) == 0;
        pthread_attr_destroy(&attr);
    }
}

// ==== The namespace ====

static struct cgroup_ns first_cgroup_ns = {
    .ns = {.refcount = 1, .number = 4026531835u, .type = &cgroup_ns_type},
    .root = &cgroup_root,
};
static struct ns *cgroup_ns_copy(struct ns *UNUSED(old)) {
    struct cgroup_ns *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &cgroup_ns_type);
    new->root = cgroup_of(current);
    return &new->ns;
}
static void cgroup_ns_free(struct ns *old) {
    cgroup_release(((struct cgroup_ns *) old)->root);
    free(old);
}
const struct ns_type cgroup_ns_type = {"cgroup", CLONE_NEWCGROUP_, &first_cgroup_ns.ns, cgroup_ns_copy, cgroup_ns_free};

struct cgroup *cgroup_current_root(void) {
    return ((struct cgroup_ns *) ns_current(NS_CGROUP))->root;
}
