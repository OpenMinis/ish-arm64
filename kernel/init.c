#include <signal.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include "util/timer.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/tty.h"
#include "kernel/mm.h"
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/ns.h"
#include "asbestos/recover.h"
#include "kernel/personality.h"
#include "platform/platform.h"

int mount_root(const struct fs_ops *fs, const char *source) {
    char source_realpath[MAX_PATH + 1];
    if (realpath(source, source_realpath) == NULL)
        return errno_map();
    int err = do_mount(fs, source_realpath, "", "", 0);
    if (err < 0)
        return err;
    return 0;
}

static void establish_signal_handlers() {
    extern void sigusr1_handler(int sig);
    struct sigaction sigact;
    sigact.sa_handler = sigusr1_handler;
    sigact.sa_flags = 0;
    sigemptyset(&sigact.sa_mask);
    sigaddset(&sigact.sa_mask, platform_interrupt_signal());
    sigaction(platform_interrupt_signal(), &sigact, NULL);
    signal(SIGPIPE, SIG_IGN);
#if defined(GUEST_ARM64) && defined(ENGINE_ASBESTOS)
    cpu_catch_faults(SIGSEGV);
    cpu_catch_faults(SIGBUS);
#endif
}

// copied from include/asm-generic/resource.h in the kernel
static struct rlimit_ init_rlimits[16] = {
    [RLIMIT_CPU_]        = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_FSIZE_]      = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_DATA_]       = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_STACK_]      = {128*1024*1024, RLIM_INFINITY_},
    [RLIMIT_CORE_]       = {0, RLIM_INFINITY_},
    [RLIMIT_RSS_]        = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_NPROC_]      = {1024, 1024},
    [RLIMIT_NOFILE_]     = {1024, 4096},
    [RLIMIT_MEMLOCK_]    = {64*1024, 64*1024},
    [RLIMIT_AS_]         = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_LOCKS_]      = {RLIM_INFINITY_, RLIM_INFINITY_},
    [RLIMIT_SIGPENDING_] = {1024, 1024},
    [RLIMIT_MSGQUEUE_]   = {819200, 819200},
    [RLIMIT_NICE_]       = {0, 0},
    [RLIMIT_RTPRIO_]     = {0, 0},
    [RLIMIT_RTTIME_]     = {RLIM_INFINITY_, RLIM_INFINITY_},
};

// TODO error propagation
static struct task *construct_task(struct task *parent) {
    struct task *task = task_create_(parent);

    struct tgroup *group = malloc(sizeof(struct tgroup));
    *group = (struct tgroup) {};
    atomic_fetch_add_explicit(&ish_live_guest_procs, 1, memory_order_relaxed);   // [T-ish-freeze-watch]
    list_init(&group->threads);
    lock_init(&group->lock);
    cond_init(&group->child_exit);
    cond_init(&group->stopped_cond);
    memcpy(group->limits, init_rlimits, sizeof(init_rlimits));
    group->leader = task;
    group->personality = ADDR_NO_RANDOMIZE_;
    {
        atomic_store_explicit(&group->last_progress_ns, coarse_now_ns(),
            memory_order_relaxed);
    }
    list_add(&group->threads, &task->group_links);
    task->group = group;
    task->tgid = task->pid;
    task_setsid(task);

    task_set_mm(task, mm_new());
    task->sighand = sighand_new();
    task->files = fdtable_new(3); // why is there a 3 here

    task->nsproxy = nsproxy_of(parent);
    task->fs = fs_info_new();
    task->fs->umask = 0022;
    // we'll need to have current set to do the open call
    struct task *old_current = current;
    current = task;
    task->fs->root = generic_open("/", O_RDONLY_, 0);
    if (IS_ERR(task->fs->root))
        return ERR_PTR(task->fs->root);
    task->fs->pwd = fd_retain(task->fs->root);
    current = old_current;

    return task;
}

// What all guests have open is this process's: it needs as many as it may have, not the
// 256 (macOS) or 1024 (Linux) that a program gets unless it asks.
static void raise_file_limit(void) {
#if !defined(_WIN32) && !defined(PLATFORM_NT)
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) < 0)
        return;
    rlim_t most = limit.rlim_max, had = limit.rlim_cur;
    if (most == RLIM_INFINITY || most > 1 << 20)
        most = 1 << 20;
    // Darwin has a limit of its own below that, and does not say which.
    for (; most > had && most > 256; most /= 2) {
        limit.rlim_cur = most;
        if (setrlimit(RLIMIT_NOFILE, &limit) == 0)
            break;
    }
#endif
}

int become_first_process() {
    raise_file_limit();
    // now seems like a nice time
    establish_signal_handlers();
#ifndef __APPLE__
    // Unless the host said how much (kernel/mm.h).
    if (atomic_load(&anon_page_limit) == ANON_MMAP_LIMIT_PAGES) {
        uint64_t pages = platform_host_ram() / 2 / platform_page_size();
        ish_set_anon_page_limit(pages > ANON_MMAP_LIMIT_PAGES ? ANON_MMAP_LIMIT_PAGES : (long) pages);
    }
#endif

    struct task *task = construct_task(NULL);
    if (IS_ERR(task))
        return PTR_ERR(task);

    current = task;
    return 0;
}

int become_new_init_child() {
    // locking? who needs locking?!
    struct task *init = pid_get_task(1);
    assert(init != NULL);

    struct task *task = construct_task(init);
    if (IS_ERR(task))
        return PTR_ERR(task);

    // these are things we definitely don't want to inherit
    task->clear_tid = 0;
    task->vfork = NULL;
    task->blocked = task->pending = task->waiting = 0;
    list_init(&task->queue);
    // TODO: think about whether it would be a good idea to inherit fs_info

    current = task;
    return 0;
}

extern int console_major;
extern int console_minor;
void set_console_device(int major, int minor) {
    console_major = major;
    console_minor = minor;
}

int create_stdio(const char *file, int major, int minor) {
    struct fd *fd = generic_open(file, O_RDWR_, 0);
    // (fd->type: what generic_open found there. fd->stat is the adhoc fs's
    // and stays zero for a file opened by path, which sent every console and
    // pty here to the fallback below: a terminal without a path, so no
    // ttyname() -- tmux and screen said "not a terminal", ish-arm64#20.)
    if (!IS_ERR(fd) && fd->type != S_IFCHR) {
        // opened a regular file instead of a char device (e.g. realfs
        // can't create device nodes), so close it and use fallback
        fd_close(fd);
        fd = ERR_PTR(_ENOENT);
    }
    if (IS_ERR(fd)) {
        // fallback to adhoc files for stdio
        fd = adhoc_fd_create(NULL);
        fd->stat.rdev = dev_make(major, minor);
        fd->stat.mode = S_IFCHR | S_IRUSR;
        fd->flags = O_RDWR_;
        int err = dev_open(major, minor, DEV_CHAR, fd);
        if (err < 0)
            return err;
    }

    fd->refcount = 0;
    current->files->files[0] = fd_retain(fd);
    current->files->files[1] = fd_retain(fd);
    current->files->files[2] = fd_retain(fd);
    return 0;
}

struct fd *open_fd_from_actual_fd(int fd_no) {
    struct fd *fd = adhoc_fd_create(&realfs_fdops);
    if (fd == NULL) {
        return NULL;
    }
    fd->real_fd = fd_no;
    fd->dir = NULL;
    // Populate stat from host fd so guest fstat() returns valid metadata.
    // Node.js (libuv) calls fstat on stdout/stderr to determine if it's a
    // TTY, pipe, or file — all-zero stat causes console.log to silently fail.
    struct stat real_stat;
    if (fstat(fd_no, &real_stat) == 0) {
        fd->stat.mode = real_stat.st_mode;
        fd->stat.rdev = dev_fake_from_real(real_stat.st_rdev);
        // The host's number, so that stdout and stderr on one file are one
        // here too, on a device of its own: it means nothing next to the
        // numbers adhoc_fd_create() gives. (A host without one: that stays.)
        if (real_stat.st_ino != 0) {
            fd->stat.dev = dev_make(0, 16);
            fd->stat.inode = real_stat.st_ino;
        }
        fd->stat.size = real_stat.st_size;
        // On macOS, piped/redirected fds may appear as sockets (S_IFSOCK).
        // Guest programs (especially Node.js/libuv) don't recognize sockets
        // as valid stdio types and fail to initialize stdout/stderr handles.
        // Report sockets as character devices (S_IFCHR) which is what Linux
        // shows for TTY fds. This allows node's libuv uv_guess_handle() to
        // detect them as TTY-like (when combined with isatty/TCGETS support)
        // or fall back to a generic stream.
        // Make guest see TTY-like char device when host fd is a socket
        // (macOS piped stdio) or an actual TTY (terminal).
        if (S_ISSOCK(fd->stat.mode) || isatty(fd_no)) {
            fd->stat.mode = S_IFCHR | 0620;
            fd->stat.rdev = dev_make(TTY_PSEUDO_SLAVE_MAJOR, 0);
        }
    }
    return fd;
}

int create_piped_stdio() {
    if (!(current->files->files[0] = open_fd_from_actual_fd(STDIN_FILENO))) {
        return -1;
    }
    if (!(current->files->files[1] = open_fd_from_actual_fd(STDOUT_FILENO))) {
        return -1;
    }
    if (!(current->files->files[2] = open_fd_from_actual_fd(STDERR_FILENO))) {
        return -1;
    }
    return 0;
}
