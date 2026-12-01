#ifndef FS_FAKEFS_API_H
#define FS_FAKEFS_API_H

#include <sqlite3.h>
#include <pthread.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include "fs/fix_path.h"
#include "misc.h"

struct fakefs_db {
    sqlite3 *db;
    struct {
        sqlite3_stmt *begin_deferred;
        sqlite3_stmt *begin_immediate;
        sqlite3_stmt *commit;
        sqlite3_stmt *rollback;
        sqlite3_stmt *path_get_inode;
        sqlite3_stmt *path_read_stat;
        sqlite3_stmt *path_create_stat;
        sqlite3_stmt *path_create_path;
        sqlite3_stmt *inode_read_stat;
        sqlite3_stmt *inode_write_stat;
        sqlite3_stmt *path_link;
        sqlite3_stmt *path_unlink;
        sqlite3_stmt *path_rename;
        sqlite3_stmt *path_from_inode;
        sqlite3_stmt *try_cleanup_inode;
        sqlite3_stmt *orphan_note;
        sqlite3_stmt *orphan_clear;
        sqlite3_stmt *data_version;
    } stmt;
    // checkpoints of the WAL, done without lock (see db_checkpoint)
    sqlite3 *checkpoint_db;
    sqlite3_mutex *checkpoint_lock;
    int wal_pages, checkpoint_at;    // under lock
    // the thread that checkpoints (db_checkpoint), so that the task whose
    // commit asked for it does not wait for the syncs
    pthread_t checkpoint_thread;
    pthread_mutex_t checkpoint_wake_lock;
    pthread_cond_t checkpoint_wake;
    bool checkpoint_thread_on, checkpoint_wanted, checkpoint_quit;
    sqlite3_mutex *lock;
    // under lock: the transaction db_begin_read has yet to open, if any
    // statement needs it, and what the lookups below remember (fake-db.c)
    int txn;
    bool txn_wrote;
    uint64_t gen;
    struct meta_cache *cache;
    int64_t data_version;
    uint64_t data_version_seen;
    int bind_lock;              // of bind.lock while it is mounted, or -1: remove_stale_bind_links()
    // See fs/fake-links.h.
    bool no_hardlinks;
    bool moved;                 // the folder was copied since the last mount
    struct fake_links *links;   // NULL: the host's own hard links are used
};

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd);
int fake_db_deinit(struct fakefs_db *fs);

void db_begin_read(struct fakefs_db *fs);
void db_begin_write(struct fakefs_db *fs);
// Number of meta.db transactions the calling thread is inside.
int db_lock_depth_current(void);
void db_commit(struct fakefs_db *fs);
// Between these a commit leaves the checkpoint it is due for to the second,
// which is called when the locks taken for the path are let go.
void db_checkpoint_hold(void);
void db_checkpoint_release(struct fakefs_db *fs);
void db_rollback(struct fakefs_db *fs);

bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt);

struct ish_stat {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};

typedef uint64_t inode_t;

inode_t path_get_inode(struct fakefs_db *fs, const char *path);
bool path_read_stat(struct fakefs_db *fs, const char *path, struct ish_stat *stat, uint64_t *inode);
inode_t path_create(struct fakefs_db *fs, const char *path, struct ish_stat *stat);

bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);
void inode_try_cleanup(struct fakefs_db *fs, inode_t inode);
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat);

// false: meta.db has no src
bool path_link(struct fakefs_db *fs, const char *src, const char *dst);
inode_t path_unlink(struct fakefs_db *fs, const char *path);
// Inside a write transaction: remember that `inode` may just have lost its
// last path, so a crash before its cleanup is caught at the next mount.
void inode_note_orphan(struct fakefs_db *fs, inode_t inode);
// After the cleanup of `inode` ran (whether or not it deleted the stats row).
void inode_clear_orphan(struct fakefs_db *fs, inode_t inode);
void path_rename(struct fakefs_db *fs, const char *src, const char *dst);

// Whether this process is the only one that mounts its rootfs. On iOS only the
// app does (the file provider extension opens meta.db, and mounts nothing);
// elsewhere several ish processes may share one.
#ifndef FAKEFS_SOLE_PROCESS
#if defined(__APPLE__) && TARGET_OS_IPHONE
#define FAKEFS_SOLE_PROCESS 1
#else
#define FAKEFS_SOLE_PROCESS 0
#endif
#endif

// The host links of bind mounts, relative to the root fd: recorded when made,
// so a later mount can remove the ones no process uses any more.
int bind_links_remove(struct fakefs_db *fs, int root_fd);
void bind_link_record(struct fakefs_db *fs, const char *link);
void bind_link_forget(struct fakefs_db *fs, const char *link);

#endif
