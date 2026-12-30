#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/cgroup.h"
#include "kernel/clone.h"
#include "kernel/embed.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/ns.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/netns.h"
#include "fs/path.h"
#include "platform/platform.h"

// A task that runs no guest code, who the host's threads are: one at a time.
static pthread_mutex_t embed_lock = PTHREAD_MUTEX_INITIALIZER;
static struct task *first, *host;
static embed_ended_t on_end;
static void *on_end_context;

// Those that never ran their program: embed_start() has said so already.
static pthread_mutex_t failed_lock = PTHREAD_MUTEX_INITIALIZER;
static struct failed { dword_t pid; struct failed *next; } *failed;

static bool take_failed(dword_t pid) {
    pthread_mutex_lock(&failed_lock);
    struct failed **at = &failed;
    while (*at != NULL && (*at)->pid != pid)
        at = &(*at)->next;
    struct failed *found = *at;
    if (found != NULL)
        *at = found->next;
    pthread_mutex_unlock(&failed_lock);
    free(found);
    return found != NULL;
}

static void *wait_for_all(void *UNUSED(arg)) {
    current = first;
    for (;;) {
        // (`host` is a child, too, and never ends: there is always somebody to wait for.)
        struct siginfo_ info = {};
        if (do_wait(P_ALL_, 0, &info, NULL, WEXITED_ | __WALL_) < 0 || info.child.pid == 0)
            continue;
        if (!take_failed(info.child.pid) && on_end != NULL)
            on_end(on_end_context, info.child.pid, info.child.status);
    }
    return NULL;
}

int embed_boot(embed_ended_t ended, void *context) {
    pthread_mutex_lock(&embed_lock);
    struct task *before = current;
    int err = first != NULL ? _EBUSY : become_first_process();
    if (err == 0) {
        first = current;
        first->thread = pthread_self();
        err = become_new_init_child();
    }
    if (err == 0) {
        host = current;
        host->thread = pthread_self();
        on_end = ended;
        on_end_context = context;
        pthread_t thread;
        err = pthread_create(&thread, NULL, wait_for_all, NULL) != 0 ? _EAGAIN : 0;
        if (err == 0)
            pthread_detach(thread);
    }
    current = before;
    pthread_mutex_unlock(&embed_lock);
    return err;
}

// ==== Places ====

struct embed_place {
    struct nsproxy *inside;     // what programs begin with: its users and mounts
    struct nsproxy *outside;    // its mounts, for who is root of all
    struct fs_info *fs;
};

static struct nsproxy *nsproxy_new(struct nsproxy *of, dword_t flags, int *err) {
    struct task *task = calloc(1, sizeof(*task));   // only to get the answer
    if (task == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    task->nsproxy = of;
    *err = nsproxy_fork(task, flags);
    struct nsproxy *set = *err < 0 ? NULL : task->nsproxy;
    free(task);
    return set;
}

void embed_place_release(struct embed_place *place) {
    if (place == NULL)
        return;
    pthread_mutex_lock(&embed_lock);
    struct task *before = current;
    current = host;
    if (place->fs != NULL)
        fs_info_release(place->fs);
    if (place->outside != NULL)
        nsproxy_release(place->outside);
    if (place->inside != NULL)
        nsproxy_release(place->inside);
    current = before;
    pthread_mutex_unlock(&embed_lock);
    free(place);
}

struct embed_place *embed_place_new(void) {
    if (host == NULL)
        return ERR_PTR(_ENODEV);
    struct embed_place *place = calloc(1, sizeof(*place));
    if (place == NULL)
        return ERR_PTR(_ENOMEM);
    pthread_mutex_lock(&embed_lock);
    struct task *before = current;
    current = host;
    int err;
    place->inside = nsproxy_new(host->nsproxy, CLONE_NEWUSER_ | CLONE_NEWNS_, &err);
    for (int groups = 0; groups < 2 && err >= 0; groups++) {
        char everybody[] = "0 0 4294967295";
        err = user_ns_write_map(place->inside->ns[NS_USER], groups, everybody);
    }
    if (err >= 0 && (place->outside = calloc(1, sizeof(*place->outside))) == NULL)
        err = _ENOMEM;
    if (err >= 0) {
        place->outside->refcount = 1;
        for (int i = 0; i < NS_COUNT; i++)
            place->outside->ns[i] = ns_retain(i == NS_MNT ? place->inside->ns[i] : host->nsproxy->ns[i]);
        if ((place->fs = fs_info_copy(host->fs)) == NULL)
            err = _ENOMEM;
        else
            fs_info_follow(place->fs, (struct mnt_ns *) place->inside->ns[NS_MNT]);
    }
    current = before;
    pthread_mutex_unlock(&embed_lock);
    if (err < 0) {
        embed_place_release(place);
        return ERR_PTR(err);
    }
    return place;
}

static void task_goes_to(struct task *task, struct nsproxy *set, struct fs_info *fs) {
    lock(&task->general_lock);
    task->nsproxy = set;
    task->fs = fs;
    unlock(&task->general_lock);
}

int embed_do(struct embed_place *place, int (*body)(void *arg), void *arg) {
    if (host == NULL)
        return _ENODEV;
    pthread_mutex_lock(&embed_lock);
    struct task *before = current;
    current = host;
    host->thread = pthread_self();
    struct nsproxy *set = host->nsproxy;
    struct fs_info *fs = host->fs;
    if (place != NULL)
        task_goes_to(host, place->outside, place->fs);
    int err = body(arg);
    task_goes_to(host, set, fs);
    current = before;
    pthread_mutex_unlock(&embed_lock);
    return err;
}

int embed_mount(const struct fs_ops *fs, const char *source, const char *point_raw, const char *options, int flags) {
    char point[MAX_PATH];
    int err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    struct statbuf stat;
    if ((err = generic_statat(AT_PWD, point, &stat, true)) < 0)
        return err;
    if (!S_ISDIR(stat.mode))
        return _ENOTDIR;
    struct mount *mount = mount_make(fs, source, point, options != NULL ? options : "", flags);
    if (IS_ERR(mount))
        return PTR_ERR(mount);
    mount->user_ns = ns_current(NS_USER)->number;
    lock(&mounts_lock);
    err = mount_add_locked(mount);
    unlock(&mounts_lock);
    return err;
}

int embed_umount(const char *point) {
    mounts_unlock(point);
    return mount_take_away(point, 0);
}

int embed_pivot(const char *path) {
    struct fd *folder = generic_open(path, O_RDONLY_ | O_DIRECTORY_, 0);
    if (IS_ERR(folder))
        return PTR_ERR(folder);
    fs_chdir(current->fs, folder);
    mounts_unlock(NULL);
    // The old root is on top of the new one then, and goes with all that is in it.
    int err = mount_pivot(".", ".");
    if (err >= 0)
        err = mount_take_away(".", MNT_DETACH_);
    if (err >= 0 && !IS_ERR(folder = generic_open("/", O_RDONLY_ | O_DIRECTORY_, 0)))
        fs_chdir(current->fs, folder);
    return err;
}

// ==== Programs ====

static size_t pack(const char *const *strings, char *out, size_t size, size_t *count) {
    size_t n = 0;
    *count = 0;
    for (; strings != NULL && *strings != NULL; strings++) {
        size_t len = strlen(*strings) + 1;
        if (n + len + 1 > size)
            return 0;
        memcpy(out + n, *strings, len);
        n += len;
        (*count)++;
    }
    out[n++] = '\0';
    return n;
}

static struct fd *host_file(int fd, bool is_input) {
    int copy = fd >= 0 ? platform_dup_host_fd(fd) : open("/dev/null", (is_input ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
    if (copy < 0)
        return ERR_PTR(fd >= 0 ? _EBADF : errno_map());
    if (fd >= 0)
        fcntl(copy, F_SETFD, FD_CLOEXEC);
    struct fd *file = open_fd_from_actual_fd(copy);
    if (file == NULL) {
        close(copy);
        return ERR_PTR(_ENOMEM);
    }
    return file;
}

// The caller, a new process, goes where its program is to run.
static int go_in(const struct embed_program *program) {
    struct task *task = current;
    if (program->group != NULL) {
        struct mm *memory = NULL;
        lock(&pids_lock);
        int err = cgroup_attach(task->group, program->group, &memory);
        unlock(&pids_lock);
        if (memory != NULL)
            cgroup_mem_move(memory, program->group);
        if (err < 0)
            return err;
    }

    struct nsproxy *before = task->nsproxy;
    if (program->place != NULL)
        task->nsproxy = program->place->inside;
    int err = nsproxy_fork(task, program->namespaces);
    if (err < 0) {
        task->nsproxy = before;
        return err;
    }
    nsproxy_release(before);
    if (program->place != NULL)
        user_ns_entered(task);
    if (program->namespaces & CLONE_NEWNET_ && program->let_out)
        net_ns_let_out((struct net_ns *) task->nsproxy->ns[NS_NET]);
    if (program->namespaces & CLONE_NEWUTS_ && program->hostname != NULL) {
        struct uts_ns *names = (struct uts_ns *) task->nsproxy->ns[NS_UTS];
        strncpy(names->hostname, program->hostname, sizeof(names->hostname) - 1);
    }
    if (program->namespaces & CLONE_NEWPID_) {
        lock(&pids_lock);
        err = pid_ns_join(task, (struct pid_ns *) task->nsproxy->ns[NS_PID]);
        unlock(&pids_lock);
        if (err < 0)
            return err;
    }

    struct fs_info *was = task->fs, *fs = fs_info_copy(program->place != NULL ? program->place->fs : host->fs);
    if (fs == NULL)
        return _ENOMEM;
    if (program->namespaces & CLONE_NEWNS_)
        fs_info_follow(fs, (struct mnt_ns *) task->nsproxy->ns[NS_MNT]);
    lock(&task->general_lock);
    task->fs = fs;
    unlock(&task->general_lock);
    fs_info_release(was);

    uid_t_ uid = uid_from(program->uid), gid = gid_from(program->gid);
    if (uid == (uid_t_) -1 || gid == (uid_t_) -1)
        return _EINVAL;
    for (int i = 0; i < 3 && err >= 0; i++) {
        struct fd *file = host_file(program->fds[i], i == 0);
        if (IS_ERR(file))
            err = PTR_ERR(file);
        else
            task->files->files[i] = file;
    }
    if (err >= 0 && program->prepare != NULL)
        err = program->prepare(program->arg);
    if (err < 0)
        return err;
    task->uid = task->euid = task->suid = uid;
    task->gid = task->egid = task->sgid = gid;
    struct fd *folder = generic_open(program->workdir != NULL ? program->workdir : "/", O_RDONLY_ | O_DIRECTORY_, 0);
    if (IS_ERR(folder))
        return PTR_ERR(folder);
    fs_chdir(task->fs, folder);
    return 0;
}

static void *give_up(void *task) {
    current = task;
    current->thread = pthread_self();
    do_exit(127 << 8);
}

int embed_start(const struct embed_program *program) {
    if (host == NULL)
        return _ENODEV;
    char *argv = malloc(ARGV_MAX), *envp = malloc(ARGV_MAX);
    struct failed *never = malloc(sizeof(*never));
    size_t argc, envc;
    int res = argv == NULL || envp == NULL || never == NULL ? _ENOMEM :
            pack(program->argv, argv, ARGV_MAX, &argc) == 0 || pack(program->envp, envp, ARGV_MAX, &envc) == 0 ? _E2BIG : 0;
    if (res < 0)
        goto out;
    pthread_mutex_lock(&embed_lock);
    struct task *before = current;
    current = host;
    res = become_new_init_child();
    struct task *task = current;
    if (res == 0) {
        task->thread = pthread_self();
        res = go_in(program);
        if (res >= 0)
            res = do_execve(program->file, argc, argv, envp);
        dword_t pid = task->pid;
        if (res >= 0)
            res = task_start(task);
        if (res >= 0) {
            res = (int) pid;
        } else {
            // What it holds goes the way of all that ends.
            *never = (struct failed) {.pid = pid};
            pthread_mutex_lock(&failed_lock);
            never->next = failed;
            failed = never;
            pthread_mutex_unlock(&failed_lock);
            never = NULL;
            pthread_t thread;
            if (pthread_create(&thread, NULL, give_up, task) == 0)
                pthread_detach(thread);
        }
    }
    current = before;
    pthread_mutex_unlock(&embed_lock);
out:
    free(never);
    free(argv);
    free(envp);
    return res;
}

struct ns *embed_namespace(dword_t pid, int type) {
    lock(&pids_lock);
    struct task *task = pid_get_task(pid);
    struct ns *ns = task != NULL ? ns_of(task, type) : NULL;
    unlock(&pids_lock);
    return ns;
}

static bool is_ending(struct task *leader) {
    return leader->exiting || leader->group->doing_group_exit ||
        (atomic_load(&leader->exit_started) && list_size(&leader->group->threads) == 1);
}

int embed_each(struct cgroup *group, void (*each)(struct task *leader, void *arg), void *arg) {
    int count = 0;
    lock(&pids_lock);
    for (dword_t pid = 2; pid < MAX_PID; pid++) {
        struct task *task = pid_get_task(pid);
        if (task == NULL || task == host || task->group == NULL || task->group->leader != task || task->zombie)
            continue;
        struct cgroup *its = cgroup_of(task);
        const bool is_in = group == NULL || group == &cgroup_root || cgroup_is_in(its, group);
        if (its != NULL)
            cgroup_release(its);
        if (!is_in)
            continue;
        if (each != NULL && !is_ending(task))
            each(task, arg);
        count++;
    }
    unlock(&pids_lock);
    return count;
}
