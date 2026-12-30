#if __linux__
// pull in RUSAGE_THREAD
#define _GNU_SOURCE
#include <sys/resource.h>
#elif __APPLE__
// pull in thread_info and friends
#include <mach/mach.h>
#elif defined(_WIN32)
#include <sys/resource.h>
#else
#error
#endif

#include <limits.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/ns.h"

static bool resource_valid(int resource) {
    return resource >= 0 && resource < RLIMIT_NLIMITS_;
}

static int rlimit_get(struct task *task, int resource, struct rlimit_ *limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    *limit = group->limits[resource];
    unlock(&group->lock);
    return 0;
}

static int rlimit_set(struct task *task, int resource, struct rlimit_ limit) {
    if (!resource_valid(resource))
        return _EINVAL;
    struct tgroup *group = task->group;
    lock(&group->lock);
    group->limits[resource] = limit;
    unlock(&group->lock);
    return 0;
}

rlim_t_ rlimit(int resource) {
    struct rlimit_ limit;
    if (rlimit_get(current, resource, &limit) != 0)
        die("invalid resource %d", resource);
    return limit.cur;
}

static int do_getrlimit32(int resource, struct rlimit32_ *rlimit32) {
    STRACE("getlimit(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#x, max=%#x}", rlimit.cur, rlimit.max);

    rlimit32->max = rlimit.max;
    rlimit32->cur = rlimit.cur;
    return 0;
}

dword_t sys_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_old_getrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit32_ rlimit;
    int err = do_getrlimit32(resource, &rlimit);
    if (err < 0)
        return err;

    // This version of the call is for programs that aren't aware of rlim_t
    // being 64 bit. RLIM_INFINITY looks like -1 when truncated to 32 bits.
    if (rlimit.cur > INT_MAX)
        rlimit.cur = INT_MAX;
    if (rlimit.max > INT_MAX)
        rlimit.max = INT_MAX;

    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

static int check_setrlimit(int resource, struct rlimit_ new_limit) {
    if (new_limit.cur > new_limit.max)
        return _EINVAL;
    // Not even root gets more files than this (Linux's fs.nr_open).
    if (resource == RLIMIT_NOFILE_ && new_limit.max > 1 << 20)
        return _EPERM;
    if (superuser())
        return 0;
    struct rlimit_ old_limit;
    int err = rlimit_get(current, resource, &old_limit);
    if (err < 0)
        return err;
    if (new_limit.max > old_limit.max)
        return _EPERM;
    return 0;
}

dword_t sys_setrlimit32(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit(%d, {cur=%#x, max=%#x})", resource, rlimit.cur, rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

// 64-bit getrlimit/setrlimit for ARM64 (struct rlimit with 64-bit cur/max)
dword_t sys_getrlimit64(dword_t resource, addr_t rlim_addr) {
    STRACE("getrlimit64(%d)", resource);
    struct rlimit_ rlimit;
    int err = rlimit_get(current, resource, &rlimit);
    if (err < 0)
        return err;
    STRACE(" {cur=%#llx, max=%#llx}", (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    if (user_put(rlim_addr, rlimit))
        return _EFAULT;
    return 0;
}

dword_t sys_setrlimit64(dword_t resource, addr_t rlim_addr) {
    struct rlimit_ rlimit;
    if (user_get(rlim_addr, rlimit))
        return _EFAULT;
    STRACE("setrlimit64(%d, {cur=%#llx, max=%#llx})", resource, (unsigned long long)rlimit.cur, (unsigned long long)rlimit.max);
    int err = check_setrlimit(resource, rlimit);
    if (err < 0)
        return err;
    return rlimit_set(current, resource, rlimit);
}

dword_t sys_prlimit64(pid_t_ pid, dword_t resource, addr_t new_limit_addr, addr_t old_limit_addr) {
    STRACE("prlimit64(%d, %d)", pid, resource);
    struct rlimit_ old, new;
    if (new_limit_addr != 0 && user_get(new_limit_addr, new))
        return _EFAULT;
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid_from(pid));
    int err = task == NULL ? _ESRCH : 0;
    if (err == 0 && task->tgid != current->tgid && !root_over_task(task) &&
            !(current->uid == task->uid && current->uid == task->euid && current->uid == task->suid &&
              current->gid == task->gid && current->gid == task->egid && current->gid == task->sgid))
        err = _EPERM;
    if (err == 0)
        err = rlimit_get(task, resource, &old);
    if (err == 0 && new_limit_addr != 0) {
        STRACE(" new={cur=%#x, max=%#x}", new.cur, new.max);
        if (task->group == current->group)
            err = check_setrlimit(resource, new);
        else if (new.cur > new.max)
            err = _EINVAL;
        else if (!superuser() && new.max > old.max)
            err = _EPERM;
        if (err == 0)
            err = rlimit_set(task, resource, new);
    }
    unlock(&pids_lock);
    if (err < 0)
        return err;
    if (old_limit_addr != 0 && user_put(old_limit_addr, old))
        return _EFAULT;
    return 0;
}

// [T-ish-port-leak-probe] Mach-port accounting hooks for the embedding app.
//
// The real implementations live in the Minis app's Swift side
// (ResourceDiagnostics, exported via @_cdecl) and exist only when this
// translation unit is linked into that app. Weak no-op defaults here mean
// every other target — the standalone native/CLI build in particular — links
// without them; the strong Swift definitions override these when present.
//
// Same pattern and rationale as `restore_termios` in kernel/exit.c.
#if __APPLE__
__attribute__((weak)) void minis_diag_note_thread_port_acquired(void) {}
__attribute__((weak)) void minis_diag_note_thread_port_released(void) {}
#endif

struct rusage_ rusage_get_current() {
    // only the time fields are currently implemented
    struct rusage_ rusage = {};
#if __linux__ || defined(_WIN32)
    struct rusage usage;
    int err = getrusage(RUSAGE_THREAD, &usage);
    assert(err == 0);
    rusage.utime.sec = usage.ru_utime.tv_sec;
    rusage.utime.usec = usage.ru_utime.tv_usec;
    rusage.stime.sec = usage.ru_stime.tv_sec;
    rusage.stime.usec = usage.ru_stime.tv_usec;
#elif __APPLE__
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    // [T-ish-port-leak-probe] `mach_thread_self()` returns a SEND RIGHT that
    // the caller owns and must deallocate. This call site never did, and it is
    // reached from do_exit (exit.c:125) — i.e. exactly once per guest task
    // teardown, which is the shape the field data shows: port_count tracked
    // guestForks at a ratio of 1.000 over 93k forks.
    //
    // Deallocated below, and instrumented so the next run can PROVE the
    // accounting rather than infer it. The counters are read by the app's
    // ResourceDiagnostics sampler.
    mach_port_t self_thread = mach_thread_self();
    thread_info(self_thread, THREAD_BASIC_INFO, (thread_info_t) &info, &count);
    minis_diag_note_thread_port_acquired();
    if (mach_port_deallocate(mach_task_self(), self_thread) == KERN_SUCCESS)
        minis_diag_note_thread_port_released();
    rusage.utime.sec = info.user_time.seconds;
    rusage.utime.usec = info.user_time.microseconds;
    rusage.stime.sec = info.system_time.seconds;
    rusage.stime.usec = info.system_time.microseconds;
#endif
    // the address space's high-water mark (do_exit fills it in after it let
    // the address space go)
    if (current != NULL && current->mem != NULL)
        rusage.maxrss = mem_maxrss_kb(current->mem);
    return rusage;
}

static void timeval_add(struct timeval_ *dst, struct timeval_ *src) {
    dst->sec += src->sec;
    dst->usec += src->usec;
    if (dst->usec >= 1000000) {
        dst->usec -= 1000000;
        dst->sec++;
    }
}

void rusage_add(struct rusage_ *dst, struct rusage_ *src) {
    timeval_add(&dst->utime, &src->utime);
    timeval_add(&dst->stime, &src->stime);
    if (src->maxrss > dst->maxrss)   // the largest, as Linux keeps it
        dst->maxrss = src->maxrss;
}

// CPU time of another live guest thread, which is a host thread
static struct rusage_ rusage_get_task(struct task *task) {
    struct rusage_ rusage = {};
#if defined(__APPLE__)
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    // pthread_mach_thread_np does not hand over a port right; nothing to free
    if (thread_info(pthread_mach_thread_np(task->thread), THREAD_BASIC_INFO,
                    (thread_info_t) &info, &count) == KERN_SUCCESS) {
        rusage.utime.sec = info.user_time.seconds;
        rusage.utime.usec = info.user_time.microseconds;
        rusage.stime.sec = info.system_time.seconds;
        rusage.stime.usec = info.system_time.microseconds;
    }
#elif defined(__linux__)
    clockid_t id;
    struct timespec ts;
    if (pthread_getcpuclockid(task->thread, &id) == 0 && clock_gettime(id, &ts) == 0) {
        rusage.utime.sec = ts.tv_sec;
        rusage.utime.usec = ts.tv_nsec / 1000;
    }
#endif
    return rusage;
}

struct rusage_ rusage_get_group(struct tgroup *group) {
    lock(&group->lock);
    struct rusage_ rusage = group->rusage;
    unlock(&group->lock);
    struct task *task;
    list_for_each_entry(&group->threads, task, group_links) {
        // task->thread is the parent's until the new thread runs, and an
        // exiting one has added its time to the group's
        if (task != current && (!task->thread_running || task->exiting))
            continue;
        struct rusage_ one = task == current ? rusage_get_current() : rusage_get_task(task);
        rusage_add(&rusage, &one);
    }
    // group->rusage.maxrss has the address spaces that are gone (exec, exit);
    // the live one is read only for our own group (another's may be going)
    if (group == current->group && current->mem != NULL) {
        clock_t_ live = mem_maxrss_kb(current->mem);
        if (live > rusage.maxrss)
            rusage.maxrss = live;
    }
    return rusage;
}

dword_t sys_getrusage(dword_t who, addr_t rusage_addr) {
    struct rusage_ rusage;
    switch (who) {
        case RUSAGE_SELF_:
            lock(&pids_lock);
            rusage = rusage_get_group(current->group);
            unlock(&pids_lock);
            break;
        case RUSAGE_THREAD_:
            rusage = rusage_get_current();
            break;
        case RUSAGE_CHILDREN_:
            lock(&current->group->lock);
            rusage = current->group->children_rusage;
            unlock(&current->group->lock);
            break;
        default:
            return _EINVAL;
    }
    if (user_put(rusage_addr, rusage))
        return _EFAULT;
    return 0;
}

// Which CPU and NUMA node the caller runs on: guest threads are not pinned,
// so the first of each. (Without the call the JVM, for one, falls back to
// the vsyscall page at 0xffffffffff600800, which is not there.)
int_t sys_getcpu(addr_t cpu_addr, addr_t node_addr, addr_t tcache_addr) {
    (void) tcache_addr;
    dword_t zero = 0;
    if (cpu_addr != 0 && user_put(cpu_addr, zero))
        return _EFAULT;
    if (node_addr != 0 && user_put(node_addr, zero))
        return _EFAULT;
    return 0;
}

// Affinity and nice values do nothing to the host's scheduling, but programs
// go by them: `taskset -c 0 nproc`, or a library that sizes its thread pool.
static unsigned guest_cpus(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const char *e = getenv("ISH_FAKE_NCPU");
    if (e != NULL && atoi(e) > 0)
        cpus = atoi(e);
    return cpus < 1 ? 1 : cpus > 64 ? 64 : (unsigned) cpus;
}
qword_t task_affinity(struct task *task) {
    unsigned cpus = guest_cpus();
    qword_t all = cpus == 64 ? ~(qword_t) 0 : ((qword_t) 1 << cpus) - 1;
    qword_t mask = task->affinity & all;
    return mask != 0 ? mask : all;
}

int_t sys_sched_getaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_getaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid_from(pid));
    qword_t mask = task != NULL ? task_affinity(task) : 0;
    unlock(&pids_lock);
    if (task == NULL)
        return _ESRCH;
    dword_t size = guest_cpus() / 8 + 1;
    if (size > sizeof(mask))
        size = sizeof(mask);
    if (cpusetsize < size)
        return _EINVAL;
    if (user_write(cpuset_addr, &mask, size))
        return _EFAULT;
    // return the number of bytes written
    return size;
}
int_t sys_sched_setaffinity(pid_t_ pid, dword_t cpusetsize, addr_t cpuset_addr) {
    STRACE("sched_setaffinity(%d, %d, %#x)", pid, cpusetsize, cpuset_addr);
    qword_t mask = 0;
    if (user_read(cpuset_addr, &mask, cpusetsize < sizeof(mask) ? cpusetsize : sizeof(mask)))
        return _EFAULT;
    unsigned cpus = guest_cpus();
    if (cpus < 64)
        mask &= ((qword_t) 1 << cpus) - 1;
    if (mask == 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task(pid_from(pid));
    int err = task == NULL ? _ESRCH : may_change_task(task) ? 0 : _EPERM;
    if (err == 0)
        task->affinity = mask;
    unlock(&pids_lock);
    return err;
}

#define PRIO_PROCESS_ 0
#define PRIO_USER_ 2
int_t sys_getpriority(int_t which, pid_t_ who) {
    STRACE("getpriority(%d, %d)", which, who);
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    if (which != PRIO_PROCESS_)
        return 20 - current->nice;
    lock(&pids_lock);
    struct task *task = who == 0 ? current : pid_get_task(pid_from(who));
    int_t res = task != NULL ? 20 - task->nice : _ESRCH;
    unlock(&pids_lock);
    return res;
}
int_t sys_setpriority(int_t which, pid_t_ who, int_t prio) {
    STRACE("setpriority(%d, %d, %d)", which, who, prio);
    if (which < PRIO_PROCESS_ || which > PRIO_USER_)
        return _EINVAL;
    prio = prio < -20 ? -20 : prio > 19 ? 19 : prio;
    lock(&pids_lock);
    struct task *task = which != PRIO_PROCESS_ || who == 0 ? current : pid_get_task(pid_from(who));
    int err = 0;
    if (task == NULL)
        err = _ESRCH;
    else if (!may_change_task(task))
        err = _EPERM;
    else if (prio < task->nice && !superuser())
        err = _EACCES;
    else
        task->nice = prio;
    unlock(&pids_lock);
    return err;
}

// realtime scheduling stubs
int_t sys_sched_getparam(pid_t_ UNUSED(pid), addr_t param_addr) {
    int_t sched_priority = 0;
    if (user_put(param_addr, sched_priority))
        return _EFAULT;
    return 0;
}
#define SCHED_OTHER_ 0
int_t sys_sched_getscheduler(pid_t_ UNUSED(pid)) {
    return SCHED_OTHER_;
}
int_t sys_sched_setscheduler(pid_t_ UNUSED(pid), int_t policy, addr_t param_addr) {
    if (policy != SCHED_OTHER_)
        return _EINVAL;
    int_t sched_priority;
    if (user_get(param_addr, sched_priority))
        return _EFAULT;
    if (sched_priority != 0)
        return _EINVAL;
    return 0;
}

// SCHED_FIFO and SCHED_RR have priorities; OTHER, BATCH and IDLE have one, 0
static int_t sched_priority_limit(int_t policy, int_t limit) {
    if (policy == 1 || policy == 2)
        return limit;
    return policy == SCHED_OTHER_ || policy == 3 || policy == 5 ? 0 : _EINVAL;
}
int_t sys_sched_get_priority_max(int_t policy) {
    STRACE("sched_get_priority_max(%d)", policy);
    return sched_priority_limit(policy, 99);
}
int_t sys_sched_get_priority_min(int_t policy) {
    STRACE("sched_get_priority_min(%d)", policy);
    return sched_priority_limit(policy, 1);
}

int_t sys_sched_rr_get_interval(pid_t_ UNUSED(pid), addr_t interval_addr) {
    struct timespec_ interval = {.nsec = 4000000};   // one tick of a kernel at 250 Hz
    return user_put(interval_addr, interval) ? _EFAULT : 0;
}

int_t sys_ioprio_get(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}
int_t sys_ioprio_set(int_t UNUSED(which), int_t UNUSED(who), int_t UNUSED(ioprio)) {
    return 0;
}

struct rusage_ rusage_of(struct task *task) {
    return task == current ? rusage_get_current() : !task->thread_running ? (struct rusage_) {} : rusage_get_task(task);
}
struct rusage_ rusage_of_all(void) {
    struct rusage_ all = {};
    struct rusage host;
    if (getrusage(RUSAGE_SELF, &host) == 0) {
        all.utime = (struct timeval_) {host.ru_utime.tv_sec, host.ru_utime.tv_usec};
        all.stime = (struct timeval_) {host.ru_stime.tv_sec, host.ru_stime.tv_usec};
    }
    return all;
}
