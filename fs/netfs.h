#ifndef FS_NETFS_H
#define FS_NETFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ============================================================================
// netfs — a filesystem served by host callbacks (read-only, or read-write
// when the host says the mount is writable)
// ============================================================================
//
// iSH knows nothing about networks, protocols or caches. The host (the app
// embedding iSH) registers a table of callbacks; netfs turns guest syscalls
// into those calls and back:
//   - paths: the mount point is stripped, the host gets "" for the mount root
//     and "/a/b" below it;
//   - inodes: st_ino is a 64-bit hash of that path, st_dev one value per mount;
//   - permissions are forced: directories 0555, files 0444 (0755 / 0644 on
//     a writable mount) — never an x bit, so nothing on a netfs mount can be
//     executed;
//   - mmap shows a local copy taken at the time; a shared mapping of a file
//     open for writing is refused (ENODEV);
//   - a file is created only in a directory that exists (ENOENT);
//   - while the host's writable() says no, every write-type operation
//     returns EROFS; otherwise writes go to a local staging file and the
//     whole file is handed to put() on close / fsync (see "Writes" below);
//   - status: /proc/mounts lists netfs mounts, /proc/fs/netfs/<name> shows
//     the host's status text, netfs_log_transition() writes a dmesg line.
//
// It follows the shape of native offload's in-process handlers
// (kernel/native_offload.h): the callbacks run SYNCHRONOUSLY on the guest
// thread that made the syscall and may block, and a separate cancel callback
// is called from the signalling thread when that thread gets a fatal signal.
//
// Without registered callbacks netfs_mount() fails with ENODEV and nothing
// else changes; a user without network mounts pays nothing.
//
// --- Contract for the host ---
//   Threads:   stat/readdir/read run on guest threads, concurrently, for any
//              mount. They may block but MUST return by their own deadline;
//              iSH runs no timer of its own. No iSH lock is held during a call.
//   Cancel:    while a call runs, a fatal signal for that thread (SIGKILL, or
//              an unblocked signal whose action is the default "terminate")
//              makes iSH call cancel(call) on the SIGNALLING thread. The call
//              should then return EINTR soon. cancel must not block, must not
//              call back into iSH, and must ignore a call that already ended
//              or that it does not know. The signal is still delivered.
//   Signals:   SIGUSR1 (iSH's "interrupt a host syscall" signal) is blocked
//              on the calling thread for the duration of a call, so a host
//              running on a small or foreign stack (cgo) never takes it.
//   Memory:    path and buf belong to iSH and are valid only during the call;
//              after returning — also after a cancel — the host must not
//              touch buf. readdir's array is allocated by the host and handed
//              back through free_dirents. source/options are valid during
//              attach only.
//   Results:   0, or a POSITIVE LINUX errno (ENOENT, ETIMEDOUT, ...) — not the
//              host OS numbering.
//   status:    for /proc reads; must not block (serve a snapshot).
//
// --- Writes (FEAT-261125-NETMOUNT-RW) ---
//   A file opened for writing is staged in an unlinked local temp file
//   ($TMPDIR): O_TRUNC / a new file start empty, anything else first gets
//   the whole file through fetch(). Reads and writes of that fd go to the
//   staging file; close() and fsync() upload it with put() when it changed.
//   put() gets what the guest saw at open (expect) and refuses with ESTALE
//   when the server's copy changed since - nothing is overwritten then.
//   A task with a fatal signal pending does not upload at close: a killed
//   `cp` leaves the server's file as it was. unlink / rmdir / rename onto
//   an existing name first ask guard() (the host's delete confirmation) and
//   fail with EPERM when it refuses, EINTR when the task is killed while
//   waiting. guard runs on the guest thread with no iSH lock and no SIGUSR1
//   block; while it waits it must poll netfs_guard_should_abort().
//
// ABI: abi must be NETFS_HOST_ABI and size sizeof(struct netfs_host_ops) or
// larger; fields are only ever appended.
// ============================================================================

#define NETFS_HOST_ABI 1

struct fs_ops;

struct netfs_host_attr {
    uint64_t size;
    int64_t mtime_sec;
    int32_t mtime_nsec;
    bool is_dir;
};

struct netfs_host_dirent {
    char name[256];
    struct netfs_host_attr attr;
};

// What a writer saw of the file when it opened it. check == 0: overwrite
// unconditionally.
struct netfs_host_expect {
    int32_t check;
    int32_t exists;
    uint64_t size;
    int64_t mtime_sec;
    int32_t mtime_nsec;
};

// guard() operations and answers: the values of fs/fake.h's delete guard.
#define NETFS_GUARD_OP_UNLINK  1
#define NETFS_GUARD_OP_RMDIR   2
#define NETFS_GUARD_OP_REPLACE 3   // rename onto an existing destination
#define NETFS_GUARD_DENY        (-1)
#define NETFS_GUARD_INTERRUPTED (-2)
// Largest file fetched into a staging file to change part of it (EFBIG).
#define NETFS_STAGE_FETCH_LIMIT (1ULL << 30)

struct netfs_host_ops {
    uint32_t abi;
    uint32_t size;
    // Prepare the remote named by source with options; MUST NOT touch the
    // network. *out_handle identifies it in every later call.
    int (*attach)(const char *source, const char *options, uint64_t *out_handle);
    void (*detach)(uint64_t handle);
    int (*stat)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key,
                struct netfs_host_attr *out);
    int (*readdir)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key,
                   struct netfs_host_dirent **out, size_t *out_count);
    void (*free_dirents)(struct netfs_host_dirent *entries);
    int (*read)(uint64_t handle, const char *path, uint64_t offset, void *buf, size_t len,
                uint64_t call, uint64_t budget_key, size_t *out_n);
    void (*cancel)(uint64_t call);
    int (*status)(uint64_t handle, char *buf, size_t size);

    // ---- appended: writes (FEAT-261125-NETMOUNT-RW) ----
    // 1 when the mount accepts writes now, 0 otherwise. Must not block.
    int (*writable)(uint64_t handle);
    // Upload size bytes of fd (read from offset 0, with pread) as path; on
    // success *out is the file as the server now has it.
    int (*put)(uint64_t handle, const char *path, int fd, uint64_t size,
               const struct netfs_host_expect *expect, uint64_t call, uint64_t budget_key,
               struct netfs_host_attr *out);
    // Download the whole of path into fd from offset 0 (limit: EFBIG above).
    int (*fetch)(uint64_t handle, const char *path, int fd, uint64_t limit,
                 uint64_t call, uint64_t budget_key, struct netfs_host_attr *out);
    int (*mkdir)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key);
    int (*unlink)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key);
    int (*rmdir)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key);
    int (*rename)(uint64_t handle, const char *src, const char *dst, uint64_t call, uint64_t budget_key);
    // Delete confirmation before op on guest_path (the full guest path).
    // Returns >= 0 to go ahead, NETFS_GUARD_DENY or NETFS_GUARD_INTERRUPTED.
    // May block; NULL = never asks.
    int (*guard)(uint64_t handle, int op, const char *guest_path, bool is_dir, uint64_t fs_context);

    // ---- appended: file modes (FEAT-261209-22) ----
    // A network disk keeps no POSIX modes, so a regular file reads 0644 and
    // nothing on it can be run. A host may keep them itself:
    // get_mode: the permission bits (07777) kept for the regular file at
    //   path, or -1 for none (it then reads 0644). Must not block.
    // set_mode: chmod of the regular file at path; 0 or a positive errno.
    // Both optional (NULL: chmod is accepted and ignored, as before).
    int (*get_mode)(uint64_t handle, const char *path, uint64_t budget_key);
    int (*set_mode)(uint64_t handle, const char *path, uint64_t budget_key, uint32_t mode);

    // ---- appended: path walks (FIX-261224-02) ----
    // stat of a directory a path leads through; same contract as stat. The
    // host may say "a directory" from a listing it would not use for stat
    // any more: with every level listed again, looking up one file took a
    // round trip per level once the listings had expired. Only is_dir of
    // the answer is relied on. Optional (NULL: stat is called).
    int (*stat_walk)(uint64_t handle, const char *path, uint64_t call, uint64_t budget_key,
                     struct netfs_host_attr *out);
};

// Register the callbacks (copied). Returns 0, or _EINVAL on an ABI mismatch.
// Passing NULL unregisters; existing mounts then fail with ENOTCONN.
int netfs_set_host_ops(const struct netfs_host_ops *ops);

// Mount / unmount at runtime (takes mounts_lock). point is the guest path,
// e.g. "/var/minis/mounts/nas"; its directory must already exist in the
// filesystem above so it shows up in listings. source is shown in
// /proc/mounts (no credentials!), options in its option column.
// writable: the mount starts out read-write in /proc/mounts (what the guest
// may do is still decided per call by the host's writable()).
int netfs_mount(const char *point, const char *source, const char *options, bool writable);
int netfs_umount(const char *point);
// The "ro" / "rw" flag /proc/mounts shows, after the user flipped the
// switch (writes themselves follow writable() at once). _ENOENT when point
// is not a netfs mount.
int netfs_set_readonly(const char *point, bool readonly);

// Write one line to the kernel log (dmesg), prefixed "netfs: ". The host
// calls this on state changes only. Safe from any thread.
void netfs_log_transition(const char *line);

struct task;
// For kernel/signal.c: called when `task` gets a fatal signal while it is in
// a netfs host call.
void netfs_cancel_task_call(struct task *task);

// For a guard() that waits: the calling guest task is to die (fatal signal
// pending), so the wait must end with NETFS_GUARD_INTERRUPTED.
bool netfs_guard_should_abort(void);

extern const struct fs_ops netfs;

#endif
