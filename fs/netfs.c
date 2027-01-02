// netfs — filesystem served by host callbacks, read-only or (when the host
// says so) read-write. See fs/netfs.h for the contract; the design is
// docs/internal/network-mount-design.md §3-A in the Minis app repository.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "kernel/signal.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/netfs.h"
#include "fs/poll.h"
#include "fs/proc.h"
#include "fs/real.h"
#include "fs/stat.h"
#include "util/list.h"
#include "util/sync.h"
#include "misc.h"

#define NETFS_MAGIC 0x6e657466 // "netf"

// MARK: - Host callbacks

static lock_t host_lock = LOCK_INITIALIZER;
static struct netfs_host_ops host;
static bool host_set;

int netfs_set_host_ops(const struct netfs_host_ops *ops) {
    if (ops != NULL && (ops->abi != NETFS_HOST_ABI || ops->size < sizeof(struct netfs_host_ops)))
        return _EINVAL;
    lock(&host_lock);
    if (ops == NULL) {
        host_set = false;
    } else {
        host = *ops;
        host_set = true;
    }
    unlock(&host_lock);
    return 0;
}

// A copy of the table, or false when none is registered.
static bool host_get(struct netfs_host_ops *out) {
    lock(&host_lock);
    bool ok = host_set;
    if (ok)
        *out = host;
    unlock(&host_lock);
    return ok;
}

// MARK: - Mount registry (for /proc/fs/netfs)

struct netfs_mount {
    uint64_t handle;
    uint64_t dev;
    char name[MAX_NAME];
    struct list link;
};

static lock_t registry_lock = LOCK_INITIALIZER;
static struct list registry = LIST_INITIALIZER(registry);
static uint64_t next_dev = 1;

static struct netfs_mount *mount_data(struct mount *mount) {
    return (struct netfs_mount *) mount->data;
}

// MARK: - Tracing (/proc/fs/netfs_trace, off by default)

// One dmesg line per host call and per open/close when on. For diagnosing
// hangs and reference problems on a device; costs one flag test when off.
static bool netfs_trace;


static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

#define NETFS_TRACE(fmt, ...) do { \
    if (netfs_trace) \
        printk("netfs-trace: pid=%d " fmt "\n", current ? current->pid : -1, ##__VA_ARGS__); \
} while (0)

// MARK: - Calls into the host

static uint64_t next_call_id = 1;

struct host_call {
    uint64_t id;
    sigset_t old_mask;
    const char *op;
    const char *path;
    uint64_t started_ms;
};

// Whether the task is being killed, as opposed to exiting on its own.
// exit()/exit_group() also set doing_group_exit and queue SIGKILL to every
// thread of the group - the caller included - so task_fatal_signal_pending
// is true for a plain exit too. The exit status tells them apart: a signal
// death leaves the signal in its low 7 bits, exit(n) leaves them 0. Without
// this a file the process never closed itself - `(cmd) > f`, `a | b > f` -
// was closed by do_exit with its upload skipped, and the write was lost
// while the shell reported success. [TEST-261125-NETMOUNT-RW-VPHONE]
static bool task_being_killed(struct task *task) {
    struct tgroup *group = task->group;
    if (group != NULL && group->doing_group_exit)
        return (group->group_exit_code & 0x7f) != 0;
    return task_fatal_signal_pending(task);
}

// Returns _EINTR (and sets nothing up) when the thread is being killed
// (task_being_killed): one cancelled call must not be followed by a fresh,
// uncancelled one. path_normalize ignores errors of intermediate components,
// so `cat a/b/c` would otherwise go on to the next lookup after its first
// call was cancelled and block a full host deadline again.
static int call_begin(struct host_call *c, const char *op, const char *path) {
    c->id = __atomic_add_fetch(&next_call_id, 1, __ATOMIC_RELAXED);
    c->op = op;
    c->path = path;
    c->started_ms = netfs_trace ? now_ms() : 0;
    // SIGUSR1 is how iSH interrupts a thread's host syscall. A host call may
    // be running on a foreign stack (cgo), and iSH's handler has no
    // SA_ONSTACK, so keep it pending until the call is over. Cancellation
    // goes through host.cancel instead.
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &c->old_mask);
    if (current == NULL)
        return 0;
    // Publish first, then look: see task_fatal_signal_pending.
    atomic_store_explicit(&current->netfs_call, c->id, memory_order_seq_cst);
    if (task_being_killed(current)) {
        atomic_store_explicit(&current->netfs_call, 0, memory_order_release);
        pthread_sigmask(SIG_SETMASK, &c->old_mask, NULL);
        NETFS_TRACE("%s %s call=%llu skipped: fatal signal pending", op, path, (unsigned long long) c->id);
        return _EINTR;
    }
    NETFS_TRACE("%s %s call=%llu begin", op, path, (unsigned long long) c->id);
    return 0;
}

static void call_end(struct host_call *c, int err) {
    if (current != NULL)
        atomic_store_explicit(&current->netfs_call, 0, memory_order_release);
    pthread_sigmask(SIG_SETMASK, &c->old_mask, NULL);
    NETFS_TRACE("%s %s call=%llu end err=%d %llums", c->op, c->path, (unsigned long long) c->id, err,
                (unsigned long long) (netfs_trace ? now_ms() - c->started_ms : 0));
}

void netfs_cancel_task_call(struct task *task) {
    uint64_t id = atomic_load_explicit(&task->netfs_call, memory_order_acquire);
    if (id == 0)
        return;
    struct netfs_host_ops ops;
    if (host_get(&ops) && ops.cancel != NULL)
        ops.cancel(id);
}

// The host's per-session context when it set one (agent tool calls), else the
// POSIX session: a terminal is its own session, so its commands share a
// budget too (ADDENDUM_7 P1-3). Bit 63 keeps the two key spaces apart.
static uint64_t budget_key(void) {
    if (current == NULL || current->group == NULL)
        return 0;
    if (current->group->fs_context != 0)
        return current->group->fs_context;
    return (1ULL << 63) | (uint32_t) current->group->sid;
}

// Host errno (positive, Linux numbering) → iSH's negative form.
static int from_host(int err) {
    return err > 0 ? -err : err;
}

// MARK: - Writable switch

// Whether the host lets this mount be written now. A Go call, so SIGUSR1 is
// kept pending around it like around every host call (see call_begin).
static bool mount_writable(struct mount *mount) {
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.writable == NULL || mount_data(mount) == NULL)
        return false;
    sigset_t usr1, old;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &old);
    bool ok = ops.writable(mount_data(mount)->handle) != 0;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return ok;
}

bool netfs_guard_should_abort(void) {
    if (current == NULL)
        return false;
    return task_fatal_signal_pending(current);
}

// The host's delete confirmation for op on path (inside the mount). 0 to go
// ahead, _EPERM when refused, _EINTR when the task is killed meanwhile.
static int guard_check(struct mount *mount, int op, const char *path, bool is_dir) {
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.guard == NULL)
        return 0;
    char guest[MAX_PATH];
    if (snprintf(guest, sizeof(guest), "%s%s", mount->point, path) >= (int) sizeof(guest))
        return _ENAMETOOLONG;
    uint64_t ctx = (current != NULL && current->group != NULL) ? current->group->fs_context : 0;
    int verdict = ops.guard(mount_data(mount)->handle, op, guest, is_dir, ctx);
    NETFS_TRACE("guard op=%d %s -> %d", op, guest, verdict);
    if (verdict >= 0)
        return 0;
    if (verdict == NETFS_GUARD_INTERRUPTED)
        return _EINTR;
    return _EPERM;
}

// MARK: - Replacing a file in place [FIX-261126-NETMOUNT-FOLLOWUP]
//
// busybox cp onto an existing file opens it O_CREAT|O_EXCL, gets EEXIST,
// unlinks it and creates it again. Done literally, the server's file is
// DELETEd before the new content is even read, so an upload that fails
// afterwards loses both, and the delete confirmation asks about a "delete"
// that is really a replacement.
//
// So an unlink that comes right after the same process was refused that
// O_EXCL create of the same path is held back: the guard is asked about a
// replacement (as mv onto an existing name is), the server is not touched,
// and when the same process creates the path again within the window, that
// file replaces the old one through the usual upload-then-rename - the old
// file stays on the server until the new content is complete, and stays
// there if the upload fails. Anything else that could notice the file still
// being there - any other operation on that path or a listing of its
// folder, by anyone - and the window running out (a timer thread) all carry
// the held-back unlink out first, so to every observer it behaves as an
// unlink that happened. A plain rm never matches (no refused create before
// it) and deletes at once, as before.

#define NETFS_REPLACE_WINDOW_MS 2000
#define NETFS_REPLACE_SLOTS 16

enum { PENDING_FREE, PENDING_EXCL_REFUSED, PENDING_UNLINK_HELD };

struct pending_replace {
    int state;
    uint64_t handle;
    pid_t_ tgid;
    uint64_t at_ms;
    char path[MAX_PATH];
    struct netfs_host_attr attr; // the file as it was when the unlink was held
};

static lock_t pending_lock = LOCK_INITIALIZER;
static struct pending_replace pending[NETFS_REPLACE_SLOTS];

static pid_t_ current_tgid(void) {
    return current != NULL ? current->tgid : 0;
}

static bool pending_expired(const struct pending_replace *p, uint64_t now) {
    return now - p->at_ms > NETFS_REPLACE_WINDOW_MS;
}

// The slot for (handle, tgid, path) in state, or -1. Under pending_lock.
static int pending_find(int state, uint64_t handle, pid_t_ tgid, const char *path) {
    for (int i = 0; i < NETFS_REPLACE_SLOTS; i++) {
        struct pending_replace *p = &pending[i];
        if (p->state == state && p->handle == handle && p->tgid == tgid && strcmp(p->path, path) == 0)
            return i;
    }
    return -1;
}

// The process was refused an O_CREAT|O_EXCL create of path (it exists).
static void pending_note_excl_refused(struct mount *mount, const char *path) {
    if (current == NULL)
        return;
    uint64_t now = now_ms();
    lock(&pending_lock);
    int slot = pending_find(PENDING_EXCL_REFUSED, mount_data(mount)->handle, current_tgid(), path);
    for (int i = 0; slot < 0 && i < NETFS_REPLACE_SLOTS; i++) {
        if (pending[i].state == PENDING_FREE ||
                (pending[i].state == PENDING_EXCL_REFUSED && pending_expired(&pending[i], now)))
            slot = i;
    }
    if (slot >= 0) { // all slots busy with held unlinks: no deferral this time
        struct pending_replace *p = &pending[slot];
        p->state = PENDING_EXCL_REFUSED;
        p->handle = mount_data(mount)->handle;
        p->tgid = current_tgid();
        p->at_ms = now;
        strncpy(p->path, path, sizeof(p->path) - 1);
        p->path[sizeof(p->path) - 1] = '\0';
    }
    unlock(&pending_lock);
}

// Whether unlink(path) is the middle step of a replacement: this process
// was just refused creating path exclusively. Returns the slot, or -1.
static int pending_unlink_is_replace(struct mount *mount, const char *path) {
    if (current == NULL)
        return -1;
    lock(&pending_lock);
    int slot = pending_find(PENDING_EXCL_REFUSED, mount_data(mount)->handle, current_tgid(), path);
    if (slot >= 0 && pending_expired(&pending[slot], now_ms())) {
        pending[slot].state = PENDING_FREE;
        slot = -1;
    }
    unlock(&pending_lock);
    return slot;
}

static void *pending_timer(void *arg);

// Holds the unlink back (the guard already said yes to a replacement).
static void pending_hold_unlink(int slot, const char *path, const struct netfs_host_attr *attr) {
    lock(&pending_lock);
    struct pending_replace *p = &pending[slot];
    if (p->state == PENDING_EXCL_REFUSED && strcmp(p->path, path) == 0) {
        p->state = PENDING_UNLINK_HELD;
        p->at_ms = now_ms();
        p->attr = *attr;
    }
    unlock(&pending_lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, pending_timer, NULL) == 0)
        pthread_detach(thread);
}

// The same process creates the path again: the held unlink becomes a
// replacement. *attr is the file as it was (what the upload expects).
static bool pending_take_replacement(struct mount *mount, const char *path, struct netfs_host_attr *attr) {
    if (current == NULL)
        return false;
    bool taken = false;
    lock(&pending_lock);
    int slot = pending_find(PENDING_UNLINK_HELD, mount_data(mount)->handle, current_tgid(), path);
    if (slot >= 0 && !pending_expired(&pending[slot], now_ms())) {
        *attr = pending[slot].attr;
        pending[slot].state = PENDING_FREE;
        taken = true;
    }
    unlock(&pending_lock);
    return taken;
}

static bool path_in_dir(const char *path, const char *dir) {
    const char *slash = strrchr(path, '/');
    size_t parent_len = slash != NULL ? (size_t) (slash - path) : 0;
    return strlen(dir) == parent_len && strncmp(path, dir, parent_len) == 0;
}

// Carries out held unlinks that must not wait any longer: those past the
// window, those of `path` (any process), and with `dir` those of its
// entries. handle 0: every mount. The DELETE asks nothing more: the guard
// already allowed the replacement it was part of.
static void pending_settle(uint64_t handle, const char *path, const char *dir) {
    struct pending_replace due[NETFS_REPLACE_SLOTS];
    int n = 0;
    uint64_t now = now_ms();
    lock(&pending_lock);
    for (int i = 0; i < NETFS_REPLACE_SLOTS; i++) {
        struct pending_replace *p = &pending[i];
        if (p->state == PENDING_FREE || (handle != 0 && p->handle != handle))
            continue;
        bool expired = pending_expired(p, now);
        if (p->state == PENDING_EXCL_REFUSED) {
            if (expired)
                p->state = PENDING_FREE;
            continue;
        }
        if (expired || (path != NULL && strcmp(p->path, path) == 0) || (dir != NULL && path_in_dir(p->path, dir))) {
            due[n++] = *p;
            p->state = PENDING_FREE;
        }
    }
    unlock(&pending_lock);
    if (n == 0)
        return;
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.unlink == NULL)
        return;
    for (int i = 0; i < n; i++) {
        struct host_call c;
        if (call_begin(&c, "unlink-held", due[i].path) < 0)
            continue; // the caller is being killed: the file stays
        int err = from_host(ops.unlink(due[i].handle, due[i].path, c.id, 0));
        call_end(&c, err);
        if (err < 0 && err != _ENOENT)
            printk("netfs: held-back unlink of %s failed: %d\n", due[i].path, err);
    }
}

// The window's end for a held unlink nobody came back for.
static void *pending_timer(void *UNUSED(arg)) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (NETFS_REPLACE_WINDOW_MS % 1000 + 100) * 1000000L};
    ts.tv_sec = NETFS_REPLACE_WINDOW_MS / 1000;
    nanosleep(&ts, NULL);
    pending_settle(0, NULL, NULL);
    return NULL;
}

static void settle_path(struct mount *mount, const char *path) {
    pending_settle(mount_data(mount)->handle, path, NULL);
}

// MARK: - Attributes

// FNV-1a over the path inside the mount: unique and stable within a mount,
// which is all the inode table needs (fs/inode.c keys on mount + ino).
static ino_t path_ino(const char *path) {
    if (path[0] == '\0')
        return 1;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const unsigned char *p = (const unsigned char *) path; *p; p++) {
        h ^= *p;
        h *= 0x100000001b3ULL;
    }
    return h <= 1 ? h + 2 : h;
}

static void fill_stat(struct mount *mount, const char *path, const struct netfs_host_attr *attr,
                      bool writable, struct statbuf *stat) {
    memset(stat, 0, sizeof(*stat));
    stat->dev = mount_data(mount)->dev;
    stat->inode = path_ino(path);
    // Forced, whatever the server says: nothing here is executable unless
    // the host keeps a mode for the file (FEAT-261209-22, chmod).
    if (writable)
        stat->mode = attr->is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    else
        stat->mode = attr->is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    if (!attr->is_dir && path[0] != '\0') {
        struct netfs_host_ops ops;
        if (host_get(&ops) && ops.get_mode != NULL) {
            int kept = ops.get_mode(mount_data(mount)->handle, path, budget_key());
            if (kept >= 0) {
                stat->mode = S_IFREG | ((mode_t_) kept & 07777);
                if (!writable)
                    stat->mode &= ~0222;
            }
        }
    }
    stat->nlink = attr->is_dir ? 2 : 1;
    stat->size = attr->is_dir ? 0 : attr->size;
    stat->blksize = 4096;
    stat->blocks = (stat->size + 511) / 512;
    stat->mtime = stat->ctime = stat->atime = (dword_t) attr->mtime_sec;
    stat->mtime_nsec = stat->ctime_nsec = stat->atime_nsec = (dword_t) attr->mtime_nsec;
}

static int host_stat_as(struct mount *mount, const char *path, struct netfs_host_attr *attr, bool walk) {
    if (path[0] == '\0') {
        // The mount root is answered locally: `ls -l /var/minis/mounts`
        // must never wait on a server.
        memset(attr, 0, sizeof(*attr));
        attr->is_dir = true;
        return 0;
    }
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENOTCONN;
    struct host_call c;
    int err = call_begin(&c, "stat", path);
    if (err < 0)
        return err;
    err = from_host((walk && ops.stat_walk != NULL ? ops.stat_walk : ops.stat)
                    (mount_data(mount)->handle, path, c.id, budget_key(), attr));
    call_end(&c, err);
    return err;
}

static int host_stat(struct mount *mount, const char *path, struct netfs_host_attr *attr) {
    return host_stat_as(mount, path, attr, false);
}

// MARK: - fs_ops

static int netfs_fs_mount(struct mount *mount) {
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENODEV;
    struct netfs_mount *nm = calloc(1, sizeof(*nm));
    if (nm == NULL)
        return _ENOMEM;
    int err = from_host(ops.attach(mount->source, mount->info, &nm->handle));
    if (err < 0) {
        free(nm);
        return err;
    }
    const char *slash = strrchr(mount->point, '/');
    strncpy(nm->name, slash ? slash + 1 : mount->point, sizeof(nm->name) - 1);
    lock(&registry_lock);
    nm->dev = 0x6e657400 + next_dev++;
    list_add_tail(&registry, &nm->link);
    unlock(&registry_lock);
    mount->data = nm;
    return 0;
}

static int netfs_fs_umount(struct mount *mount) {
    struct netfs_mount *nm = mount_data(mount);
    if (nm == NULL)
        return 0;
    lock(&registry_lock);
    list_remove(&nm->link);
    unlock(&registry_lock);
    struct netfs_host_ops ops;
    if (host_get(&ops) && ops.detach != NULL)
        ops.detach(nm->handle);
    free(nm);
    mount->data = NULL;
    return 0;
}

static int netfs_fs_statfs(struct mount *UNUSED(mount), struct statfsbuf *stat) {
    memset(stat, 0, sizeof(*stat));
    stat->type = NETFS_MAGIC;
    stat->bsize = 4096;
    stat->namelen = 255;
    stat->frsize = 4096;
    return 0;
}

struct netfs_file {
    char path[MAX_PATH];
    struct netfs_host_attr attr;
    // directories: the listing, taken once at open
    struct netfs_host_dirent *entries;
    size_t count;
    size_t pos;
    bool writable; // the mount, as it was at open (for fstat's mode)

    // [FEAT-261125-NETMOUNT-RW] Opened for writing: the content lives in
    // stage_fd (an unlinked local file) and goes up whole on close / fsync.
    int stage_fd;   // -1 when not writing
    int accmode;    // O_RDONLY_ / O_WRONLY_ / O_RDWR_
    bool dirty;     // stage differs from the server
    struct netfs_host_expect expect;
    // [FIX-261126-NETMOUNT-FOLLOWUP] The opener's stderr, held for close: an
    // upload that fails there is reported on it (shells ignore close()'s
    // result). Held from open because the descriptor table may be locked by
    // the time a dying process closes this file.
    struct fd *err_fd;

    // [FIX-261212-18] Open for writing: on staged_files, so a chmod of its
    // path before the first upload (the server has no such file yet) can
    // be kept here and applied after the upload instead of failing ENOENT.
    struct list staged_link;
    bool staged_listed;
    // [FIX-270102-04] What a mapping of this file shows (netfs_mmap_file), got
    // with the first one; snapshot_lock.
    struct fd *snapshot;
    uint64_t handle;    // the mount's, for matching a path to this file
    int pending_mode;   // -1: none
};

static lock_t staged_lock = LOCK_INITIALIZER;
static struct list staged_files = LIST_INITIALIZER(staged_files);

extern const struct fd_ops netfs_fdops;

// An unlinked temp file in $TMPDIR: nothing is left behind, whatever
// happens to the process.
// *ro_fd, if asked for: the same file, open for reading only.
static int stage_create(int *ro_fd) {
    const char *dir = getenv("TMPDIR");
    if (dir == NULL || dir[0] == '\0')
        dir = "/tmp";
    char tmpl[MAX_PATH];
    size_t len = strlen(dir);
    if (snprintf(tmpl, sizeof(tmpl), "%s%snetfs-stage-XXXXXX", dir, (len > 0 && dir[len - 1] == '/') ? "" : "/")
            >= (int) sizeof(tmpl))
        return _ENAMETOOLONG;
    int fd = mkstemp(tmpl);
    if (fd < 0)
        return errno_map();
    if (ro_fd != NULL && (*ro_fd = open(tmpl, O_RDONLY)) < 0) {
        int err = errno_map();
        close(fd);
        unlink(tmpl);
        return err;
    }
    unlink(tmpl);
    return fd;
}

static int64_t stage_size(struct netfs_file *file) {
    struct stat st;
    if (fstat(file->stage_fd, &st) < 0)
        return errno_map();
    return st.st_size;
}

// Uploads the staging file if it changed. Not while the task is being
// killed: a cut-off copy must not replace the server's file.
static int stage_flush(struct mount *mount, struct netfs_file *file) {
    if (file->stage_fd < 0 || !file->dirty)
        return 0;
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.put == NULL)
        return _ENOTCONN;
    int64_t size = stage_size(file);
    if (size < 0)
        return (int) size;
    struct host_call c;
    int err = call_begin(&c, "put", file->path);
    if (err < 0)
        return err;
    struct netfs_host_attr out = {0};
    err = from_host(ops.put(mount_data(mount)->handle, file->path, file->stage_fd, (uint64_t) size,
                            &file->expect, c.id, budget_key(), &out));
    call_end(&c, err);
    if (err < 0)
        return err;
    file->dirty = false;
    file->attr = out;
    file->attr.is_dir = false;
    file->expect = (struct netfs_host_expect) {
        .check = 1, .exists = 1, .size = out.size, .mtime_sec = out.mtime_sec, .mtime_nsec = out.mtime_nsec,
    };
    // [FIX-261212-18] A mode set while the file existed only here.
    lock(&staged_lock);
    int mode = file->pending_mode;
    file->pending_mode = -1;
    unlock(&staged_lock);
    if (mode >= 0 && ops.set_mode != NULL) {
        int merr = from_host(ops.set_mode(mount_data(mount)->handle, file->path, budget_key(), (uint32_t) mode));
        NETFS_TRACE("put %s: pending mode %o -> %d", file->path, mode, merr);
    }
    return 0;
}

static void stage_close(struct netfs_file *file) {
    if (file->stage_fd >= 0)
        close(file->stage_fd);
    file->stage_fd = -1;
}

// Fills a fresh staging file with the server's copy of path; *attr becomes
// the version fetched (what a later put expects to find).
static int stage_fetch(struct mount *mount, const char *path, int stage_fd, struct netfs_host_attr *attr) {
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.fetch == NULL)
        return _ENOTCONN;
    struct host_call c;
    int err = call_begin(&c, "fetch", path);
    if (err < 0)
        return err;
    struct netfs_host_attr out = {0};
    err = from_host(ops.fetch(mount_data(mount)->handle, path, stage_fd, NETFS_STAGE_FETCH_LIMIT,
                              c.id, budget_key(), &out));
    call_end(&c, err);
    if (err < 0)
        return err;
    *attr = out;
    attr->is_dir = false;
    return 0;
}

static struct fd *netfs_open_for_write(struct mount *mount, const char *path, int flags);

static struct fd *netfs_fs_open(struct mount *mount, const char *path, int flags, int UNUSED(mode)) {
    if ((flags & O_ACCMODE_) != O_RDONLY_ || (flags & O_TRUNC_)) {
        if (!mount_writable(mount))
            return ERR_PTR(_EROFS);
        return netfs_open_for_write(mount, path, flags);
    }
    bool create = (flags & O_CREAT_) != 0;
    settle_path(mount, path);
    struct netfs_file *file = calloc(1, sizeof(*file));
    if (file == NULL)
        return ERR_PTR(_ENOMEM);
    file->stage_fd = -1;
    file->accmode = O_RDONLY_;
    strncpy(file->path, path, sizeof(file->path) - 1);
    int err = host_stat(mount, path, &file->attr);
    if (create && (err == _ENOENT || (err == 0 && (flags & O_EXCL_)))) {
        // O_RDONLY | O_CREAT creates the file: a write.
        free(file);
        if (!mount_writable(mount))
            return ERR_PTR(_EROFS);
        return netfs_open_for_write(mount, path, flags);
    }
    if (err < 0)
        goto fail;
    file->writable = mount_writable(mount);
    if (file->attr.is_dir) {
        // A held unlink of an entry must not be listed as still there.
        pending_settle(mount_data(mount)->handle, NULL, path);
        struct netfs_host_ops ops;
        if (!host_get(&ops)) {
            err = _ENOTCONN;
            goto fail;
        }
        struct host_call c;
        err = call_begin(&c, "readdir", path);
        if (err < 0)
            goto fail;
        err = from_host(ops.readdir(mount_data(mount)->handle, path, c.id, budget_key(),
                                    &file->entries, &file->count));
        call_end(&c, err);
        if (err < 0)
            goto fail;
    }
    struct fd *fd = fd_create(&netfs_fdops);
    if (fd == NULL) {
        err = _ENOMEM;
        goto fail;
    }
    fd->fs_data = file;
    // Take the inode reference here so generic_openat does not hold the
    // global inodes_lock across our fstat (see fs/generic.c).
    fd->inode = inode_get(mount, path_ino(path));
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    NETFS_TRACE("open %s ok fd=%p", path, (void *) fd);
    return fd;
fail:
    NETFS_TRACE("open %s failed err=%d", path, err);
    if (file->entries != NULL) {
        struct netfs_host_ops ops;
        if (host_get(&ops))
            ops.free_dirents(file->entries);
    }
    free(file);
    return ERR_PTR(err);
}

// 0 when the folder path is in exists.
static int parent_check(struct mount *mount, const char *path) {
    char dir[MAX_PATH];
    strncpy(dir, path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    char *slash = strrchr(dir, '/');
    if (slash == NULL || slash == dir)
        return 0;   // the mount's own root
    *slash = '\0';
    struct netfs_host_attr attr;
    int err = host_stat_as(mount, dir, &attr, true);
    if (err < 0)
        return err;
    return attr.is_dir ? 0 : _ENOTDIR;
}

// [FEAT-261125-NETMOUNT-RW] A file opened for writing (the mount is
// writable): staged locally, uploaded on close / fsync.
static struct fd *netfs_open_for_write(struct mount *mount, const char *path, int flags) {
    struct netfs_file *file = calloc(1, sizeof(*file));
    if (file == NULL)
        return ERR_PTR(_ENOMEM);
    file->stage_fd = -1;
    file->pending_mode = -1;
    file->writable = true;
    file->accmode = flags & O_ACCMODE_;
    strncpy(file->path, path, sizeof(file->path) - 1);
    // [FIX-261126-NETMOUNT-FOLLOWUP] cp's create after its held-back unlink:
    // a new, empty file that replaces the old one when it is uploaded.
    struct netfs_host_attr replaced;
    bool replacing = (flags & O_CREAT_) && pending_take_replacement(mount, path, &replaced);
    int err = 0;
    bool exists;
    if (replacing) {
        file->attr = replaced;
        exists = true;
        flags |= O_TRUNC_;
    } else {
        settle_path(mount, path);
        err = host_stat(mount, path, &file->attr);
        exists = err == 0;
    }
    if (err < 0 && !(err == _ENOENT && (flags & O_CREAT_)))
        goto fail;
    if (exists && !replacing && (flags & O_CREAT_) && (flags & O_EXCL_)) {
        pending_note_excl_refused(mount, path);
        err = _EEXIST;
        goto fail;
    }
    if (exists && file->attr.is_dir) {
        err = _EISDIR;
        goto fail;
    }
    if (path[0] == '\0') {
        err = _EISDIR;
        goto fail;
    }
    if (!exists) {
        // [FIX-270102-04] The folder has to be there. The upload makes missing
        // ones on its own (rclone's WebDAV PUT), so a write into a folder that
        // does not exist succeeded, and the folder stayed unseen for a while:
        // git tries the write first and makes the folder only when that says
        // ENOENT, then found it both there and not.
        err = parent_check(mount, path);
        if (err < 0)
            goto fail;
    }
    file->stage_fd = stage_create(NULL);
    if (file->stage_fd < 0) {
        err = file->stage_fd;
        file->stage_fd = -1;
        goto fail;
    }
    if (exists) {
        file->expect = (struct netfs_host_expect) {
            .check = 1, .exists = 1, .size = file->attr.size,
            .mtime_sec = file->attr.mtime_sec, .mtime_nsec = file->attr.mtime_nsec,
        };
        if (!(flags & O_TRUNC_) && file->attr.size > 0) {
            // Changing part of the file or appending: start from its content.
            err = stage_fetch(mount, path, file->stage_fd, &file->attr);
            if (err < 0)
                goto fail;
            file->expect.size = file->attr.size;
            file->expect.mtime_sec = file->attr.mtime_sec;
            file->expect.mtime_nsec = file->attr.mtime_nsec;
        }
    } else {
        // A new file: it must still not exist when it goes up.
        file->expect = (struct netfs_host_expect) {.check = 1, .exists = 0};
        memset(&file->attr, 0, sizeof(file->attr));
        file->attr.mtime_sec = (int64_t) time(NULL);
    }
    // Created or truncated: that alone changes the server's file.
    file->dirty = !exists || (flags & O_TRUNC_);
    if (flags & O_TRUNC_)
        file->attr.size = 0;
    if (current != NULL && current->files != NULL)
        file->err_fd = f_get_retained(2);
    struct fd *fd = fd_create(&netfs_fdops);
    if (fd == NULL) {
        err = _ENOMEM;
        goto fail;
    }
    fd->fs_data = file;
    file->handle = mount_data(mount)->handle;
    lock(&staged_lock);
    list_add_tail(&staged_files, &file->staged_link);
    file->staged_listed = true;
    unlock(&staged_lock);
    fd->inode = inode_get(mount, path_ino(path));
    if (fd->inode == NULL) {
        fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    NETFS_TRACE("open-write %s ok fd=%p exists=%d trunc=%d replacing=%d", path, (void *) fd, exists,
                (flags & O_TRUNC_) != 0, replacing);
    return fd;
fail:
    NETFS_TRACE("open-write %s failed err=%d", path, err);
    stage_close(file);
    if (file->err_fd != NULL)
        fd_close(file->err_fd);
    free(file);
    return ERR_PTR(err);
}

// [FIX-261212-18] A file created and still open here (not uploaded yet):
// its attributes as the open file has them. False when there is none.
static bool staged_attr(struct mount *mount, const char *path, struct netfs_host_attr *attr) {
    bool found = false;
    uint64_t handle = mount_data(mount)->handle;
    lock(&staged_lock);
    struct netfs_file *f;
    list_for_each_entry(&staged_files, f, staged_link) {
        if (f->handle == handle && f->stage_fd >= 0 && strcmp(f->path, path) == 0) {
            *attr = f->attr;
            int64_t size = stage_size(f);
            if (size >= 0)
                attr->size = (uint64_t) size;
            found = true;
            break;
        }
    }
    unlock(&staged_lock);
    return found;
}

static int stat_as(struct mount *mount, const char *path, struct statbuf *stat, bool walk) {
    settle_path(mount, path);
    struct netfs_host_attr attr;
    int err = host_stat_as(mount, path, &attr, walk);
    // [FIX-261212-18] stat (chmod's first step, ls) of a new file another
    // descriptor is still writing: it exists for this guest already.
    if (err == _ENOENT && staged_attr(mount, path, &attr))
        err = 0;
    if (err < 0)
        return err;
    fill_stat(mount, path, &attr, mount_writable(mount), stat);
    return 0;
}

static int netfs_fs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    return stat_as(mount, path, stat, false);
}

static int netfs_fs_stat_walk(struct mount *mount, const char *path, struct statbuf *stat) {
    return stat_as(mount, path, stat, true);
}

static int netfs_fs_fstat(struct fd *fd, struct statbuf *stat) {
    struct netfs_file *file = fd->fs_data;
    struct netfs_host_attr attr = file->attr;
    if (file->stage_fd >= 0) {
        int64_t size = stage_size(file);
        if (size >= 0)
            attr.size = (uint64_t) size;
    }
    fill_stat(fd->mount, file->path, &attr, file->writable, stat);
    return 0;
}

static int netfs_fs_getpath(struct fd *fd, char *buf) {
    struct netfs_file *file = fd->fs_data;
    strcpy(buf, file->path);
    return 0;
}

// MARK: - Changes by path [FEAT-261125-NETMOUNT-RW]
//
// Read-only mount: EROFS, as before. Writable: the host does it; deletes
// and replacements ask guard() first.

typedef int (*host_path_op)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key);

static int host_change(struct mount *mount, const char *op, const char *path, host_path_op fn) {
    if (fn == NULL)
        return _EPERM;
    struct host_call c;
    int err = call_begin(&c, op, path);
    if (err < 0)
        return err;
    err = from_host(fn(mount_data(mount)->handle, path, c.id, budget_key()));
    call_end(&c, err);
    return err;
}

static int netfs_fs_unlink(struct mount *mount, const char *path) {
    if (!mount_writable(mount))
        return _EROFS;
    settle_path(mount, path);
    struct netfs_host_attr attr;
    int err = host_stat(mount, path, &attr);
    if (err < 0)
        return err;
    if (attr.is_dir)
        return _EISDIR;
    // [FIX-261126-NETMOUNT-FOLLOWUP] cp replacing the file: asked as a
    // replacement, and the DELETE held back (see "Replacing a file in place").
    int replace_slot = pending_unlink_is_replace(mount, path);
    if (replace_slot >= 0) {
        if ((err = guard_check(mount, NETFS_GUARD_OP_REPLACE, path, false)) < 0)
            return err;
        pending_hold_unlink(replace_slot, path, &attr);
        NETFS_TRACE("unlink %s held back (replacement)", path);
        return 0;
    }
    if ((err = guard_check(mount, NETFS_GUARD_OP_UNLINK, path, false)) < 0)
        return err;
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENOTCONN;
    return host_change(mount, "unlink", path, ops.unlink);
}

static int netfs_fs_rmdir(struct mount *mount, const char *path) {
    if (!mount_writable(mount))
        return _EROFS;
    if (path[0] == '\0')
        return _EBUSY;
    settle_path(mount, path);
    pending_settle(mount_data(mount)->handle, NULL, path);
    struct netfs_host_attr attr;
    int err = host_stat(mount, path, &attr);
    if (err < 0)
        return err;
    if (!attr.is_dir)
        return _ENOTDIR;
    if ((err = guard_check(mount, NETFS_GUARD_OP_RMDIR, path, true)) < 0)
        return err;
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENOTCONN;
    return host_change(mount, "rmdir", path, ops.rmdir);
}

static int netfs_fs_mkdir(struct mount *mount, const char *path, mode_t_ UNUSED(mode)) {
    if (!mount_writable(mount))
        return _EROFS;
    settle_path(mount, path);
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENOTCONN;
    return host_change(mount, "mkdir", path, ops.mkdir);
}

static int netfs_fs_rename(struct mount *mount, const char *src, const char *dst) {
    if (!mount_writable(mount))
        return _EROFS;
    settle_path(mount, src);
    settle_path(mount, dst);
    struct netfs_host_attr from, to;
    int err = host_stat(mount, src, &from);
    if (err < 0)
        return err;
    err = host_stat(mount, dst, &to);
    if (err == 0) {
        // The destination is what gets lost.
        if ((err = guard_check(mount, NETFS_GUARD_OP_REPLACE, dst, to.is_dir)) < 0)
            return err;
    } else if (err != _ENOENT) {
        return err;
    }
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.rename == NULL)
        return _ENOTCONN;
    struct host_call c;
    err = call_begin(&c, "rename", src);
    if (err < 0)
        return err;
    err = from_host(ops.rename(mount_data(mount)->handle, src, dst, c.id, budget_key()));
    call_end(&c, err);
    return err;
}

// truncate(path, size): staged like an open for writing.
static int netfs_truncate_path(struct mount *mount, const char *path, off_t_ size) {
    if (size < 0)
        return _EINVAL;
    struct netfs_file file = {.stage_fd = -1, .writable = true, .accmode = O_WRONLY_};
    strncpy(file.path, path, sizeof(file.path) - 1);
    int err = host_stat(mount, path, &file.attr);
    if (err < 0)
        return err;
    if (file.attr.is_dir)
        return _EISDIR;
    if (file.attr.size == (uint64_t) size)
        return 0;
    file.stage_fd = stage_create(NULL);
    if (file.stage_fd < 0)
        return file.stage_fd;
    file.expect = (struct netfs_host_expect) {
        .check = 1, .exists = 1, .size = file.attr.size,
        .mtime_sec = file.attr.mtime_sec, .mtime_nsec = file.attr.mtime_nsec,
    };
    if (size > 0 && file.attr.size > 0) {
        err = stage_fetch(mount, path, file.stage_fd, &file.attr);
        if (err < 0)
            goto out;
        file.expect.size = file.attr.size;
        file.expect.mtime_sec = file.attr.mtime_sec;
        file.expect.mtime_nsec = file.attr.mtime_nsec;
    }
    if (ftruncate(file.stage_fd, size) < 0) {
        err = errno_map();
        goto out;
    }
    file.dirty = true;
    err = stage_flush(mount, &file);
out:
    stage_close(&file);
    return err;
}

// [FEAT-261209-22] chmod: kept by the host when it can (a regular file
// only); otherwise accepted and ignored as before.
static int netfs_set_mode(struct mount *mount, const char *path, mode_t_ mode) {
    struct netfs_host_ops ops;
    if (!host_get(&ops) || ops.set_mode == NULL || path[0] == '\0')
        return 0;
    struct netfs_host_attr attr;
    int err = host_stat(mount, path, &attr);
    if (err == _ENOENT) {
        // [FIX-261212-18] Created and still open, not uploaded yet: keep
        // the mode on the open file; stage_flush applies it after the put.
        bool kept = false;
        uint64_t handle = mount_data(mount)->handle;
        lock(&staged_lock);
        struct netfs_file *f;
        list_for_each_entry(&staged_files, f, staged_link) {
            if (f->handle == handle && f->stage_fd >= 0 && strcmp(f->path, path) == 0) {
                f->pending_mode = (int) (mode & 07777);
                kept = true;
            }
        }
        unlock(&staged_lock);
        if (kept)
            return 0;
    }
    if (err < 0)
        return err;
    if (attr.is_dir)
        return 0;
    return from_host(ops.set_mode(mount_data(mount)->handle, path, budget_key(), (uint32_t) (mode & 07777)));
}

static int netfs_fs_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (!mount_writable(mount))
        return _EROFS;
    settle_path(mount, path);
    if (attr.type == attr_size)
        return netfs_truncate_path(mount, path, attr.size);
    if (attr.type == attr_mode)
        return netfs_set_mode(mount, path, attr.mode);
    // Owners are not the server's to keep: accepted and ignored, so cp -p
    // and tar do not fail.
    return 0;
}

static int netfs_fs_fsetattr(struct fd *fd, struct attr attr) {
    struct netfs_file *file = fd->fs_data;
    // fchmod needs no write access to the file, only a writable mount.
    if (attr.type == attr_mode)
        return mount_writable(fd->mount) ? netfs_set_mode(fd->mount, file->path, attr.mode) : _EROFS;
    if (!file->writable || !mount_writable(fd->mount))
        return _EROFS;
    if (attr.type != attr_size)
        return 0;
    if (attr.size < 0)
        return _EINVAL;
    if (file->stage_fd < 0)
        return _EINVAL; // ftruncate on a read-only descriptor
    if (ftruncate(file->stage_fd, attr.size) < 0)
        return errno_map();
    file->dirty = true;
    return 0;
}

static int netfs_fs_utime(struct mount *mount, const char *path, struct timespec UNUSED(a), struct timespec UNUSED(b)) {
    // The server sets modification times itself: on an existing file this
    // is accepted and ignored, so `touch` does not fail. A missing file must
    // say ENOENT - busybox touch creates the file only after utimensat says
    // so.
    if (!mount_writable(mount))
        return _EROFS;
    settle_path(mount, path);
    struct netfs_host_attr attr;
    return host_stat(mount, path, &attr);
}

// No links, symlinks or device nodes on a network disk.
static int netfs_fs_2path_unsupported(struct mount *mount, const char *UNUSED(a), const char *UNUSED(b)) {
    return mount_writable(mount) ? _EPERM : _EROFS;
}
static int netfs_fs_mknod(struct mount *mount, const char *UNUSED(p), mode_t_ UNUSED(mode), dev_t_ UNUSED(dev)) {
    return mount_writable(mount) ? _EPERM : _EROFS;
}

// [FIX-261212-18] flock: there is no host file to lock, so a proxy file on
// this host stands for mount source + path (realfs_flock_keyed). Processes
// of this guest (and other ish processes on this computer) exclude each
// other; a lock does not reach the phone or another computer - WebDAV has
// no locks this mount uses. Before this, flock answered EBADF (the kernel's
// answer for a file system without .flock), which broke tools that lock.
static int netfs_fs_flock(struct fd *fd, int operation) {
    struct netfs_file *file = fd->fs_data;
    if (file == NULL || fd->mount == NULL)
        return _EBADF;
    char key[MAX_PATH * 2 + 16];
    snprintf(key, sizeof(key), "netfs\n%s\n%s", fd->mount->source ? fd->mount->source : "", file->path);
    return realfs_flock_keyed(fd, key, operation);
}

const struct fs_ops netfs = {
    .name = "netfs", .magic = NETFS_MAGIC,
    .mount = netfs_fs_mount,
    .umount = netfs_fs_umount,
    .statfs = netfs_fs_statfs,
    .open = netfs_fs_open,
    // No readlink: there are no symlinks here, and path_normalize skips the
    // call per component when it is NULL.
    .link = netfs_fs_2path_unsupported,
    .unlink = netfs_fs_unlink,
    .rmdir = netfs_fs_rmdir,
    .rename = netfs_fs_rename,
    .symlink = netfs_fs_2path_unsupported,
    .mknod = netfs_fs_mknod,
    .mkdir = netfs_fs_mkdir,
    .stat = netfs_fs_stat,
    .stat_walk = netfs_fs_stat_walk,
    .fstat = netfs_fs_fstat,
    .setattr = netfs_fs_setattr,
    .fsetattr = netfs_fs_fsetattr,
    .utime = netfs_fs_utime,
    .getpath = netfs_fs_getpath,
    .flock = netfs_fs_flock,
};

// MARK: - fd_ops

static ssize_t netfs_pread(struct fd *fd, void *buf, size_t size, off_t off) {
    struct netfs_file *file = fd->fs_data;
    if (file->attr.is_dir)
        return _EISDIR;
    if (off < 0)
        return _EINVAL;
    if (file->stage_fd >= 0) {
        if (file->accmode == O_WRONLY_)
            return _EBADF;
        ssize_t n = pread(file->stage_fd, buf, size, off);
        return n < 0 ? errno_map() : n;
    }
    if ((uint64_t) off >= file->attr.size || size == 0)
        return 0;
    struct netfs_host_ops ops;
    if (!host_get(&ops))
        return _ENOTCONN;
    size_t n = 0;
    struct host_call c;
    int err = call_begin(&c, "read", file->path);
    if (err < 0)
        return err;
    err = from_host(ops.read(mount_data(fd->mount)->handle, file->path, (uint64_t) off,
                                 buf, size, c.id, budget_key(), &n));
    call_end(&c, err);
    if (err < 0)
        return err;
    return (ssize_t) (n > size ? size : n);
}

// [FEAT-261125-NETMOUNT-RW] Writes go to the staging file.
static ssize_t netfs_pwrite(struct fd *fd, const void *buf, size_t size, off_t off) {
    struct netfs_file *file = fd->fs_data;
    if (file->stage_fd < 0 || file->accmode == O_RDONLY_)
        return _EBADF;
    if (off < 0)
        return _EINVAL;
    ssize_t n = pwrite(file->stage_fd, buf, size, off);
    if (n < 0)
        return errno_map();
    if (n > 0)
        file->dirty = true;
    return n;
}

static ssize_t netfs_write(struct fd *fd, const void *buf, size_t size) {
    struct netfs_file *file = fd->fs_data;
    if (file->stage_fd < 0 || file->accmode == O_RDONLY_)
        return _EBADF;
    off_t off = fd->offset;
    if (fd->flags & O_APPEND_) {
        int64_t end = stage_size(file);
        if (end < 0)
            return (ssize_t) end;
        off = (off_t) end;
    }
    ssize_t n = netfs_pwrite(fd, buf, size, off);
    if (n > 0)
        fd->offset = off + n;
    return n;
}

static int netfs_fsync(struct fd *fd) {
    struct netfs_file *file = fd->fs_data;
    if (file == NULL || file->stage_fd < 0)
        return 0;
    return stage_flush(fd->mount, file);
}

// [FEAT-261209-22] read(2) at the descriptor's offset. execve reads the #!
// line and the ELF header through fd->ops->read; with no read op a file that
// chmod made executable took the kernel down (NULL call in format_exec).
static ssize_t netfs_read(struct fd *fd, void *buf, size_t size) {
    ssize_t n = netfs_pread(fd, buf, size, (off_t) fd->offset);
    if (n > 0)
        fd->offset += n;
    return n;
}

static off_t_ netfs_lseek(struct fd *fd, off_t_ off, int whence) {
    struct netfs_file *file = fd->fs_data;
    if (file->attr.is_dir) {
        // getdents seeks back by one entry index (fs/dir.c)
        if (whence != LSEEK_SET || off < 0)
            return _EINVAL;
        file->pos = (size_t) off;
        return off;
    }
    uint64_t size = file->attr.size;
    if (file->stage_fd >= 0) {
        int64_t staged = stage_size(file);
        if (staged < 0)
            return (off_t_) staged;
        size = (uint64_t) staged;
    }
    int err = generic_seek(fd, off, whence, size);
    if (err < 0)
        return err;
    return fd->offset;
}

static int netfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct netfs_file *file = fd->fs_data;
    if (!file->attr.is_dir)
        return _ENOTDIR;
    if (file->pos >= file->count)
        return 0;
    struct netfs_host_dirent *d = &file->entries[file->pos++];
    char child[MAX_PATH];
    snprintf(child, sizeof(child), "%s/%s", file->path, d->name);
    entry->inode = path_ino(child);
    strncpy(entry->name, d->name, sizeof(entry->name) - 1);
    entry->name[sizeof(entry->name) - 1] = '\0';
    return 1;
}

static unsigned long netfs_telldir(struct fd *fd) {
    struct netfs_file *file = fd->fs_data;
    return file->pos;
}

static void netfs_seekdir(struct fd *fd, unsigned long pos) {
    struct netfs_file *file = fd->fs_data;
    file->pos = pos;
}

// Regular files and directories are always ready, as on Linux. Without this
// an fd with no poll op is never ready in iSH (fs/poll.c), and busybox's
// `read` builtin ppolls fd 0 before reading it: `read x < /netfs/file`
// blocked forever, and the process was later torn down without closing its
// fds, leaking a mount reference (umount EBUSY - phase 1 report §4-2).
static int netfs_poll(struct fd *UNUSED(fd)) {
    return POLL_READ | POLL_WRITE;
}

// [FIX-261126-NETMOUNT-FOLLOWUP] What a failed upload at close means, in
// words an agent reading the command's output can act on.
static const char *lost_write_reason(int err) {
    switch (err) {
    case _EBUSY: return "the provider is refusing requests (rate limit) - do not retry now";
    case _ESTALE: return "the file changed on the server since it was opened (conflict) - read it again and redo the change";
    case _EROFS: return "the network disk is read-only";
    case _ENOSPC: return "no space left on the server";
    case _EFBIG: return "the file is too large for the server";
    case _EACCES: case _EPERM: return "the server refused the write (no permission)";
    case _ETIMEDOUT: return "the server did not answer in time, or this command used up its network budget";
    case _ENOTCONN: return "the network disk is not connected";
    default: return "the upload failed";
    }
}

// Tells the closing process's stderr that its write did not reach the
// server: close() is where a network disk uploads, and shells ignore its
// result, so `echo x > f` otherwise succeeds silently. Best effort.
static void report_lost_write(struct mount *mount, struct netfs_file *file, int err) {
    struct fd *out = file->err_fd;
    if (out == NULL || out->ops == NULL || out->ops->write == NULL)
        return;
    char msg[MAX_PATH * 2 + 512];
    const char *name = mount_data(mount) != NULL ? mount_data(mount)->name : "";
    int len = snprintf(msg, sizeof(msg),
                       "netfs: %s%s: not saved to the network disk: %s (errno %d). The server's copy is unchanged; "
                       "details: cat /proc/fs/netfs/%s (last_write_error)\n",
                       mount->point, file->path, lost_write_reason(err), -err, name);
    if (len <= 0)
        return;
    if (len >= (int) sizeof(msg))
        len = (int) sizeof(msg) - 1;
    out->ops->write(out, msg, (size_t) len);
}

static int netfs_close(struct fd *fd) {
    struct netfs_file *file = fd->fs_data;
    if (file == NULL)
        return 0;
    NETFS_TRACE("close %s fd=%p dirty=%d", file->path, (void *) fd, file->dirty);
    // [FEAT-261125-NETMOUNT-RW] The upload happens here; its error is
    // close()'s (call_begin skips it when the task is being killed).
    int err = 0;
    if (file->stage_fd >= 0 && fd->mount != NULL)
        err = stage_flush(fd->mount, file);
    if (err < 0 && err != _EINTR && file->err_fd != NULL)
        report_lost_write(fd->mount, file, err);
    if (file->err_fd != NULL)
        fd_close(file->err_fd);
    file->err_fd = NULL;
    if (file->staged_listed) {
        lock(&staged_lock);
        list_remove(&file->staged_link);
        file->staged_listed = false;
        unlock(&staged_lock);
    }
    realfs_flock_proxy_close(fd);
    stage_close(file);
    if (file->snapshot != NULL)
        fd_close(file->snapshot);   // mappings of it hold their own
    if (file->entries != NULL) {
        struct netfs_host_ops ops;
        if (host_get(&ops))
            ops.free_dirents(file->entries);
        else
            free(file->entries); // host gone: best effort
    }
    free(file);
    fd->fs_data = NULL;
    return err;
}

// MARK: - mmap [FIX-270102-04] (OpenMinis#716)
//
// A mapping shows a local copy of the file, taken when it is made: what git
// (packs, its index), linkers, dlopen and everything else that maps a file
// to read it need. A private mapping may be written - that never reaches the
// file anyway.
//
// A shared mapping of a file that is open for writing stays refused (ENODEV,
// as FUSE does with direct_io): nothing here could carry what is stored into
// it to the server, or what others write into it, and SQLite's WAL index,
// LMDB and bbolt depend on both. They report the error; with a copy they
// would lose data.
//
// The copy is a file of its own with a host descriptor for reading only, so
// it outlives close() of the descriptor and mprotect() cannot make a shared
// mapping writable. Programs are still not executed from here: exec looks for
// .mmap, which stays unset.

struct netfs_snapshot {
    char path[MAX_PATH];   // for /proc/<pid>/maps
};

static ssize_t snapshot_pread(struct fd *fd, void *buf, size_t size, off_t off) {
    ssize_t n = pread(fd->real_fd, buf, size, off);
    return n < 0 ? errno_map() : n;
}

static int snapshot_close(struct fd *fd) {
    if (fd->real_fd >= 0)
        close(fd->real_fd);
    free(fd->fs_data);
    fd->fs_data = NULL;
    return 0;
}

static const struct fd_ops snapshot_fdops = {
    .pread = snapshot_pread,
    .mmap = realfs_mmap,
    .close = snapshot_close,
};

static int snapshot_getpath(struct fd *fd, char *buf) {
    strcpy(buf, ((struct netfs_snapshot *) fd->fs_data)->path);
    return 0;
}

// Not the netfs mount: a mapping does not keep that from being unmounted.
static const struct fs_ops snapshot_fs = {
    .getpath = snapshot_getpath,
};
static struct mount snapshot_mount = {
    .fs = &snapshot_fs,
    .point = "",
};

// Wraps host_fd (taken over, also on failure).
static struct fd *snapshot_wrap(struct fd *of, int host_fd) {
    struct netfs_snapshot *snap = calloc(1, sizeof(*snap));
    struct fd *fd = snap != NULL ? fd_create(&snapshot_fdops) : NULL;
    if (fd == NULL) {
        free(snap);
        close(host_fd);
        return ERR_PTR(_ENOMEM);
    }
    if (generic_getpath(of, snap->path) < 0)
        strcpy(snap->path, "[netfs]");
    fd->fs_data = snap;
    fd->real_fd = host_fd;
    fd->type = S_IFREG;
    mount_retain(&snapshot_mount);
    fd->mount = &snapshot_mount;
    return fd;
}

// The file's content in a new local file. Read like read() does, in the host's
// pieces, which it keeps: git maps the same packs in every command. ESTALE
// when the file is not the one that was opened any more - its size, which the
// program goes by, would be another one's.
static int snapshot_fill(struct fd *fd, int to) {
    struct netfs_file *file = fd->fs_data;
    if (file->attr.size > NETFS_STAGE_FETCH_LIMIT)
        return _EFBIG;
    size_t cap = 1 << 20;
    char *buf = malloc(cap);
    if (buf == NULL)
        return _ENOMEM;
    int err = 0;
    uint64_t at = 0;
    while (at < file->attr.size) {
        ssize_t n = netfs_pread(fd, buf, cap, (off_t) at);
        if (n <= 0) {
            err = n < 0 ? (int) n : _ESTALE;   // shorter now
            break;
        }
        for (ssize_t done = 0; done < n;) {
            ssize_t w = pwrite(to, buf + done, (size_t) (n - done), (off_t) at + done);
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                err = w < 0 ? errno_map() : _EIO;
                break;
            }
            done += w;
        }
        if (err < 0)
            break;
        at += (uint64_t) n;
    }
    free(buf);
    if (err < 0)
        return err;
    struct netfs_host_attr now;
    err = host_stat(fd->mount, file->path, &now);
    if (err < 0)
        return err == _ENOENT ? _ESTALE : err;
    if (now.is_dir || now.size != file->attr.size || now.mtime_sec != file->attr.mtime_sec ||
            now.mtime_nsec != file->attr.mtime_nsec)
        return _ESTALE;
    return 0;
}

static lock_t snapshot_lock = LOCK_INITIALIZER;

static struct fd *netfs_mmap_file(struct fd *fd, int prot, int flags) {
    struct netfs_file *file = fd->fs_data;
    if (file->attr.is_dir)
        return ERR_PTR(_ENODEV);
    if (file->accmode == O_WRONLY_)
        return ERR_PTR(_EACCES);
    if (file->stage_fd >= 0) {
        if (flags & MMAP_SHARED)
            return ERR_PTR(_ENODEV);
        // What this descriptor has written, not what the server has.
        int host_fd = dup(file->stage_fd);
        return host_fd < 0 ? ERR_PTR(errno_map()) : snapshot_wrap(fd, host_fd);
    }
    if ((flags & MMAP_SHARED) && (prot & P_WRITE))
        return ERR_PTR(_EACCES);

    lock(&snapshot_lock);
    struct fd *snap = file->snapshot;
    if (snap != NULL)
        fd_retain(snap);
    unlock(&snapshot_lock);
    if (snap != NULL)
        return snap;

    int ro_fd = -1;
    int err = stage_create(&ro_fd);
    if (err < 0)
        return ERR_PTR(err);
    int to = err;
    err = snapshot_fill(fd, to);
    close(to);
    NETFS_TRACE("mmap %s size=%llu -> %d", file->path, (unsigned long long) file->attr.size, err);
    if (err < 0) {
        close(ro_fd);
        return ERR_PTR(err);
    }
    snap = snapshot_wrap(fd, ro_fd);
    if (IS_ERR(snap))
        return snap;
    // Two threads may have taken one each: the first stays.
    struct fd *extra = NULL;
    lock(&snapshot_lock);
    if (file->snapshot == NULL) {
        file->snapshot = fd_retain(snap);
    } else {
        extra = snap;
        snap = fd_retain(file->snapshot);
    }
    unlock(&snapshot_lock);
    if (extra != NULL)
        fd_close(extra);
    return snap;
}

const struct fd_ops netfs_fdops = {
    .read = netfs_read,
    .pread = netfs_pread,
    .write = netfs_write,
    .pwrite = netfs_pwrite,
    .fsync = netfs_fsync,
    .poll = netfs_poll,
    .lseek = netfs_lseek,
    .readdir = netfs_readdir,
    .telldir = netfs_telldir,
    .seekdir = netfs_seekdir,
    .close = netfs_close,
    .mmap_file = netfs_mmap_file,
    // No mmap: exec of an ELF file here fails with an error (a script runs:
    // its interpreter reads it).
};

// MARK: - Mounting from the host

int netfs_mount(const char *point, const char *source, const char *options, bool writable) {
    lock(&mounts_lock);
    int err = do_mount(&netfs, source, point, options ? options : "", writable ? 0 : MS_READONLY_);
    unlock(&mounts_lock);
    return err;
}

int netfs_set_readonly(const char *point, bool readonly) {
    lock(&mounts_lock);
    int err = _ENOENT;
    struct mount *m;
    list_for_each_entry(&mounts, m, mounts) {
        if (m->fs == &netfs && strcmp(m->point, point) == 0) {
            if (readonly)
                m->flags |= MS_READONLY_;
            else
                m->flags &= ~MS_READONLY_;
            err = 0;
            break;
        }
    }
    unlock(&mounts_lock);
    return err;
}

int netfs_umount(const char *point) {
    lock(&mounts_lock);
    int err = do_umount(point);
    if (err == _EBUSY) {
        struct mount *m;
        list_for_each_entry(&mounts, m, mounts) {
            if (strcmp(m->point, point) == 0) {
                printk("netfs: umount %s busy: refcount=%u\n", point, m->refcount);
                break;
            }
        }
    }
    unlock(&mounts_lock);
    return err;
}

void netfs_log_transition(const char *line) {
    printk("netfs: %s\n", line);
}

// MARK: - /proc/fs/netfs/<name>

static void proc_netfs_getname(struct proc_entry *entry, char *buf) {
    strcpy(buf, entry->name);
}

static int proc_netfs_show(struct proc_entry *entry, struct proc_data *data) {
    struct netfs_host_ops ops;
    bool have = host_get(&ops);
    char text[2048];
    int err = _ENOENT;
    lock(&registry_lock);
    struct netfs_mount *nm;
    list_for_each_entry(&registry, nm, link) {
        if (strcmp(nm->name, entry->name) != 0)
            continue;
        if (!have || ops.status == NULL) {
            err = _ENOTCONN;
            break;
        }
        text[0] = '\0';
        err = from_host(ops.status(nm->handle, text, sizeof(text)));
        break;
    }
    unlock(&registry_lock);
    if (err < 0)
        return err;
    proc_buf_append(data, text, strnlen(text, sizeof(text)));
    return 0;
}

static struct proc_dir_entry proc_netfs_mount = {
    .getname = proc_netfs_getname,
    .show = proc_netfs_show,
};

static bool proc_netfs_readdir(struct proc_entry *UNUSED(entry), unsigned long *index,
                               struct proc_entry *next_entry) {
    char *name = NULL;
    unsigned long i = 0;
    lock(&registry_lock);
    struct netfs_mount *nm;
    list_for_each_entry(&registry, nm, link) {
        if (i++ == *index) {
            name = strdup(nm->name);
            break;
        }
    }
    unlock(&registry_lock);
    if (name == NULL)
        return false;
    next_entry->meta = &proc_netfs_mount;
    next_entry->name = name;
    (*index)++;
    return true;
}

static int proc_netfs_trace_show(struct proc_entry *UNUSED(entry), struct proc_data *data) {
    proc_printf(data, "%d\n", netfs_trace ? 1 : 0);
    return 0;
}

static ssize_t proc_netfs_trace_write(struct proc_entry *UNUSED(entry), struct proc_data *data, off_t UNUSED(off)) {
    if (data->size < 1)
        return _EINVAL;
    netfs_trace = data->data[0] == '1';
    return (ssize_t) data->size;
}

struct proc_children proc_fs_children = PROC_CHILDREN({
    {"netfs", S_IFDIR, .readdir = proc_netfs_readdir},
    {"netfs_trace", .show = proc_netfs_trace_show, .pwrite = proc_netfs_trace_write},
});
