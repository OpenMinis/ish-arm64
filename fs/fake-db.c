#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include <unistd.h>
#include "kernel/errno.h"
#include "debug.h"
#include "misc.h"
#include "fs/fake-db.h"
#include "util/signpost.h"
#include "kernel/sctimes.h"
#include "util/timer.h"

// what the lookups' memory (below) did, for ISH_XJIT_STATS
static _Atomic uint64_t mc_hits, mc_misses, mc_writes, mc_others, mc_checks;
void meta_cache_stats(uint64_t out[5]) {
    out[0] = mc_hits; out[1] = mc_misses; out[2] = mc_writes; out[3] = mc_others; out[4] = mc_checks;
}
unsigned meta_cache_paths(void);

static void db_check_error(struct fakefs_db *fs) {
    int errcode = sqlite3_errcode(fs->db);
    switch (errcode) {
        case SQLITE_OK:
        case SQLITE_ROW:
        case SQLITE_DONE:
            break;

        default:
            die("sqlite error: %d %#x %s", errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    }
}

// Retry-aware variants that handle SQLITE_BUSY/SQLITE_LOCKED instead of aborting.
#define DB_RETRY_MAX 50
#define DB_RETRY_DELAY_US 20000  /* 20ms between retries = up to 1s total */

static bool db_exec_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int err = sqlite3_step(stmt);
        if (err == SQLITE_ROW || err == SQLITE_DONE || err == SQLITE_OK)
            return err == SQLITE_ROW;
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return false;
    }
    printk("WARNING: db_exec_retry exhausted %d attempts, proceeding\n", DB_RETRY_MAX);
    return false;
}

static void db_reset_retry(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_reset(stmt);
        int errcode = sqlite3_errcode(fs->db);
        if (errcode == SQLITE_OK || errcode == SQLITE_ROW || errcode == SQLITE_DONE)
            return;
        if (errcode == SQLITE_BUSY || errcode == SQLITE_LOCKED) {
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        db_check_error(fs);
        return;
    }
    printk("WARNING: db_reset_retry exhausted %d attempts\n", DB_RETRY_MAX);
}

// [T-fakefs-db-init-no-die] Init-phase variants that DO NOT abort the whole app
// on a SQLite error. fake_db_init() runs every time a fakefs mount is opened
// (incl. dynamic bind-mounts while the app is running); on iOS 27 betas these
// prepare/step calls were hitting SQLITE_BUSY/LOCKED/IOERR and the old
// db_check_error() → die() path killed the entire process (Abort trap 6 on a
// node-* thread, symbolicated to fake_db_init.cold.1). Instead: retry transient
// lock contention, log the full error, and return the SQLite error code so
// fake_db_init() can fail the mount gracefully (the caller already handles a
// negative return). Returns SQLITE_OK on success.
static int db_log_error(struct fakefs_db *fs, const char *what, const char *sql) {
    int errcode = sqlite3_errcode(fs->db);
    printk("fakefs db init error: %s%s%s — code=%d ext=%#x msg=%s\n",
           what, sql ? " sql=" : "", sql ? sql : "",
           errcode, sqlite3_extended_errcode(fs->db), sqlite3_errmsg(fs->db));
    return errcode;
}

// Prepare a statement, retrying transient BUSY/LOCKED. On terminal failure logs
// and returns the SQLite error code (caller must check); *out is set to the
// statement (NULL on failure).
static int db_prepare_checked(struct fakefs_db *fs, const char *sql, sqlite3_stmt **out) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v2(fs->db, sql, strlen(sql) + 1, &stmt, NULL);
        if (rc == SQLITE_OK) {
            *out = stmt;
            return SQLITE_OK;
        }
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            if (stmt) sqlite3_finalize(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        if (stmt) sqlite3_finalize(stmt);
        *out = NULL;
        return db_log_error(fs, "prepare", sql);
    }
    *out = NULL;
    printk("fakefs db init: prepare exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Step a statement to completion, retrying transient BUSY/LOCKED. Returns
// SQLITE_DONE/SQLITE_ROW on success, or the error code on terminal failure.
static int db_step_checked(struct fakefs_db *fs, sqlite3_stmt *stmt, const char *sql) {
    for (int attempt = 0; attempt < DB_RETRY_MAX; attempt++) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK)
            return rc;
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            sqlite3_reset(stmt);
            usleep(DB_RETRY_DELAY_US);
            continue;
        }
        return db_log_error(fs, "step", sql);
    }
    printk("fakefs db init: step exhausted %d retries: %s\n", DB_RETRY_MAX, sql);
    return SQLITE_BUSY;
}

// Convenience: prepare + step + finalize a one-shot statement (pragmas, etc.),
// retrying transient lock contention. Returns SQLITE_OK or the error code.
static int db_exec_oneshot(struct fakefs_db *fs, const char *sql) {
    sqlite3_stmt *stmt = NULL;
    int rc = db_prepare_checked(fs, sql, &stmt);
    if (rc != SQLITE_OK)
        return rc;
    rc = db_step_checked(fs, stmt, sql);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK) ? SQLITE_OK : rc;
}

static void db_txn_open(struct fakefs_db *fs);

static bool db_exec_noting(struct fakefs_db *fs, sqlite3_stmt *stmt, bool stale_all) {
    db_txn_open(fs);
    if (!sqlite3_stmt_readonly(stmt)) {
        if (stale_all)
            fs->gen++;
        fs->txn_wrote = true;
        mc_writes++;
    }
    ISH_SIGNPOST_SCOPE_BEGIN(fs, "db_exec", _dbe_spid);
    bool r = db_exec_retry(fs, stmt);
    ISH_SIGNPOST_SCOPE_END(fs, "db_exec", _dbe_spid);
    return r;
}
// anything that writes makes what the lookups remember stale, except the
// writes below that put right what they change themselves (db_exec_kept)
bool db_exec(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    return db_exec_noting(fs, stmt, true);
}
static void db_exec_kept(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_exec_noting(fs, stmt, false);
    db_reset(fs, stmt);
}
void db_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_reset_retry(fs, stmt);
}
void db_exec_reset(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_exec(fs, stmt);
    db_reset(fs, stmt);
}

// [FEAT-261116-11] How many meta.db transactions this thread is inside (0 or
// 1 today). The delete guard may block for minutes and must never be entered
// with the lock held; it checks this.
static _Thread_local int db_lock_depth;
int db_lock_depth_current(void) { return db_lock_depth; }

// ISH_SYSCALL_TIMES lives in libish (kernel/sctimes.c), and the iOS File
// Provider extension links libfakefs without it: these weak stand-ins keep the
// spans below off there. Wherever libish is linked its definitions win (the
// kernel's references to sctimes_task_exit pull sctimes.o in).
__attribute__((weak)) int sctimes_on = 0;
__attribute__((weak)) bool sctimes_init(void) { return false; }
__attribute__((weak)) void sctimes_begin(struct sct_mark *UNUSED(m)) {}
__attribute__((weak)) void sctimes_end(const struct sct_mark *UNUSED(m), unsigned UNUSED(nr)) {}

// The spans of ISH_SYSCALL_TIMES: waiting for the mutex, BEGIN, COMMIT
#define SCT_SPAN(nr, stmt) do { \
        struct sct_mark _m; \
        bool _on = sctimes_enabled(); \
        if (_on) sctimes_begin(&_m); \
        stmt; \
        if (_on) sctimes_end(&_m, nr); \
    } while (0)

// A read transaction is opened by the first statement that needs it: when
// the lookups below answer from what they remember, there is none to begin
// and commit (on Windows, each locks and unlocks the WAL's shared memory).
enum { TXN_NONE, TXN_PENDING, TXN_OPEN };
static void db_txn_stmt(struct fakefs_db *fs, sqlite3_stmt *stmt) {
    db_exec_retry(fs, stmt);
    db_reset_retry(fs, stmt);
}
static void db_txn_open(struct fakefs_db *fs) {
    if (fs->txn != TXN_PENDING)
        return;
    fs->txn = TXN_OPEN;
    SCT_SPAN(SCT_DB_BEGIN, db_txn_stmt(fs, fs->stmt.begin_deferred));
}
void db_begin_read(struct fakefs_db *fs) {
    SCT_SPAN(SCT_FAKEFS_LOCK, sqlite3_mutex_enter(fs->lock));
    db_lock_depth++;
    fs->txn = TXN_PENDING;
    fs->txn_wrote = false;
}
void db_begin_write(struct fakefs_db *fs) {
    SCT_SPAN(SCT_FAKEFS_LOCK, sqlite3_mutex_enter(fs->lock));
    db_lock_depth++;
    SCT_SPAN(SCT_DB_BEGIN, db_txn_stmt(fs, fs->stmt.begin_immediate));
    fs->txn = TXN_OPEN;
    fs->txn_wrote = false;
}

// Copying the WAL back into meta.db syncs both, which takes up to seconds on
// a slow disk. sqlite's automatic checkpoint did that inside the commit, with
// fs->lock held: every path lookup of every process waited. Instead the task
// whose commit makes the WAL CHECKPOINT_PAGES long does it after letting go
// of the lock, on a connection of its own; the others go on reading and
// writing. The WAL starts over at a write that finds all of it copied. While
// others keep adding to it, that does not happen: go again after some more,
// and when it is CHECKPOINT_MAX_PAGES long, let them wait after all.
#define CHECKPOINT_PAGES 10000
#define CHECKPOINT_AGAIN_PAGES 10000
#define CHECKPOINT_MAX_PAGES 50000
static int db_wal_hook(void *data, sqlite3 *UNUSED(db), const char *UNUSED(name), int pages) {
    struct fakefs_db *fs = data;
    if (pages < fs->wal_pages)
        fs->checkpoint_at = CHECKPOINT_PAGES;   // it started over
    fs->wal_pages = pages;
    return SQLITE_OK;
}
// A passive checkpoint copies the WAL back but cannot make it start over:
// that takes a write that finds all of it copied, and under a steady stream
// of writes some frame is always newer than the copy. The WAL then grows
// (git committing 200 files: 10 MB/s) until CHECKPOINT_MAX_PAGES, when every
// commit past it checkpoints and syncs under fs->lock. So once it is this
// long, a RESTART checkpoint follows the passive one: it copies the few
// frames since, syncs, waits for the readers to leave the WAL (the busy
// timeout below; writers wait meanwhile, which is why the passive pass goes
// first and does the bulk) and the next write starts the WAL over.
#define CHECKPOINT_RESTART_PAGES 20000
static void db_checkpoint_now(struct fakefs_db *fs) {
    if (sqlite3_mutex_try(fs->checkpoint_lock) != SQLITE_OK)
        return;   // somebody is at it
    sqlite3_wal_checkpoint_v2(fs->checkpoint_db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
    if (fs->wal_pages >= CHECKPOINT_RESTART_PAGES) {
        sqlite3_busy_timeout(fs->checkpoint_db, 100);
        sqlite3_wal_checkpoint_v2(fs->checkpoint_db, NULL, SQLITE_CHECKPOINT_RESTART, NULL, NULL);
        sqlite3_busy_timeout(fs->checkpoint_db, 0);
    }
    sqlite3_mutex_leave(fs->checkpoint_lock);
}
// A checkpoint syncs the database file: tens of milliseconds on an external
// or a slow disk, during which the task that committed could not go on (a
// git init or an untar spent most of its time there). A thread of the
// database's own does it instead; the commit only wakes it.
static void *db_checkpoint_thread(void *arg) {
    struct fakefs_db *fs = arg;
    pthread_mutex_lock(&fs->checkpoint_wake_lock);
    for (;;) {
        while (!fs->checkpoint_wanted && !fs->checkpoint_quit)
            pthread_cond_wait(&fs->checkpoint_wake, &fs->checkpoint_wake_lock);
        if (fs->checkpoint_quit)
            break;
        fs->checkpoint_wanted = false;
        pthread_mutex_unlock(&fs->checkpoint_wake_lock);
        db_checkpoint_now(fs);
        pthread_mutex_lock(&fs->checkpoint_wake_lock);
    }
    pthread_mutex_unlock(&fs->checkpoint_wake_lock);
    return NULL;
}
static void db_checkpoint(struct fakefs_db *fs) {
    pthread_mutex_lock(&fs->checkpoint_wake_lock);
    if (!fs->checkpoint_thread_on && !fs->checkpoint_quit)
        fs->checkpoint_thread_on = pthread_create(&fs->checkpoint_thread, NULL, db_checkpoint_thread, fs) == 0;
    bool handed = fs->checkpoint_thread_on;
    if (handed) {
        fs->checkpoint_wanted = true;
        pthread_cond_signal(&fs->checkpoint_wake);
    }
    pthread_mutex_unlock(&fs->checkpoint_wake_lock);
    if (!handed)   // no thread to be had: here, as before
        db_checkpoint_now(fs);
}
// Before the checkpoint connection closes: the thread, with whatever it is at.
static void db_checkpoint_stop(struct fakefs_db *fs) {
    pthread_mutex_lock(&fs->checkpoint_wake_lock);
    fs->checkpoint_quit = true;
    bool on = fs->checkpoint_thread_on;
    fs->checkpoint_thread_on = false;
    pthread_cond_signal(&fs->checkpoint_wake);
    pthread_mutex_unlock(&fs->checkpoint_wake_lock);
    if (on)
        pthread_join(fs->checkpoint_thread, NULL);
}
static _Thread_local bool checkpoint_held, checkpoint_due;
void db_checkpoint_hold(void) {
    checkpoint_held = true;
}
void db_checkpoint_release(struct fakefs_db *fs) {
    checkpoint_held = false;
    if (checkpoint_due)
        db_checkpoint(fs);
    checkpoint_due = false;
}

void db_commit(struct fakefs_db *fs) {
    if (fs->txn == TXN_OPEN)
        SCT_SPAN(SCT_DB_COMMIT, db_txn_stmt(fs, fs->stmt.commit));
    fs->txn = TXN_NONE;
    db_lock_depth--;
    bool checkpoint = fs->checkpoint_db != NULL && fs->wal_pages >= fs->checkpoint_at;
    if (checkpoint) {
        fs->checkpoint_at = fs->wal_pages + CHECKPOINT_AGAIN_PAGES;
        if (fs->wal_pages >= CHECKPOINT_MAX_PAGES) {
            sqlite3_wal_checkpoint_v2(fs->db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
            checkpoint = false;
        }
    }
    sqlite3_mutex_leave(fs->lock);
    if (checkpoint && checkpoint_held)
        checkpoint_due = true;
    else if (checkpoint)
        db_checkpoint(fs);
}
void db_rollback(struct fakefs_db *fs) {
    if (fs->txn == TXN_OPEN) {
        db_txn_stmt(fs, fs->stmt.rollback);
        if (fs->txn_wrote)
            fs->gen++;   // what was read since the write is undone
    }
    fs->txn = TXN_NONE;
    db_lock_depth--;
    sqlite3_mutex_leave(fs->lock);
}

// === What the lookups remember ===
//
// [T-ish-meta-cache] Paths and inodes as meta.db last said, so that walking a
// tree (find, grep -r: a readdir lookup, then an lstat of the same path) or
// searching for modules asks sqlite once. Everything is under fs->lock. A
// path entry knows the inode (0: no such path), an inode entry the stat. An
// entry is good while fs->gen is what it was: writes through this connection
// that change a path or stat put the entries for it right instead (creating,
// linking and unlinking a path, writing a stat, removing an inode); any other
// write (renames: a whole subtree moves) bumps fs->gen, and so does a rollback
// of a transaction that wrote, and a write by another process sharing
// meta.db, which `pragma data_version` tells, asked every MC_OTHERS_NS at most.
// Sized for a tree walk (find, grep -r, git status: a lookup or three per
// entry): 8192 direct-mapped slots missed 37% of a repeated walk of a 17k-file
// tree. calloc'd, so slots never used cost no memory. Two slots per hash
// (MC_WAYS), the stale or older one replaced, so two hot paths that collide
// stop evicting each other.
#if defined(__APPLE__) && !TARGET_OS_OSX
#define MC_PATHS 16384
#define MC_INODES 8192
#else
#define MC_PATHS 65536
#define MC_INODES 32768
#endif
#define MC_WAYS 2
#define MC_KEY 232
#define MC_OTHERS_NS 100000000ull
struct mc_path {
    uint64_t gen;
    uint32_t hash;
    bool known;
    inode_t inode;    // 0: no such path
    char key[MC_KEY];
};
struct mc_inode {
    uint64_t gen;
    inode_t inode;    // 0: empty
    bool exists;
    struct ish_stat stat;
};
struct meta_cache {
    struct mc_path paths[MC_PATHS];
    struct mc_inode inodes[MC_INODES];
};

static uint32_t mc_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t) *s++) * 16777619u;
    return h;
}

// what other processes wrote shows in data_version
static void mc_check_others(struct fakefs_db *fs) {
    uint64_t now = coarse_now_ns();
    if (now - fs->data_version_seen < MC_OTHERS_NS || fs->stmt.data_version == NULL)
        return;
    fs->data_version_seen = now;
    mc_checks++;
    sqlite3_stmt *s = fs->stmt.data_version;
    if (sqlite3_step(s) == SQLITE_ROW) {
        int64_t v = sqlite3_column_int64(s, 0);
        if (v != fs->data_version) {
            fs->gen++;
            mc_others++;
        }
        fs->data_version = v;
    }
    sqlite3_reset(s);
}

// the entry for path if it is there and good, or NULL
static struct mc_path *mc_path_get(struct fakefs_db *fs, const char *path) {
    if (fs->cache == NULL)
        return NULL;
    mc_check_others(fs);
    uint32_t h = mc_hash(path);
    struct mc_path *set = &fs->cache->paths[(h % (MC_PATHS / MC_WAYS)) * MC_WAYS];
    for (int w = 0; w < MC_WAYS; w++) {
        struct mc_path *e = &set[w];
        if (e->known && e->hash == h && e->gen == fs->gen && strcmp(e->key, path) == 0) {
            mc_hits++;
            return e;
        }
    }
    mc_misses++;
    return NULL;
}

// path is inode (0: no such path) from now on. A path too long to keep may
// still be in the slot it would have: that one is emptied.
static void mc_path_put(struct fakefs_db *fs, const char *path, inode_t inode) {
    if (fs->cache == NULL)
        return;
    size_t len = strlen(path);
    uint32_t h = mc_hash(path);
    struct mc_path *set = &fs->cache->paths[(h % (MC_PATHS / MC_WAYS)) * MC_WAYS];
    // its own slot if it has one, else an empty or stale one, else the one
    // the hash picks (no order kept: the entry's cost is the strcmp)
    struct mc_path *e = NULL;
    for (int w = 0; w < MC_WAYS && e == NULL; w++)
        if (set[w].known && set[w].hash == h && strcmp(set[w].key, path) == 0)
            e = &set[w];
    for (int w = 0; w < MC_WAYS && e == NULL; w++)
        if (!set[w].known || set[w].gen != fs->gen)
            e = &set[w];
    if (e == NULL)
        e = &set[(h >> 24) % MC_WAYS];
    if (len >= MC_KEY) {
        if (e->hash == h)
            e->known = false;
        return;
    }
    e->known = true;
    e->hash = h;
    memcpy(e->key, path, len + 1);
    e->inode = inode;
    e->gen = fs->gen;
}

static struct mc_inode *mc_inode_slot(struct fakefs_db *fs, inode_t inode) {
    if (fs->cache == NULL)
        return NULL;
    return &fs->cache->inodes[(inode * 0x9e3779b97f4a7c15ull >> 32) % MC_INODES];
}

// inode has stat from now on (NULL: there is no such inode)
static void mc_inode_put(struct fakefs_db *fs, inode_t inode, const struct ish_stat *stat) {
    struct mc_inode *e = mc_inode_slot(fs, inode);
    if (e == NULL)
        return;
    e->inode = inode;
    e->exists = stat != NULL;
    if (stat != NULL)
        e->stat = *stat;
    e->gen = fs->gen;
}

static bool mc_inode_get(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat, bool *exists) {
    struct mc_inode *e = mc_inode_slot(fs, inode);
    if (e == NULL)
        return false;
    mc_check_others(fs);
    if (e->inode != inode || inode == 0 || e->gen != fs->gen)
        return false;
    if (e->exists && stat != NULL)
        *stat = e->stat;
    *exists = e->exists;
    return true;
}

unsigned meta_cache_paths(void) {
    return MC_PATHS;
}

static void bind_path(sqlite3_stmt *stmt, int i, const char *path) {
    sqlite3_bind_blob(stmt, i, path, strlen(path), SQLITE_TRANSIENT);
}

inode_t path_get_inode(struct fakefs_db *fs, const char *path) {
    struct mc_path *e = mc_path_get(fs, path);
    if (e != NULL)
        return e->inode;
    // the stat too, for the lstat that tends to follow (readdir, then stat)
    inode_t inode = 0;
    if (fs->cache != NULL) {
        path_read_stat(fs, path, NULL, &inode);
        return inode;
    }
    // select inode from paths where path = ?
    bind_path(fs->stmt.path_get_inode, 1, path);
    if (db_exec(fs, fs->stmt.path_get_inode))
        inode = sqlite3_column_int64(fs->stmt.path_get_inode, 0);
    db_reset(fs, fs->stmt.path_get_inode);
    return inode;
}
bool path_read_stat(struct fakefs_db *fs, const char *path, struct ish_stat *stat, inode_t *inode) {
    struct mc_path *e = mc_path_get(fs, path);
    if (e != NULL) {
        if (inode)
            *inode = e->inode;
        if (e->inode == 0)
            return false;
        if (stat == NULL)
            return true;
        if (inode_read_stat_if_exist(fs, e->inode, stat))
            return true;
        // a path to no inode: as the join below would say
        if (inode)
            *inode = 0;
        return false;
    }
    // select inode, stat from stats natural join paths where path = ?
    bind_path(fs->stmt.path_read_stat, 1, path);
    bool exists = db_exec(fs, fs->stmt.path_read_stat);
    inode_t found = 0;
    if (exists) {
        found = sqlite3_column_int64(fs->stmt.path_read_stat, 0);
        const struct ish_stat *st = sqlite3_column_blob(fs->stmt.path_read_stat, 1);
        if (stat)
            *stat = *st;
        mc_inode_put(fs, found, st);
    }
    if (inode)
        *inode = found;
    db_reset(fs, fs->stmt.path_read_stat);
    mc_path_put(fs, path, found);
    return exists;
}
inode_t path_create(struct fakefs_db *fs, const char *path, struct ish_stat *stat) {
    // insert into stats (stat) values (?)
    sqlite3_bind_blob(fs->stmt.path_create_stat, 1, stat, sizeof(*stat), SQLITE_TRANSIENT);
    db_exec_kept(fs, fs->stmt.path_create_stat);
    inode_t inode = sqlite3_last_insert_rowid(fs->db);
    mc_inode_put(fs, inode, stat);
    // insert or replace into paths values (?, last_insert_rowid())
    bind_path(fs->stmt.path_create_path, 1, path);
    db_exec_kept(fs, fs->stmt.path_create_path);
    mc_path_put(fs, path, inode);
    return inode;
}

void inode_read_stat_or_die(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    if (!inode_read_stat_if_exist(fs, inode, stat))
        die("inode_read_stat(%llu): missing inode", (unsigned long long) inode);
}
bool inode_read_stat_if_exist(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    bool exist;
    if (mc_inode_get(fs, inode, stat, &exist))
        return exist;
    // select stat from stats where inode = ?
    sqlite3_bind_int64(fs->stmt.inode_read_stat, 1, inode);
    exist = db_exec(fs, fs->stmt.inode_read_stat);
    if (exist)
        *stat = *(struct ish_stat *) sqlite3_column_blob(fs->stmt.inode_read_stat, 0);
    db_reset(fs, fs->stmt.inode_read_stat);
    mc_inode_put(fs, inode, exist ? stat : NULL);
    return exist;
}
void inode_write_stat(struct fakefs_db *fs, inode_t inode, struct ish_stat *stat) {
    // update stats set stat = ? where inode = ?
    sqlite3_bind_blob(fs->stmt.inode_write_stat, 1, stat, sizeof(*stat), SQLITE_TRANSIENT);
    sqlite3_bind_int64(fs->stmt.inode_write_stat, 2, inode);
    db_exec_kept(fs, fs->stmt.inode_write_stat);
    // (an update of no row leaves no inode, as before)
    if (sqlite3_changes(fs->db) > 0)
        mc_inode_put(fs, inode, stat);
    else
        mc_inode_put(fs, inode, NULL);
}

// try_cleanup_inode: the stats of inode go if no path has it any more
void inode_try_cleanup(struct fakefs_db *fs, inode_t inode) {
    // delete from stats where inode = ? and not exists (select 1 from paths where inode = stats.inode)
    sqlite3_bind_int64(fs->stmt.try_cleanup_inode, 1, inode);
    db_exec_kept(fs, fs->stmt.try_cleanup_inode);
    if (sqlite3_changes(fs->db) > 0)
        mc_inode_put(fs, inode, NULL);
}

bool path_link(struct fakefs_db *fs, const char *src, const char *dst) {
    inode_t inode = path_get_inode(fs, src);
    if (inode == 0)
        return false;
    // insert or replace into paths (path, inode) values (?, ?)
    bind_path(fs->stmt.path_link, 1, dst);
    sqlite3_bind_int64(fs->stmt.path_link, 2, inode);
    db_exec_kept(fs, fs->stmt.path_link);
    mc_path_put(fs, dst, inode);
    return true;
}
inode_t path_unlink(struct fakefs_db *fs, const char *path) {
    inode_t inode = path_get_inode(fs, path);
    if (inode == 0)
        return 0;  // Path not in meta.db — already gone or never tracked
    // delete from paths where path = ?
    bind_path(fs->stmt.path_unlink, 1, path);
    db_exec_kept(fs, fs->stmt.path_unlink);
    mc_path_put(fs, path, 0);
    inode_note_orphan(fs, inode);
    return inode;
}

void inode_note_orphan(struct fakefs_db *fs, inode_t inode) {
    sqlite3_bind_int64(fs->stmt.orphan_note, 1, inode);
    db_exec_kept(fs, fs->stmt.orphan_note);   // (nothing remembered is about orphans)
}

void inode_clear_orphan(struct fakefs_db *fs, inode_t inode) {
    sqlite3_bind_int64(fs->stmt.orphan_clear, 1, inode);
    db_exec_kept(fs, fs->stmt.orphan_clear);
}
void path_rename(struct fakefs_db *fs, const char *src, const char *dst) {
    // update or replace paths set path = change_prefix(path, ? [len(src)], ? [dst])
    //  where (path >= ? [src plus /] and path < [src plus 0]) or path = ? [src]
    // arguments:
    // 1. length of src
    // 2. dst
    // 3. src plus /
    // 4. src plus 0
    // 5. src
    size_t src_len = strlen(src);
    sqlite3_bind_int64(fs->stmt.path_rename, 1, src_len);
    bind_path(fs->stmt.path_rename, 2, dst);
    char src_extra[src_len + 1];
    memcpy(src_extra, src, src_len);
    src_extra[src_len] = '/';
    sqlite3_bind_blob(fs->stmt.path_rename, 3, src_extra, src_len + 1, SQLITE_TRANSIENT);
    src_extra[src_len] = '0';
    sqlite3_bind_blob(fs->stmt.path_rename, 4, src_extra, src_len + 1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(fs->stmt.path_rename, 5, src_extra, src_len, SQLITE_TRANSIENT);
    db_exec_reset(fs, fs->stmt.path_rename);
}

#if DEBUG_sql
static int trace_callback(unsigned UNUSED(why), void *UNUSED(fuck), void *stmt, void *_sql) {
    char *sql = _sql;
    printk("%d sql trace: %s %s\n", current ? current->pid : -1, sqlite3_expanded_sql(stmt), sql[0] == '-' ? sql : "");
    return 0;
}
#endif

static void sqlite_func_change_prefix(sqlite3_context *context, int argc, sqlite3_value **args) {
    assert(argc == 3);
    const void *in_blob = sqlite3_value_blob(args[0]);
    size_t in_size = sqlite3_value_bytes(args[0]);
    size_t start = sqlite3_value_int64(args[1]);
    const void *replacement = sqlite3_value_blob(args[2]);
    size_t replacement_size = sqlite3_value_bytes(args[2]);
    size_t out_size = in_size - start + replacement_size;
    char *out_blob = sqlite3_malloc(out_size);
    memcpy(out_blob, replacement, replacement_size);
    memcpy(out_blob + replacement_size, in_blob + start, in_size - start);
    sqlite3_result_blob(context, out_blob, out_size, sqlite3_free);
}

int bind_links_remove(struct fakefs_db *fs, int root_fd) {
    static const char *select_sql = "select path from bind_links";
    sqlite3_stmt *select = NULL;
    int rc = db_prepare_checked(fs, select_sql, &select);
    if (rc != SQLITE_OK)
        return rc;

    bool any = false;
    while ((rc = db_step_checked(fs, select, select_sql)) == SQLITE_ROW) {
        any = true;
        const char *link = (const char *) sqlite3_column_text(select, 0);
        struct stat stat;
        if (link != NULL && fstatat(root_fd, link, &stat, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(stat.st_mode))
            unlinkat(root_fd, link, 0);
    }
    sqlite3_finalize(select);
    if (rc != SQLITE_DONE)
        return rc;

    // no write when there is nothing to forget
    return any ? db_exec_oneshot(fs, "delete from bind_links") : SQLITE_OK;
}

static void bind_link_update(struct fakefs_db *fs, const char *sql, const char *link) {
    db_begin_write(fs);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(fs->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, link, -1, SQLITE_TRANSIENT);
        db_exec_reset(fs, stmt);
    }
    sqlite3_finalize(stmt);
    db_commit(fs);
}

void bind_link_record(struct fakefs_db *fs, const char *link) {
    bind_link_update(fs, "insert or ignore into bind_links (path) values (?)", link);
}

void bind_link_forget(struct fakefs_db *fs, const char *link) {
    bind_link_update(fs, "delete from bind_links where path = ?", link);
}

extern int fakefs_rebuild(struct fakefs_db *fs, int root_fd);
extern int fakefs_migrate(struct fakefs_db *fs, int root_fd);

int fake_db_init(struct fakefs_db *fs, const char *db_path, int root_fd) {
    fs->checkpoint_db = NULL;
    int err = sqlite3_open_v2(db_path, &fs->db, SQLITE_OPEN_READWRITE, NULL);
    if (err != SQLITE_OK) {
        printk("error opening database: %s\n", sqlite3_errmsg(fs->db));
        sqlite3_close(fs->db);
        return _EINVAL;
    }
    sqlite3_busy_timeout(fs->db, 5000);
    sqlite3_create_function(fs->db, "change_prefix", 3, SQLITE_UTF8 | SQLITE_DETERMINISTIC, NULL, sqlite_func_change_prefix, NULL, NULL);

    // [T-fakefs-db-init-no-die] Every prepare/step below now fails the mount
    // (return _EIO) instead of die()-ing the whole app on a SQLite error. The
    // caller (fakefs mount) already handles a negative return gracefully.
    if (db_exec_oneshot(fs, "pragma journal_mode=wal") != SQLITE_OK) goto init_fail;
    if (db_exec_oneshot(fs, "pragma foreign_keys=true") != SQLITE_OK) goto init_fail;

    // N18: Apple-friendly sqlite tuning. The fakefs db is read-mostly
    // during normal use (writes happen for chmod / chown / mknod / new
    // files). N17 signpost data showed 78K db_exec calls totaling
    // 122ms = 8% of npm --version user CPU. Three knobs help on macOS:
    //
    //  - PRAGMA mmap_size: lets sqlite read pages directly through
    //    mmap instead of read() syscalls. The OS's unified buffer
    //    cache then serves repeated reads at memcpy speed.
    //  - PRAGMA cache_size (negative => KB of in-process page cache):
    //    sqlite default is 2 MB; bump to 64 MB so the working set fits.
    //  - PRAGMA synchronous=NORMAL: WAL with NORMAL is durable across
    //    process crashes (like FULL) but skips an fsync per commit,
    //    cheap when fakefs writes are infrequent.
    //  - PRAGMA temp_store=MEMORY: keeps sort/temp tables off disk.
    //  - PRAGMA fullfsync / checkpoint_fullfsync OFF: Apple's sqlite syncs
    //    with F_FULLFSYNC (the drive's cache flushed too; tens of ms on an
    //    external disk), at every checkpoint: a git init or untar spent
    //    most of its time there. The files' data is never synced unless the
    //    guest asks, so meta.db flushed to the platter protects nothing a
    //    plain fsync() does not.
    static const char *tuning[] = {
        "pragma mmap_size=268435456",   // 256 MB
        "pragma cache_size=-65536",     // 64 MB in-process page cache
        "pragma synchronous=NORMAL",
        "pragma fullfsync=OFF",
        "pragma checkpoint_fullfsync=OFF",
        "pragma temp_store=MEMORY",
        // (used only if db_checkpoint cannot be, below)
        // a checkpoint (and its syncs) every 10000 pages of WAL rather than
        // 1000: creating or removing many files (an untar, npm install, rm -r
        // of node_modules) synced all the time, and spent most of its time
        // there. Commits are as durable as before; the WAL is checkpointed
        // when the last connection closes anyway.
        "pragma wal_autocheckpoint=10000",
    };
    for (size_t ti = 0; ti < sizeof(tuning)/sizeof(tuning[0]); ti++) {
        // Tuning pragmas are best-effort: a failure here only loses a perf knob,
        // not correctness, so log and continue rather than fail the mount.
        if (db_exec_oneshot(fs, tuning[ti]) != SQLITE_OK)
            printk("fakefs db init: tuning pragma failed (continuing): %s\n", tuning[ti]);
    }

#if DEBUG_sql
    sqlite3_trace_v2(mount->db, SQLITE_TRACE_STMT, trace_callback, NULL);
#endif

    err = fakefs_migrate(fs, root_fd);
    if (err < 0)
        return err;

    // after the filesystem is compressed, transmitted, and uncompressed, the
    // inode numbers will be different. to detect this, the inode of the
    // database file is stored inside the database and compared with the actual
    // database file inode, and if they're different we rebuild the database.
    struct stat statbuf;
    if (stat(db_path, &statbuf) < 0) ERRNO_DIE("stat database");
    ino_t db_inode = statbuf.st_ino;
    sqlite3_stmt *statement = NULL;
    bool inode_saved = false;   // then nothing to write (a write costs the start a WAL sync)
    if (db_prepare_checked(fs, "select db_inode from meta", &statement) != SQLITE_OK) goto init_fail;
    if (db_step_checked(fs, statement, "select db_inode from meta") == SQLITE_ROW) {
        inode_saved = (uint64_t) sqlite3_column_int64(statement, 0) == db_inode;
        if (!inode_saved) {
            sqlite3_finalize(statement);
            statement = NULL;
            // The rebuild puts hard links back. Without any it would only lose
            // files; fake_links_init() does what is to be done then.
            fs->moved = true;
            int err = fs->no_hardlinks ? 0 : fakefs_rebuild(fs, root_fd);
            if (err < 0) {
                return err;
            }
        }
    }
    if (statement != NULL)
        sqlite3_finalize(statement);

    // save current inode
    if (!inode_saved) {
        if (db_prepare_checked(fs, "update meta set db_inode = ?", &statement) != SQLITE_OK) goto init_fail;
        sqlite3_bind_int64(statement, 1, (int64_t) db_inode);
        int meta_rc = db_step_checked(fs, statement, "update meta set db_inode = ?");
        if (meta_rc != SQLITE_DONE && meta_rc != SQLITE_ROW && meta_rc != SQLITE_OK) {
            sqlite3_finalize(statement);
            goto init_fail;
        }
        sqlite3_finalize(statement);
    }

    // [T-ish-fakefs-mount-orphans] Delete orphaned stats. Only inodes that lost
    // a path and whose cleanup never ran (the process died while the file was
    // still open) can be orphans, and those are listed in `orphans` -- the
    // full-table `not exists` sweep this replaces cost ~0.3 s per mount on a
    // 1.5M-row stats table. Migration 4 did one last full sweep.
    bool orphans = true;
    if (db_prepare_checked(fs, "select exists (select 1 from orphans)", &statement) != SQLITE_OK) goto init_fail;
    if (db_step_checked(fs, statement, "select exists (select 1 from orphans)") == SQLITE_ROW)
        orphans = sqlite3_column_int(statement, 0) != 0;
    sqlite3_finalize(statement);
    if (orphans) {
        if (db_exec_oneshot(fs, "delete from stats where inode in (select inode from orphans) "
                                "and not exists (select 1 from paths where inode = stats.inode)") != SQLITE_OK)
            goto init_fail;
        if (db_exec_oneshot(fs, "delete from orphans") != SQLITE_OK)
            goto init_fail;
    }

    // the automatic checkpoint set above stays if this cannot be had
    fs->checkpoint_db = NULL;
    fs->checkpoint_lock = NULL;
    fs->wal_pages = 0;
    fs->checkpoint_at = CHECKPOINT_PAGES;
    pthread_mutex_init(&fs->checkpoint_wake_lock, NULL);
    pthread_cond_init(&fs->checkpoint_wake, NULL);
    fs->checkpoint_thread_on = fs->checkpoint_wanted = fs->checkpoint_quit = false;
    sqlite3 *checkpoint_db = NULL;
    if (sqlite3_open_v2(db_path, &checkpoint_db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
            // (reads the header, so that it knows of the WAL)
            sqlite3_exec(checkpoint_db, "pragma synchronous=NORMAL; pragma fullfsync=OFF; pragma checkpoint_fullfsync=OFF; "
                "pragma cache_size=-64; select count(*) from sqlite_master",
                NULL, NULL, NULL) == SQLITE_OK &&
            (fs->checkpoint_lock = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST)) != NULL) {
        fs->checkpoint_db = checkpoint_db;
        sqlite3_wal_hook(fs->db, db_wal_hook, fs);
    } else {
        sqlite3_close(checkpoint_db);
    }

    fs->lock = sqlite3_mutex_alloc(SQLITE_MUTEX_FAST);
    fs->txn = TXN_NONE;
    fs->gen = 1;
    fs->cache = calloc(1, sizeof(struct meta_cache));   // NULL: nothing remembered
    // [T-fakefs-db-init-no-die] Each cached statement must prepare successfully;
    // a NULL would crash later at runtime. On any failure, fail the mount.
#define PREPARE_OR_FAIL(field, sql) \
    if (db_prepare_checked(fs, (sql), &fs->stmt.field) != SQLITE_OK) goto init_fail
    PREPARE_OR_FAIL(begin_deferred, "begin deferred");
    PREPARE_OR_FAIL(begin_immediate, "begin immediate");
    PREPARE_OR_FAIL(commit, "commit");
    PREPARE_OR_FAIL(rollback, "rollback");
    PREPARE_OR_FAIL(data_version, "pragma data_version");
    PREPARE_OR_FAIL(path_get_inode, "select inode from paths where path = ?");
    PREPARE_OR_FAIL(path_read_stat, "select inode, stat from stats natural join paths where path = ?");
    PREPARE_OR_FAIL(path_create_stat, "insert into stats (stat) values (?)");
    PREPARE_OR_FAIL(path_create_path, "insert or replace into paths values (?, last_insert_rowid())");
    PREPARE_OR_FAIL(inode_read_stat, "select stat from stats where inode = ?");
    PREPARE_OR_FAIL(inode_write_stat, "update stats set stat = ? where inode = ?");
    PREPARE_OR_FAIL(path_link, "insert or replace into paths (path, inode) values (?, ?)");
    PREPARE_OR_FAIL(path_unlink, "delete from paths where path = ?");
    PREPARE_OR_FAIL(path_rename, "update or replace paths set path = change_prefix(path, ?, ?) "
            "where (path >= ? and path < ?) or path = ?");
    PREPARE_OR_FAIL(path_from_inode, "select path from paths where inode = ?");
    PREPARE_OR_FAIL(try_cleanup_inode, "delete from stats where inode = ? and not exists (select 1 from paths where inode = stats.inode)");
    PREPARE_OR_FAIL(orphan_note, "insert or ignore into orphans (inode) values (?)");
    PREPARE_OR_FAIL(orphan_clear, "delete from orphans where inode = ?");
#undef PREPARE_OR_FAIL
    return 0;

init_fail:
    // [T-fakefs-db-init-no-die] A SQLite error during init no longer aborts the
    // whole app. Close the half-open db and return an error so the fakefs mount
    // fails gracefully (the caller handles a negative return).
    printk("fakefs db init: FAILED for %s — mount aborted (app kept alive)\n", db_path);
    if (fs->checkpoint_db) {
        db_checkpoint_stop(fs);
        sqlite3_close(fs->checkpoint_db);
        fs->checkpoint_db = NULL;
        sqlite3_mutex_free(fs->checkpoint_lock);
    }
    if (fs->db) {
        sqlite3_close(fs->db);
        fs->db = NULL;
    }
    return _EIO;
}

int fake_db_deinit(struct fakefs_db *fs) {
    if (fs->db) {
        sqlite3_finalize(fs->stmt.begin_deferred);
        sqlite3_finalize(fs->stmt.begin_immediate);
        sqlite3_finalize(fs->stmt.commit);
        sqlite3_finalize(fs->stmt.rollback);
        sqlite3_finalize(fs->stmt.path_get_inode);
        sqlite3_finalize(fs->stmt.path_read_stat);
        sqlite3_finalize(fs->stmt.path_create_stat);
        sqlite3_finalize(fs->stmt.path_create_path);
        sqlite3_finalize(fs->stmt.inode_read_stat);
        sqlite3_finalize(fs->stmt.inode_write_stat);
        sqlite3_finalize(fs->stmt.path_link);
        sqlite3_finalize(fs->stmt.path_unlink);
        sqlite3_finalize(fs->stmt.path_rename);
        sqlite3_finalize(fs->stmt.path_from_inode);
        sqlite3_finalize(fs->stmt.try_cleanup_inode);
        sqlite3_finalize(fs->stmt.orphan_note);
        sqlite3_finalize(fs->stmt.orphan_clear);
        sqlite3_finalize(fs->stmt.data_version);
        free(fs->cache);
        fs->cache = NULL;
        if (fs->checkpoint_db != NULL) {
            db_checkpoint_stop(fs);
        sqlite3_close(fs->checkpoint_db);
            fs->checkpoint_db = NULL;
            sqlite3_mutex_free(fs->checkpoint_lock);
        }
        return sqlite3_close(fs->db);
    }
    return SQLITE_OK;
}
