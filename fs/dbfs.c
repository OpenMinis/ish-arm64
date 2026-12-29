#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "debug.h"
#include "fs/dbfs.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/stat.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "platform/platform.h"
#include "util/hostfd.h"
#include "util/sync.h"

#define ROOT_INO 1
// How long a small file may stay changed in memory only.
#define WRITE_BACK_NS (5 * 1000000000LL)
// Names nobody uses are remembered up to this many.
#define IDLE_NAMES 8192
#define NAME_BUCKETS 4096
#define NODE_BUCKETS 1024

enum place {
    IN_DB = 1,  // small: a row of "contents"; in memory while open
    IN_FILE,    // data/<ino>
    IN_LONGER_FILE, // only in the database: the same, with node->longer
};

struct node {
    uint64_t ino;
    struct node *next;          // of its bucket
    // By fs->lock:
    unsigned refs;              // names and descriptors that have it
    unsigned opens;             // descriptors
    // Changed with both locks, read with either:
    uint32_t mode, uid, gid, rdev, nlink;
    enum place place;
    // By `lock` (always taken after fs->lock):
    lock_t lock;
    struct timespec atime, mtime, ctime;
    uint64_t size;
    char *content;              // of a small one, and of a link: NULL until it is needed
    size_t room;
    bool changed;
    int64_t changed_since;
    int host;                   // data/<ino>, or -1
    unsigned maps;              // guests' mappings of data/<ino>
    bool longer;                // data/<ino> is longer than the file, which has `size`: see resize_file
};

// A name in a folder. Those that are not there are remembered, too (without a node).
struct name {
    struct name *parent;
    struct name *next;          // of its bucket
    struct list idle;
    struct node *node;
    unsigned refs;              // names under it, and descriptors
    bool gone;                  // removed or replaced; found by nobody
    unsigned length;
    char *text;
};

enum {
    GET_NODE, PUT_NODE, DROP_NODE, GET_CONTENT, PUT_CONTENT, DROP_CONTENT, GET_NAME, PUT_NAME, DROP_NAME, DROP_NAMES, LIST_NAMES,
    GET_ATTR, PUT_ATTR, DROP_ATTR, DROP_ATTRS, BEGIN, COMMIT, ROLLBACK, MARK, KEEP, UNDO, STATEMENTS
};

struct dbfs {
    lock_t lock;
    bool in_memory;
    int dir, data;              // the store, and its folder "data"
    dev_t_ dev;
    sqlite3 *db;
    sqlite3_stmt *sql[STATEMENTS];
    uint64_t next_ino;
    bool group;                 // one is open (dbfs_group): only `owner` gets in
    pthread_t owner;
    cond_t group_ended;
    int lost;                   // the error with which SQLite gave up the group
    uint64_t *erased;           // numbers whose files of the host's go after the group's commit
    size_t erased_count, erased_room;
    struct name *root;
    struct name *names[NAME_BUCKETS];
    struct node *nodes[NODE_BUCKETS];
    struct list idle;
    unsigned idle_count;
};

struct snapshot {
    size_t count, room;
    struct entry { uint64_t ino; byte_t type; char *text; } *entries;
};

// fd->fs_data
struct open {
    struct name *name;
    struct node *node;
    struct snapshot *list;
    bool reads, writes;
};

static struct dbfs *of(struct mount *mount) { return mount->data; }

static struct timespec now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t;
}
static int64_t ns(struct timespec t) { return t.tv_sec * 1000000000LL + t.tv_nsec; }
static struct timespec from_ns(int64_t t) {
    int64_t s = t / 1000000000, rest = t % 1000000000;
    if (rest < 0) {
        rest += 1000000000;
        s--;
    }
    return (struct timespec) {.tv_sec = s, .tv_nsec = rest};
}

// ==== The database ====

static const char *const statements[STATEMENTS] = {
    [GET_NODE] = "select mode, uid, gid, rdev, nlink, size, atime, mtime, ctime, place from nodes where ino = ?",
    [PUT_NODE] = "insert or replace into nodes (ino, mode, uid, gid, rdev, nlink, size, atime, mtime, ctime, place) values (?,?,?,?,?,?,?,?,?,?,?)",
    [DROP_NODE] = "delete from nodes where ino = ?",
    [GET_CONTENT] = "select data from contents where ino = ?",
    [PUT_CONTENT] = "insert or replace into contents (ino, data) values (?, ?)",
    [DROP_CONTENT] = "delete from contents where ino = ?",
    [GET_NAME] = "select ino from names where parent = ? and name = ?",
    [PUT_NAME] = "insert or replace into names (parent, name, ino) values (?, ?, ?)",
    [DROP_NAME] = "delete from names where parent = ? and name = ?",
    [DROP_NAMES] = "delete from names where parent = ?",
    [LIST_NAMES] = "select l.name, l.ino, n.mode from names l join nodes n on n.ino = l.ino where l.parent = ?",
    [GET_ATTR] = "select value from attributes where ino = ? and name = ?",
    [PUT_ATTR] = "insert or replace into attributes (ino, name, value) values (?, ?, ?)",
    [DROP_ATTR] = "delete from attributes where ino = ? and name = ?",
    [DROP_ATTRS] = "delete from attributes where ino = ?",
    [BEGIN] = "begin immediate",
    [COMMIT] = "commit",
    [ROLLBACK] = "rollback",
    [MARK] = "savepoint one",
    [KEEP] = "release one",
    [UNDO] = "rollback to one",
};

// SQLite's errors, as a disk's.
static int db_error(struct dbfs *fs) {
    int code = sqlite3_errcode(fs->db);
    printk("dbfs: %s\n", sqlite3_errmsg(fs->db));
    return code == SQLITE_FULL || sqlite3_system_errno(fs->db) == ENOSPC ? _ENOSPC : _EIO;
}

// Runs a statement that gives no rows, with what was bound to it.
static int run(struct dbfs *fs, int which) {
    sqlite3_stmt *s = fs->sql[which];
    int result = sqlite3_step(s), err = result == SQLITE_DONE || result == SQLITE_ROW ? 0 : db_error(fs);
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    return err;
}

static int run_ino(struct dbfs *fs, int which, uint64_t ino) {
    sqlite3_bind_int64(fs->sql[which], 1, (int64_t) ino);
    return run(fs, which);
}

static void erase_file(struct dbfs *fs, uint64_t ino);

// One change is a transaction. In a group it is a part of the group's.
static int begin(struct dbfs *fs) { return fs->lost ? fs->lost : run(fs, fs->group ? MARK : BEGIN); }

// Ends what `begin` began: all of it, or with an error nothing of it.
static int end(struct dbfs *fs, int err) {
    if (!fs->group) {
        if (err == 0)
            err = run(fs, COMMIT);
        if (err < 0)
            run(fs, ROLLBACK);
        return err;
    }
    if (err < 0 && fs->lost == 0 && sqlite3_get_autocommit(fs->db))
        fs->lost = err;
    if (fs->lost)
        return fs->lost;
    if (err < 0)
        run(fs, UNDO);
    run(fs, KEEP);
    return err;
}

static int put_name(struct dbfs *fs, uint64_t parent, const char *text, size_t length, uint64_t ino) {
    sqlite3_stmt *s = fs->sql[PUT_NAME];
    sqlite3_bind_int64(s, 1, (int64_t) parent);
    sqlite3_bind_blob(s, 2, text, (int) length, SQLITE_STATIC);
    sqlite3_bind_int64(s, 3, (int64_t) ino);
    return run(fs, PUT_NAME);
}

static int put_node(struct dbfs *fs, struct node *node) {
    sqlite3_stmt *s = fs->sql[PUT_NODE];
    int64_t values[] = {(int64_t) node->ino, node->mode, node->uid, node->gid, node->rdev, node->nlink, (int64_t) node->size,
                        ns(node->atime), ns(node->mtime), ns(node->ctime), node->longer ? IN_LONGER_FILE : node->place};
    for (int i = 0; i < 11; i++)
        sqlite3_bind_int64(s, i + 1, values[i]);
    return run(fs, PUT_NODE);
}

static int put_content(struct dbfs *fs, struct node *node) {
    sqlite3_stmt *s = fs->sql[PUT_CONTENT];
    sqlite3_bind_int64(s, 1, (int64_t) node->ino);
    sqlite3_bind_blob(s, 2, node->content != NULL ? node->content : "", (int) node->size, SQLITE_STATIC);
    return run(fs, PUT_CONTENT);
}

// ==== Nodes ====

static void data_name(char *out, size_t size, uint64_t ino) { snprintf(out, size, "%" PRIu64, ino); }

static struct node *node_new(uint64_t ino) {
    struct node *node = calloc(1, sizeof(struct node));
    if (node == NULL)
        return NULL;
    node->ino = ino;
    node->host = -1;
    lock_init(&node->lock);
    return node;
}

static void node_free(struct node *node) {
    if (node->host >= 0)
        close(node->host);
    free(node->content);
    free(node);
}

static void node_keep(struct dbfs *fs, struct node *node) {
    struct node **bucket = &fs->nodes[node->ino % NODE_BUCKETS];
    node->next = *bucket;
    *bucket = node;
}

// The node with this number. NULL with *err.
static struct node *node_get(struct dbfs *fs, uint64_t ino, int *err) {
    for (struct node *node = fs->nodes[ino % NODE_BUCKETS]; node != NULL; node = node->next) {
        if (node->ino == ino)
            return node;
    }
    struct node *node = node_new(ino);
    if (node == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    sqlite3_stmt *s = fs->sql[GET_NODE];
    sqlite3_bind_int64(s, 1, (int64_t) ino);
    int result = sqlite3_step(s);
    if (result == SQLITE_ROW) {
        node->mode = (uint32_t) sqlite3_column_int64(s, 0);
        node->uid = (uint32_t) sqlite3_column_int64(s, 1);
        node->gid = (uint32_t) sqlite3_column_int64(s, 2);
        node->rdev = (uint32_t) sqlite3_column_int64(s, 3);
        node->nlink = (uint32_t) sqlite3_column_int64(s, 4);
        node->size = (uint64_t) sqlite3_column_int64(s, 5);
        node->atime = from_ns(sqlite3_column_int64(s, 6));
        node->mtime = from_ns(sqlite3_column_int64(s, 7));
        node->ctime = from_ns(sqlite3_column_int64(s, 8));
        node->place = (enum place) sqlite3_column_int(s, 9);
        node->longer = node->place == IN_LONGER_FILE;
        if (node->longer)
            node->place = IN_FILE;
    }
    sqlite3_reset(s);
    if (result != SQLITE_ROW) {
        *err = result == SQLITE_DONE ? _EIO : db_error(fs);
        node_free(node);
        return NULL;
    }
    node_keep(fs, node);
    return node;
}

// Its rows and its file go. In a transaction.
static int erase(struct dbfs *fs, struct node *node) {
    int err = run_ino(fs, DROP_NODE, node->ino);
    if (err == 0)
        err = run_ino(fs, DROP_ATTRS, node->ino);
    if (err == 0 && (S_ISREG(node->mode) || S_ISLNK(node->mode)))
        err = run_ino(fs, DROP_CONTENT, node->ino);
    if (err == 0 && S_ISDIR(node->mode))
        err = run_ino(fs, DROP_NAMES, node->ino);
    return err;
}

// What the host has of it. The database is not to name a file that is gone.
static void erase_file(struct dbfs *fs, uint64_t ino) {
    if (fs->group) {
        if (fs->erased_count == fs->erased_room) {
            size_t room = fs->erased_room ? fs->erased_room * 2 : 16;
            uint64_t *more = realloc(fs->erased, room * sizeof(*more));
            if (more == NULL)
                return; // when it is mounted next (clean)
            fs->erased = more;
            fs->erased_room = room;
        }
        fs->erased[fs->erased_count++] = ino;
        return;
    }
    char text[32];
    data_name(text, sizeof(text), ino);
    unlinkat(fs->data, text, 0);
}

static void erase_content(struct dbfs *fs, struct node *node) {
    if (node->place == IN_FILE && fs->data >= 0)
        erase_file(fs, node->ino);
}

static void node_ref(struct node *node) { node->refs++; }

static void node_unref(struct dbfs *fs, struct node *node) {
    if (node == NULL || --node->refs > 0)
        return;
    struct node **link = &fs->nodes[node->ino % NODE_BUCKETS];
    while (*link != node)
        link = &(*link)->next;
    *link = node->next;
    node_free(node);
}

// A node's row, by itself.
static int put(struct dbfs *fs, struct node *node) {
    int err = begin(fs);
    return err < 0 ? err : end(fs, put_node(fs, node));
}

// ==== What a file has in it ====

// Needs both locks.
static int load(struct dbfs *fs, struct node *node) {
    if (node->content != NULL || node->place != IN_DB)
        return 0;
    sqlite3_stmt *s = fs->sql[GET_CONTENT];
    sqlite3_bind_int64(s, 1, (int64_t) node->ino);
    int result = sqlite3_step(s), err = 0;
    size_t size = result == SQLITE_ROW ? (size_t) sqlite3_column_bytes(s, 0) : 0;
    if (result != SQLITE_ROW && result != SQLITE_DONE) {
        err = db_error(fs);
    } else if ((node->content = malloc(size + 1)) == NULL) {
        err = _ENOMEM;
    } else {
        if (size > 0)
            memcpy(node->content, sqlite3_column_blob(s, 0), size);
        node->room = size + 1;
        node->size = size;
    }
    sqlite3_reset(s);
    return err;
}

static int write_all(int fd, const void *data, size_t size) {
    for (size_t done = 0; done < size; ) {
        ssize_t n = write(fd, (const char *) data + done, size - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? errno_map() : _EIO;
        done += (size_t) n;
    }
    return 0;
}

// Opens data/<ino> into node->host.
static int open_file(struct dbfs *fs, struct node *node, int flags) {
    if (node->host >= 0)
        return 0;
    char text[32];
    data_name(text, sizeof(text), node->ino);
    node->host = openat(fs->data, text, O_RDWR | O_CLOEXEC | flags, 0600);
    return node->host < 0 ? errno_map() : 0;
}

// Saves a file whose content has moved: `before` is where it was. Undoes the move with an error. Both locks.
static int moved(struct dbfs *fs, struct node *node, enum place before) {
    int err = begin(fs);
    if (err == 0) {
        err = node->place == IN_DB ? put_content(fs, node) : run_ino(fs, DROP_CONTENT, node->ino);
        if (err == 0)
            err = put_node(fs, node);
        err = end(fs, err);
    }
    if (err == 0) {
        node->changed = false;
        return 0;
    }
    if (node->place == IN_FILE) {
        erase_content(fs, node);
        close(node->host);
        node->host = -1;
    }
    node->place = before;
    return err;
}

// Gives it a file of the host's. Both locks.
static int to_file(struct dbfs *fs, struct node *node) {
    if (node->place == IN_FILE)
        return 0;
    if (fs->in_memory)
        return _EFBIG;
    int err = load(fs, node);
    if (err < 0 || (err = open_file(fs, node, O_CREAT | O_TRUNC)) < 0)
        return err;
    struct timespec times[2] = {node->atime, node->mtime};
    enum place before = node->place;
    err = write_all(node->host, node->content, node->size);
    futimens(node->host, times);
    node->place = IN_FILE;
    if (err < 0) {
        erase_content(fs, node);
        close(node->host);
        node->host = -1;
        node->place = before;
        return err;
    }
    err = moved(fs, node, before);
    if (err == 0) {
        free(node->content);
        node->content = NULL;
    }
    return err;
}

// Writes a small one back. Both locks.
static int write_back(struct dbfs *fs, struct node *node) {
    if (!node->changed || node->place != IN_DB)
        return 0;
    if (node->nlink == 0) // nobody will read it again
        return 0;
    return moved(fs, node, IN_DB);
}

static uint64_t size_of(struct node *node) {
    struct stat host;
    return node->place == IN_FILE && !node->longer && node->host >= 0 && fstat(node->host, &host) == 0 ? (uint64_t) host.st_size : node->size;
}

// Makes a part of a host's file zeros.
static int clear(int host, uint64_t from, uint64_t to) {
    static const char zeros[DBFS_SMALL];
    // What is large may have holes, and those are not to be filled.
    uint64_t start = (from + sizeof(zeros) - 1) / sizeof(zeros) * sizeof(zeros), stop = to / sizeof(zeros) * sizeof(zeros);
    if (start < stop && platform_punch_hole(host, (off_t) start, (off_t) (stop - start))) {
        int err = clear(host, from, start);
        return err < 0 ? err : clear(host, stop, to);
    }
    while (from < to) {
        ssize_t n = pwrite(host, zeros, to - from < sizeof(zeros) ? (size_t) (to - from) : sizeof(zeros), (off_t) from);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? errno_map() : _EIO;
        from += (uint64_t) n;
    }
    return 0;
}

// A file that somebody has mapped is not cut at once where the host refuses that (Windows). It only is as long as `size` says from then on (node->longer): in the
// database, too, or it would be longer again after a sudden end. The rest of the host's file is zeros, as what a file grows by
// has to be, and goes when the last mapping has (settle).
static int resize_file(struct dbfs *fs, struct node *node, uint64_t size) {
    struct stat host;
    int err = open_file(fs, node, 0);
    if (err < 0)
        return err;
    if (fstat(node->host, &host) < 0)
        return errno_map();
    uint64_t before = node->longer ? node->size : (uint64_t) host.st_size;
    bool was_longer = node->longer;
    if (!PLATFORM_CUTS_MAPPED && node->maps > 0 && size < (uint64_t) host.st_size) {
        uint64_t old = node->size;
        node->size = size;
        node->longer = true;
        if ((err = put(fs, node)) < 0) {
            node->size = old;
            node->longer = was_longer;
            return err;
        }
        futimens(node->host, (struct timespec[2]) {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_NOW}});
        return size < before ? clear(node->host, size, before) : 0;
    }
    if (ftruncate(node->host, (off_t) size) < 0)
        return errno_map();
    node->size = size;
    node->longer = false;
    return was_longer ? put(fs, node) : 0;
}

// Cuts what is longer than its file, once nobody has it mapped. Both locks.
static void settle(struct dbfs *fs, struct node *node) {
    struct stat host;
    if (!node->longer || node->maps > 0 || open_file(fs, node, 0) < 0 || fstat(node->host, &host) < 0 || ftruncate(node->host, (off_t) node->size) < 0)
        return;
    // Nothing the guest did just now.
    futimens(node->host, (struct timespec[2]) {host.PLATFORM_ST_ATIM, host.PLATFORM_ST_MTIM});
    node->longer = false;
    put(fs, node);
}

static int resize(struct dbfs *fs, struct node *node, uint64_t size) {
    int err = load(fs, node);
    if (err == 0 && node->place == IN_DB && size > DBFS_SMALL && !fs->in_memory)
        err = to_file(fs, node);
    if (err < 0)
        return err;
    if (node->place == IN_FILE)
        return resize_file(fs, node, size);
    if (size + 1 > node->room) {
        char *more = realloc(node->content, size + 1);
        if (more == NULL)
            return _ENOMEM;
        node->content = more;
        node->room = size + 1;
    }
    if (size > node->size)
        memset(node->content + node->size, 0, size - node->size);
    node->size = size;
    node->mtime = node->ctime = now();
    if (!node->changed)
        node->changed_since = ns(node->mtime);
    node->changed = true;
    return node->opens > 0 ? 0 : write_back(fs, node);
}

// ==== Names ====

static unsigned bucket(const struct name *parent, const char *text, size_t length) {
    uint64_t hash = (uintptr_t) parent >> 4;
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ (unsigned char) text[i]) * 1099511628211ULL;
    return (unsigned) (hash ^ hash >> 32) % NAME_BUCKETS;
}

static void name_ref(struct dbfs *fs, struct name *name) {
    if (name->refs++ == 0 && !list_null(&name->idle)) {
        list_remove(&name->idle);
        fs->idle_count--;
    }
}

static void name_hide(struct dbfs *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    while (*link != NULL && *link != name)
        link = &(*link)->next;
    if (*link != NULL)
        *link = name->next;
    name->next = NULL;
}

static void name_show(struct dbfs *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    name->next = *link;
    *link = name;
}

static void name_unref(struct dbfs *fs, struct name *name);

static void name_free(struct dbfs *fs, struct name *name) {
    if (!list_null(&name->idle)) {
        list_remove(&name->idle);
        fs->idle_count--;
    }
    if (!name->gone)
        name_hide(fs, name);
    node_unref(fs, name->node);
    struct name *parent = name->parent;
    free(name->text);
    free(name);
    if (parent != NULL)
        name_unref(fs, parent);
}

static void name_unref(struct dbfs *fs, struct name *name) {
    if (--name->refs > 0)
        return;
    if (name->gone)
        return name_free(fs, name);
    list_add_tail(&fs->idle, &name->idle);
    fs->idle_count++;
}

// Whoever has it open keeps it; nobody finds it any more.
static void name_forget(struct dbfs *fs, struct name *name) {
    name_hide(fs, name);
    name->gone = true;
    node_unref(fs, name->node);
    name->node = NULL;
    if (name->refs == 0)
        name_free(fs, name);
}

static struct name *name_new(struct dbfs *fs, struct name *parent, const char *text, size_t length, struct node *node) {
    struct name *name = calloc(1, sizeof(struct name));
    if (name == NULL || (name->text = malloc(length + 1)) == NULL) {
        free(name);
        return NULL;
    }
    memcpy(name->text, text, length);
    name->text[length] = '\0';
    name->length = (unsigned) length;
    if (parent != NULL) {
        name->parent = parent;
        name_ref(fs, parent);
    }
    if ((name->node = node) != NULL)
        node_ref(node);
    name_show(fs, name);
    list_add_tail(&fs->idle, &name->idle);
    fs->idle_count++;
    return name;
}

static void enter(struct dbfs *fs) {
    lock(&fs->lock);
    while (fs->group && !pthread_equal(fs->owner, pthread_self()))
        wait_for_ignore_signals(&fs->group_ended, &fs->lock, NULL);
}
// Names nobody uses go here, and nowhere else: what was looked up is there until then.
static void leave(struct dbfs *fs) {
    while (fs->idle_count > IDLE_NAMES)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    unlock(&fs->lock);
}

// Looks a name up. It may have no node: then nothing is there.
static struct name *child(struct dbfs *fs, struct name *parent, const char *text, size_t length, int *err) {
    if (parent->node == NULL || !S_ISDIR(parent->node->mode)) {
        *err = parent->node == NULL ? _ENOENT : _ENOTDIR;
        return NULL;
    }
    for (struct name *name = fs->names[bucket(parent, text, length)]; name != NULL; name = name->next) {
        if (name->parent == parent && name->length == length && memcmp(name->text, text, length) == 0)
            return name;
    }
    struct node *node = NULL;
    sqlite3_stmt *s = fs->sql[GET_NAME];
    sqlite3_bind_int64(s, 1, (int64_t) parent->node->ino);
    sqlite3_bind_blob(s, 2, text, (int) length, SQLITE_STATIC);
    int result = sqlite3_step(s);
    uint64_t ino = result == SQLITE_ROW ? (uint64_t) sqlite3_column_int64(s, 0) : 0;
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    if (result != SQLITE_ROW && result != SQLITE_DONE) {
        *err = db_error(fs);
        return NULL;
    }
    if (ino != 0 && (node = node_get(fs, ino, err)) == NULL)
        return NULL;
    struct name *name = name_new(fs, parent, text, length, node);
    if (name == NULL)
        *err = _ENOMEM;
    return name;
}

// `path` is normalized. With `last`, stops at the folder and says what its last name is.
static struct name *walk(struct dbfs *fs, const char *path, const char **last, int *err) {
    struct name *name = fs->root;
    *err = 0;
    while (*path == '/') {
        const char *text = path + 1, *stop = strchr(text, '/');
        size_t length = stop != NULL ? (size_t) (stop - text) : strlen(text);
        if (length > NAME_MAX) {
            *err = _ENAMETOOLONG;
            return NULL;
        }
        if (last != NULL && stop == NULL) {
            *last = text;
            break;
        }
        name = child(fs, name, text, length, err);
        if (name != NULL && name->node == NULL && (stop != NULL || last == NULL))
            *err = _ENOENT;
        if (*err < 0)
            return NULL;
        path = text + length;
    }
    if (last != NULL && !S_ISDIR(name->node->mode)) {
        *err = _ENOTDIR;
        return NULL;
    }
    return name;
}

static struct name *walk_child(struct dbfs *fs, const char *path, struct name **parent, int *err) {
    const char *last = NULL;
    *parent = walk(fs, path, &last, err);
    if (*parent == NULL)
        return NULL;
    if (last == NULL) { // the root itself
        *err = _EBUSY;
        return NULL;
    }
    return child(fs, *parent, last, strlen(last), err);
}

// ==== Changes. All in a transaction, with fs->lock. ====

static int touch(struct dbfs *fs, struct node *folder) {
    lock(&folder->lock);
    folder->mtime = folder->ctime = now();
    int err = put_node(fs, folder);
    unlock(&folder->lock);
    return err;
}

// Takes a name out of the database.
static int cut(struct dbfs *fs, struct name *name) {
    sqlite3_stmt *s = fs->sql[DROP_NAME];
    sqlite3_bind_int64(s, 1, (int64_t) name->parent->node->ino);
    sqlite3_bind_blob(s, 2, name->text, (int) name->length, SQLITE_STATIC);
    return run(fs, DROP_NAME);
}

// One name less.
static int unlink_node(struct dbfs *fs, struct node *node) {
    lock(&node->lock);
    node->nlink--;
    node->ctime = now();
    int err = node->nlink > 0 || node->opens > 0 ? put_node(fs, node) : erase(fs, node);
    if (err < 0)
        node->nlink++;
    unlock(&node->lock);
    return err;
}

// After the transaction: the last name went, and nobody has it open.
static void unlinked(struct dbfs *fs, struct node *node) {
    if (node->nlink == 0 && node->opens == 0)
        erase_content(fs, node);
}

static struct node *make(struct dbfs *fs, struct name *name, mode_t_ mode, dev_t_ dev, const char *content, size_t size, int *err) {
    struct node *node = node_new(fs->next_ino);
    if (node == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    node->mode = mode;
    node->uid = current->euid;
    node->gid = current->egid;
    struct node *folder = name->parent->node;
    if (folder->mode & S_ISGID) {
        node->gid = folder->gid;
        if (S_ISDIR(mode))
            node->mode |= S_ISGID;
    }
    node->rdev = dev;
    node->nlink = 1;
    node->atime = node->mtime = node->ctime = now();
    bool has_content = S_ISREG(mode) || S_ISLNK(mode);
    node->place = IN_DB;
    if (has_content) {
        if ((node->content = malloc(size + 1)) == NULL) {
            node_free(node);
            *err = _ENOMEM;
            return NULL;
        }
        if (size > 0)
            memcpy(node->content, content, size);
        node->size = size;
        node->room = size + 1;
    }
    *err = begin(fs);
    if (*err == 0) {
        *err = put_node(fs, node);
        if (*err == 0 && has_content)
            *err = put_content(fs, node);
        if (*err == 0)
            *err = put_name(fs, name->parent->node->ino, name->text, name->length, node->ino);
        if (*err == 0)
            *err = touch(fs, name->parent->node);
        *err = end(fs, *err);
    }
    if (*err < 0) {
        node_free(node);
        return NULL;
    }
    fs->next_ino++;
    node_keep(fs, node);
    node_ref(node);
    name->node = node;
    return node;
}

// The host writes where the guest may not (dbfs_put).
static __thread bool is_host;
static bool is_readonly(struct mount *mount) { return mount->flags & MS_READONLY_ && !is_host; }

// ==== Folders ====

static bool snapshot_add(struct snapshot *list, uint64_t ino, uint32_t mode, const char *text, size_t length) {
    if (list->count == list->room) {
        size_t room = list->room ? list->room * 2 : 32;
        struct entry *more = realloc(list->entries, room * sizeof(*more));
        if (more == NULL)
            return false;
        list->entries = more;
        list->room = room;
    }
    char *copy = malloc(length + 1);
    if (copy == NULL)
        return false;
    memcpy(copy, text, length);
    copy[length] = '\0';
    list->entries[list->count++] = (struct entry) {.ino = ino, .type = (byte_t) ((mode & S_IFMT) >> 12), .text = copy};
    return true;
}

static void snapshot_free(struct snapshot *list) {
    if (list == NULL)
        return;
    for (size_t i = 0; i < list->count; i++)
        free(list->entries[i].text);
    free(list->entries);
    free(list);
}

// Everything in a folder, in order. With fs->lock.
static struct snapshot *list_folder(struct dbfs *fs, struct node *folder) {
    struct snapshot *list = calloc(1, sizeof(struct snapshot));
    if (list == NULL)
        return NULL;
    bool ok = true;
    sqlite3_stmt *s = fs->sql[LIST_NAMES];
    sqlite3_bind_int64(s, 1, (int64_t) folder->ino);
    while (ok && sqlite3_step(s) == SQLITE_ROW)
        ok = snapshot_add(list, (uint64_t) sqlite3_column_int64(s, 1), (uint32_t) sqlite3_column_int64(s, 2), sqlite3_column_blob(s, 0), (size_t) sqlite3_column_bytes(s, 0));
    sqlite3_reset(s);
    if (ok)
        return list;
    snapshot_free(list);
    return NULL;
}

static int is_empty(struct dbfs *fs, struct node *folder) {
    struct snapshot *list = list_folder(fs, folder);
    int result = list == NULL ? _ENOMEM : list->count == 0 ? 0 : _ENOTEMPTY;
    snapshot_free(list);
    return result;
}

// ==== File system operations ====

static const struct fd_ops dbfs_fdops;

static void fill(struct dbfs *fs, struct node *node, struct statbuf *stat) {
    lock(&node->lock);
    struct timespec atime = node->atime, mtime = node->mtime, ctime = node->ctime;
    uint64_t size = S_ISDIR(node->mode) ? 4096 : node->size;
    uint64_t blocks = (size + 511) / 512;
    if (S_ISREG(node->mode) && node->place == IN_FILE) {
        struct stat host;
        char text[32];
        data_name(text, sizeof(text), node->ino);
        if ((node->host >= 0 ? fstat(node->host, &host) : fstatat(fs->data, text, &host, 0)) == 0) {
            if (!node->longer)
                size = (uint64_t) host.st_size;
            blocks = (uint64_t) host.st_blocks;
            atime = host.PLATFORM_ST_ATIM;
            mtime = host.PLATFORM_ST_MTIM;
            if (ns(mtime) > ns(ctime))
                ctime = mtime;
        }
    }
    *stat = (struct statbuf) {
        .dev = fs->dev, .inode = node->ino, .mode = node->mode, .nlink = node->nlink, .uid = node->uid, .gid = node->gid, .rdev = node->rdev,
        .size = size, .blksize = 4096, .blocks = blocks,
        .atime = (dword_t) atime.tv_sec, .atime_nsec = (dword_t) atime.tv_nsec, .mtime = (dword_t) mtime.tv_sec, .mtime_nsec = (dword_t) mtime.tv_nsec,
        .ctime = (dword_t) ctime.tv_sec, .ctime_nsec = (dword_t) ctime.tv_nsec,
    };
    unlock(&node->lock);
}

static int dbfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct dbfs *fs = of(mount);
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL)
        fill(fs, name->node, stat);
    leave(fs);
    return err;
}

static int dbfs_fstat(struct fd *fd, struct statbuf *stat) {
    struct open *open = fd->fs_data;
    fill(of(fd->mount), open->node, stat);
    return 0;
}

static struct fd *dbfs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct dbfs *fs = of(mount);
    bool writes = flags & (O_WRONLY_ | O_RDWR_);
    if (is_readonly(mount) && (writes || flags & O_TRUNC_))
        return ERR_PTR(_EROFS);
    int err = 0;
    struct open *open = calloc(1, sizeof(struct open));
    struct fd *fd = fd_create(&dbfs_fdops);
    if (open == NULL || fd == NULL) {
        free(open);
        if (fd != NULL)
            fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    fd->real_fd = -1;
    enter(fs);
    struct name *name, *parent;
    if (flags & O_CREAT_ && *path != '\0') {
        name = walk_child(fs, path, &parent, &err);
        if (name != NULL && name->node != NULL && flags & O_EXCL_)
            err = _EEXIST;
        else if (name != NULL && name->node == NULL)
            err = is_readonly(mount) ? _EROFS : make(fs, name, S_IFREG | (mode & 07777), 0, NULL, 0, &err) == NULL ? err : 0;
    } else {
        name = walk(fs, path, NULL, &err);
    }
    struct node *node = err == 0 ? name->node : NULL;
    if (err == 0 && S_ISDIR(node->mode) && writes)
        err = _EISDIR;
    if (err == 0 && S_ISREG(node->mode)) {
        lock(&node->lock);
        if (flags & O_TRUNC_)
            err = resize(fs, node, 0);
        if (err == 0)
            err = node->place == IN_FILE ? open_file(fs, node, 0) : load(fs, node);
        if (err == 0)
            settle(fs, node); // if that failed before
        unlock(&node->lock);
    }
    if (err == 0) {
        name_ref(fs, name);
        node_ref(node);
        node->opens++;
        open->name = name;
        open->node = node;
        open->writes = writes;
        open->reads = !(flags & O_WRONLY_);
        fd->fs_data = open;
    }
    leave(fs);
    if (err < 0) {
        if (fd->fs_data != NULL) {
            fd->mount = mount;
            dbfs.close(fd);
            fd->mount = NULL;
        } else {
            free(open);
        }
        fd_close(fd);
        return ERR_PTR(err);
    }
    return fd;
}

static int dbfs_close(struct fd *fd) {
    struct dbfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    int proxy = atomic_load(&fd->flock_proxy);
    if (proxy != 0)
        close(proxy - 1); // its flock goes with it
    int err = 0;
    enter(fs);
    if (--node->opens == 0) {
        lock(&node->lock);
        if (node->nlink == 0) {
            err = begin(fs);
            if (err == 0)
                err = end(fs, erase(fs, node));
            erase_content(fs, node);
        } else {
            err = write_back(fs, node);
        }
        if (node->host >= 0) {
            close(node->host);
            node->host = -1;
        }
        if (S_ISREG(node->mode) && !node->changed && !fs->in_memory) {
            free(node->content);
            node->content = NULL;
        }
        unlock(&node->lock);
    }
    node_unref(fs, node);
    name_unref(fs, open->name);
    leave(fs);
    snapshot_free(open->list);
    free(open);
    fd->fs_data = NULL;
    return err;
}

static ssize_t dbfs_readlink(struct mount *mount, const char *path, char *buf, size_t size) {
    struct dbfs *fs = of(mount);
    int err;
    ssize_t result = 0;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && !S_ISLNK(name->node->mode))
        err = _EINVAL;
    if (err == 0) {
        struct node *node = name->node;
        lock(&node->lock);
        if ((err = load(fs, node)) == 0) {
            result = (ssize_t) (node->size < size ? node->size : size);
            memcpy(buf, node->content, (size_t) result);
        }
        unlock(&node->lock);
    }
    leave(fs);
    return err < 0 ? err : result;
}

static int add(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev, const char *content, size_t size) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == _EBUSY || (name != NULL && name->node != NULL))
        err = _EEXIST;
    if (err == 0)
        make(fs, name, mode, dev, content, size, &err);
    leave(fs);
    return err;
}

static int dbfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) { return add(mount, path, S_IFDIR | (mode & 07777), 0, NULL, 0); }
static int dbfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    return add(mount, path, mode, S_ISCHR(mode) || S_ISBLK(mode) ? dev : 0, NULL, 0);
}
static int dbfs_symlink(struct mount *mount, const char *target, const char *link) {
    return add(mount, link, S_IFLNK | 0777, 0, target, strlen(target));
}

static int dbfs_link(struct mount *mount, const char *src, const char *dst) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *from = walk(fs, src, NULL, &err), *parent, *to = err == 0 ? walk_child(fs, dst, &parent, &err) : NULL;
    if (err == 0 && to->node != NULL)
        err = _EEXIST;
    if (err == 0 && S_ISDIR(from->node->mode))
        err = _EPERM;
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = from->node;
        lock(&node->lock);
        node->nlink++;
        node->ctime = now();
        err = put_node(fs, node);
        if (err == 0)
            err = put_name(fs, parent->node->ino, to->text, to->length, node->ino);
        if (err == 0)
            err = touch(fs, parent->node);
        err = end(fs, err);
        if (err < 0)
            node->nlink--;
        unlock(&node->lock);
        if (err == 0) {
            node_ref(node);
            to->node = node;
        }
    }
    leave(fs);
    return err;
}

static int remove_name(struct mount *mount, const char *path, bool folder) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == 0 && name->node == NULL)
        err = _ENOENT;
    if (err == 0 && S_ISDIR(name->node->mode) != folder)
        err = folder ? _ENOTDIR : _EISDIR;
    if (err == 0 && folder)
        err = is_empty(fs, name->node);
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = name->node;
        err = cut(fs, name);
        if (err == 0)
            err = touch(fs, parent->node);
        if (err == 0)
            err = unlink_node(fs, node);
        err = end(fs, err);
        if (err == 0) {
            unlinked(fs, node);
            name_forget(fs, name);
        }
    }
    leave(fs);
    return err;
}

static int dbfs_unlink(struct mount *mount, const char *path) { return remove_name(mount, path, false); }
static int dbfs_rmdir(struct mount *mount, const char *path) { return remove_name(mount, path, true); }

static int dbfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *old, *new, *from = walk_child(fs, src, &old, &err), *to = err == 0 ? walk_child(fs, dst, &new, &err) : NULL;
    if (err == 0 && from->node == NULL)
        err = _ENOENT;
    // Two names of one file: both stay.
    if (err < 0 || from == to || from->node == to->node)
        goto out;
    struct node *node = from->node, *replaced = to->node;
    bool is_folder = S_ISDIR(node->mode);
    for (struct name *name = new; is_folder && name != NULL; name = name->parent) {
        if (name == from) {
            err = _EINVAL;
            goto out;
        }
    }
    // Onto a folder it is in.
    for (struct name *name = old; name != NULL; name = name->parent) {
        if (name == to) {
            err = _ENOTEMPTY;
            goto out;
        }
    }
    if (replaced != NULL) {
        if (is_folder && !S_ISDIR(replaced->mode))
            err = _ENOTDIR;
        else if (!is_folder && S_ISDIR(replaced->mode))
            err = _EISDIR;
        else if (is_folder)
            err = is_empty(fs, replaced);
        if (err < 0)
            goto out;
    }
    if ((err = begin(fs)) < 0)
        goto out;
    err = cut(fs, from);
    if (err == 0)
        err = put_name(fs, new->node->ino, to->text, to->length, node->ino);
    if (err == 0)
        err = touch(fs, old->node);
    if (err == 0 && new != old)
        err = touch(fs, new->node);
    if (err == 0 && replaced != NULL)
        err = unlink_node(fs, replaced);
    char *text = err == 0 ? strdup(to->text) : NULL;
    if (err == 0 && text == NULL)
        err = _ENOMEM;
    err = end(fs, err);
    if (err < 0) {
        free(text);
        goto out;
    }
    if (replaced != NULL)
        unlinked(fs, replaced);
    unsigned length = to->length;
    name_ref(fs, new);
    name_forget(fs, to);
    name_hide(fs, from);
    free(from->text);
    from->text = text;
    from->length = length;
    from->parent = new;
    name_unref(fs, old);
    name_show(fs, from);
out:
    leave(fs);
    return err;
}

// A new owner does not get the old one's rights.
static uint32_t without_ids(uint32_t mode) {
    if (!S_ISREG(mode))
        return mode;
    return mode & ~(S_ISUID | (mode & S_IXGRP ? S_ISGID : 0));
}

static int change(struct dbfs *fs, struct node *node, struct attr attr) {
    int err = 0;
    lock(&node->lock);
    if (attr.type == attr_size) {
        err = S_ISDIR(node->mode) ? _EISDIR : !S_ISREG(node->mode) ? _EINVAL : resize(fs, node, (uint64_t) attr.size);
    } else {
        struct { uint32_t mode, uid, gid; struct timespec ctime; } before = {node->mode, node->uid, node->gid, node->ctime};
        switch (attr.type) {
            case attr_uid: node->uid = attr.uid; node->mode = without_ids(node->mode); break;
            case attr_gid: node->gid = attr.gid; node->mode = without_ids(node->mode); break;
            case attr_mode: node->mode = (node->mode & S_IFMT) | (attr.mode & 07777); break;
            default: break;
        }
        node->ctime = now();
        if ((err = put(fs, node)) < 0) {
            node->mode = before.mode;
            node->uid = before.uid;
            node->gid = before.gid;
            node->ctime = before.ctime;
        }
    }
    unlock(&node->lock);
    return err;
}

static int dbfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(of(mount));
    struct name *name = walk(of(mount), path, NULL, &err);
    if (name != NULL)
        err = change(of(mount), name->node, attr);
    leave(of(mount));
    return err;
}

static int dbfs_fsetattr(struct fd *fd, struct attr attr) {
    if (is_readonly(fd->mount))
        return _EROFS;
    enter(of(fd->mount));
    struct open *open = fd->fs_data;
    int err = attr.type == attr_size && !open->writes ? _EINVAL : change(of(fd->mount), open->node, attr);
    leave(of(fd->mount));
    return err;
}

// With the lock of the file system. UTIME_NOW and UTIME_OMIT are the host's.
static int set_times(struct dbfs *fs, struct node *node, struct timespec atime, struct timespec mtime) {
    int err = 0;
    struct timespec t = now();
    lock(&node->lock);
    struct timespec times[2] = {atime, mtime};
    struct timespec *own[2] = {&node->atime, &node->mtime};
    for (int i = 0; i < 2; i++) {
        if (times[i].tv_nsec == UTIME_NOW)
            times[i] = t;
        if (times[i].tv_nsec != UTIME_OMIT)
            *own[i] = times[i];
    }
    node->ctime = t;
    if (S_ISREG(node->mode) && node->place == IN_FILE) {
        char text[32];
        data_name(text, sizeof(text), node->ino);
        if (utimensat(fs->data, text, times, 0) < 0)
            err = errno_map();
    }
    if (err == 0)
        err = put(fs, node);
    unlock(&node->lock);
    return err;
}

static int dbfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL)
        err = set_times(fs, name->node, atime, mtime);
    leave(fs);
    return err;
}

static int dbfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct dbfs *fs = of(fd->mount);
    if (is_readonly(fd->mount))
        return _EROFS;
    enter(fs);
    int err = set_times(fs, ((struct open *) fd->fs_data)->node, atime, mtime);
    leave(fs);
    return err;
}

static int dbfs_getpath(struct fd *fd, char *buf) {
    struct dbfs *fs = of(fd->mount);
    char *p = buf + MAX_PATH - 1;
    int err = 0;
    bool gone = false;
    *p = '\0';
    enter(fs);
    for (struct name *name = ((struct open *) fd->fs_data)->name; name->parent != NULL; name = name->parent) {
        gone |= name->gone;
        if (p - buf < (ptrdiff_t) name->length + 1 + 16) {
            err = _ENAMETOOLONG;
            break;
        }
        p -= name->length;
        memcpy(p, name->text, name->length);
        *--p = '/';
    }
    leave(fs);
    memmove(buf, p, strlen(p) + 1);
    if (gone)
        strcat(buf, " (deleted)");
    return err;
}

static int dbfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct dbfs *fs = of(mount);
    stat->bsize = stat->frsize = 4096;
    stat->namelen = NAME_MAX;
    struct statvfs host;
    if (!fs->in_memory && fstatvfs(fs->dir, &host) == 0) {
        uint64_t unit = host.f_frsize;
        stat->blocks = host.f_blocks * unit / 4096;
        stat->bfree = host.f_bfree * unit / 4096;
        stat->bavail = host.f_bavail * unit / 4096;
        stat->files = host.f_files;
        stat->ffree = host.f_ffree;
    }
    return 0;
}

static int dbfs_flock(struct fd *fd, int operation) {
    struct dbfs *fs = of(fd->mount);
    struct stat st = {0};
    if (!fs->in_memory)
        fstat(fs->dir, &st);
    return realfs_flock_as(fd, st.st_ino ^ (uint64_t) (uintptr_t) (fs->in_memory ? fs : NULL), ((struct open *) fd->fs_data)->node->ino, operation);
}

// ==== Descriptor operations ====

static ssize_t read_file(int host, void *buf, size_t size, off_t at) {
    ssize_t n;
    do {
        n = pread(host, buf, size, at);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? errno_map() : n;
}

// How much of a host's file is the guest's. With node->lock.
static size_t within(const struct node *node, size_t size, uint64_t at) {
    if (!node->longer)
        return size;
    uint64_t rest = at < node->size ? node->size - at : 0;
    return size < rest ? size : (size_t) rest;
}

static ssize_t read_at(struct node *node, void *buf, size_t size, uint64_t at) {
    // With node->lock.
    if (node->place == IN_DB) {
        if (at >= node->size)
            return 0;
        if (size > node->size - at)
            size = node->size - at;
        memcpy(buf, node->content + at, size);
        return (ssize_t) size;
    }
    return read_file(node->host, buf, within(node, size, at), (off_t) at);
}

static ssize_t dbfs_read(struct fd *fd, void *buf, size_t size) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(node->mode))
        return _EISDIR;
    lock(&node->lock);
    ssize_t n = read_at(node, buf, size, fd->offset);
    if (n > 0)
        fd->offset += (uint64_t) n;
    unlock(&node->lock);
    return n;
}

static ssize_t dbfs_pread(struct fd *fd, void *buf, size_t size, off_t at) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(node->mode))
        return _EISDIR;
    lock(&node->lock);
    // A file of the host's stays one while it is open: several may read it at once.
    int host = node->place == IN_FILE ? node->host : -1;
    ssize_t n = host < 0 ? read_at(node, buf, size, (uint64_t) at) : 0;
    size = within(node, size, (uint64_t) at);
    unlock(&node->lock);
    return host < 0 ? n : read_file(host, buf, size, at);
}

// - at: NULL: where the descriptor is. One that appends writes at the end, also when told where (as Linux does).
static ssize_t write_at(struct fd *fd, const void *buf, size_t size, const off_t *at) {
    struct dbfs *fs = of(fd->mount);
    struct node *node = ((struct open *) fd->fs_data)->node;
    if (!((struct open *) fd->fs_data)->writes)
        return _EBADF;
    if (size == 0)
        return 0;
    ssize_t n;
    bool stale = false, both = false;
    for (;;) {
        if (both)
            enter(fs);
        lock(&node->lock);
        uint64_t offset = at != NULL ? (uint64_t) *at : fd->offset;
        if (fd->flags & O_APPEND_)
            offset = size_of(node);
        if (node->place == IN_DB) {
            uint64_t end = offset + size;
            if (end > DBFS_SMALL && !fs->in_memory) {
                // It has outgrown the database.
                int err = both ? to_file(fs, node) : 0;
                unlock(&node->lock);
                if (both)
                    leave(fs);
                if (err < 0)
                    return err;
                both = true;
                continue;
            }
            if (end + 1 > node->room) {
                size_t room = end + 1 > node->room * 2 ? end + 1 : node->room * 2;
                char *more = realloc(node->content, room);
                if (more == NULL) {
                    unlock(&node->lock);
                    if (both)
                        leave(fs);
                    return _ENOMEM;
                }
                node->content = more;
                node->room = room;
            }
            if (offset > node->size)
                memset(node->content + node->size, 0, offset - node->size);
            memcpy(node->content + offset, buf, size);
            if (end > node->size)
                node->size = end;
            node->mtime = node->ctime = now();
            if (!node->changed)
                node->changed_since = ns(node->mtime);
            node->changed = true;
            stale = ns(node->mtime) - node->changed_since > WRITE_BACK_NS;
            n = (ssize_t) size;
        } else {
            // The database says how long it is.
            bool grows = node->longer && offset + size > node->size;
            if (grows && !both) {
                unlock(&node->lock);
                both = true;
                continue;
            }
            do {
                n = pwrite(node->host, buf, size, (off_t) offset);
            } while (n < 0 && errno == EINTR);
            if (n < 0)
                n = errno_map();
            if (n > 0 && grows && offset + (uint64_t) n > node->size) {
                struct stat host;
                node->size = offset + (uint64_t) n;
                node->longer = fstat(node->host, &host) < 0 || (uint64_t) host.st_size > node->size;
                put(fs, node);
            }
        }
        if (n > 0 && at == NULL)
            fd->offset = offset + (uint64_t) n;
        unlock(&node->lock);
        if (both)
            leave(fs);
        break;
    }
    if (stale) {
        enter(fs);
        lock(&node->lock);
        write_back(fs, node);
        unlock(&node->lock);
        leave(fs);
    }
    return n;
}

static ssize_t dbfs_write(struct fd *fd, const void *buf, size_t size) { return write_at(fd, buf, size, NULL); }
static ssize_t dbfs_pwrite(struct fd *fd, const void *buf, size_t size, off_t at) { return write_at(fd, buf, size, &at); }

static void dbfs_seekdir(struct fd *fd, unsigned long to) {
    struct open *open = fd->fs_data;
    if (to == 0) { // read anew
        snapshot_free(open->list);
        open->list = NULL;
    }
    fd->offset = to;
}

static off_t_ dbfs_lseek(struct fd *fd, off_t_ off, int whence) {
    struct node *node = ((struct open *) fd->fs_data)->node;
    if (S_ISDIR(node->mode)) {
        if (whence != LSEEK_SET || off < 0)
            return whence == LSEEK_CUR && off == 0 ? (off_t_) fd->offset : _EINVAL;
        dbfs_seekdir(fd, (unsigned long) off);
        return off;
    }
    if (whence == LSEEK_SET && off < 0)
        return _EINVAL;
    lock(&node->lock);
    int err = generic_seek(fd, off, whence, size_of(node));
    off_t_ result = err < 0 ? err : (off_t_) fd->offset;
    unlock(&node->lock);
    return result;
}

static int dbfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct dbfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!S_ISDIR(node->mode))
        return _ENOTDIR;
    if (open->list == NULL) {
        enter(fs);
        open->list = list_folder(fs, node);
        leave(fs);
        if (open->list == NULL)
            return _ENOMEM;
    }
    uint64_t at = fd->offset;
    if (at < 2) {
        struct name *parent = open->name->parent;
        entry->inode = at == 0 || parent == NULL || parent->node == NULL ? node->ino : parent->node->ino;
        entry->type = S_IFDIR >> 12;
        strcpy(entry->name, at == 0 ? "." : "..");
    } else if (at - 2 < open->list->count) {
        entry->inode = open->list->entries[at - 2].ino;
        entry->type = open->list->entries[at - 2].type;
        snprintf(entry->name, sizeof(entry->name), "%s", open->list->entries[at - 2].text);
    } else {
        return 0;
    }
    fd->offset++;
    return 1;
}

static unsigned long dbfs_telldir(struct fd *fd) { return fd->offset; }

// A mapping of data/<ino>. Its node stays: the mapping holds the descriptor, too.
struct map {
    struct dbfs *fs;
    struct node *node;
    void *memory;
    size_t size;
};

static void unmapped(void *owner) {
    struct map *map = owner;
    if (map->memory != NULL)
        munmap(map->memory, map->size);
    enter(map->fs);
    lock(&map->node->lock);
    map->node->maps--;
    settle(map->fs, map->node);
    unlock(&map->node->lock);
    leave(map->fs);
    free(map);
}

static int map_file(struct dbfs *fs, struct node *node, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct map *map = malloc(sizeof(struct map));
    if (map == NULL)
        return _ENOMEM;
    *map = (struct map) {.fs = fs, .node = node};
    // Counted before it is there, so that nobody cuts the file in between.
    lock(&node->lock);
    node->maps++;
    uint64_t size = size_of(node);
    // The host does not say when it was written to that way.
    if (flags & MMAP_SHARED && prot & P_WRITE)
        futimens(node->host, (struct timespec[2]) {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_NOW}});
    unlock(&node->lock);
    int err = realfs_map(node->host, 0, (off_t) size, mem, start, pages, offset, prot, flags);
    if (err < 0) {
        unmapped(map);
        return err;
    }
    struct data *data = mem_pt(mem, start)->data;
    map->memory = data->data;
    map->size = data->size;
    data->release = unmapped;
    data->owner = map;
    return err;
}

static int dbfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct dbfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!S_ISREG(node->mode))
        return _ENODEV;
    if (!open->reads || (flags & MMAP_SHARED && prot & P_WRITE && !open->writes))
        return _EACCES;
    if (node->place == IN_DB && flags & MMAP_SHARED && !fs->in_memory) {
        // Others are to see what is written there.
        enter(fs);
        lock(&node->lock);
        int err = to_file(fs, node);
        unlock(&node->lock);
        leave(fs);
        if (err < 0)
            return err;
    }
    if (node->place == IN_FILE)
        return map_file(fs, node, mem, start, pages, offset, prot, flags);
    if (flags & MMAP_SHARED && prot & P_WRITE)
        return _ENODEV;
    // A copy.
    size_t size = pages * PAGE_SIZE;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return _ENOMEM;
    lock(&node->lock);
    ssize_t n = read_at(node, memory, size, (uint64_t) offset);
    unlock(&node->lock);
    if (n < 0) {
        munmap(memory, size);
        return (int) n;
    }
    return pt_map(mem, start, pages, memory, 0, prot);
}

static int dbfs_poll(struct fd *UNUSED(fd)) { return POLLIN | POLLOUT; }

static ssize_t dbfs_ioctl_size(int cmd) { return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1; }

static int dbfs_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    struct node *node = ((struct open *) fd->fs_data)->node;
    lock(&node->lock);
    uint64_t size = size_of(node);
    *(dword_t *) arg = size > fd->offset ? (dword_t) (size - fd->offset) : 0;
    unlock(&node->lock);
    return 0;
}

static int dbfs_fsync(struct fd *fd) {
    struct dbfs *fs = of(fd->mount);
    struct node *node = ((struct open *) fd->fs_data)->node;
    enter(fs);
    lock(&node->lock);
    int err = write_back(fs, node), host = node->place == IN_FILE ? node->host : -1;
    unlock(&node->lock);
    leave(fs);
    if (err == 0 && host >= 0 && fsync(host) < 0)
        err = errno_map();
    return err;
}

// ==== For another file system on top ====

static ssize_t dbfs_getxattr(struct mount *mount, const char *path, const char *text, void *value, size_t size) {
    struct dbfs *fs = of(mount);
    int err;
    ssize_t result = 0;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL) {
        sqlite3_stmt *s = fs->sql[GET_ATTR];
        sqlite3_bind_int64(s, 1, (int64_t) name->node->ino);
        sqlite3_bind_text(s, 2, text, -1, SQLITE_STATIC);
        int found = sqlite3_step(s);
        if (found == SQLITE_ROW) {
            result = sqlite3_column_bytes(s, 0);
            if ((size_t) result > size)
                err = _ERANGE;
            else if (result > 0)
                memcpy(value, sqlite3_column_blob(s, 0), (size_t) result);
        } else {
            err = found == SQLITE_DONE ? _ENODATA : db_error(fs);
        }
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
    }
    leave(fs);
    return err < 0 ? err : result;
}

static int dbfs_setxattr(struct mount *mount, const char *path, const char *text, const void *value, size_t size) {
    struct dbfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && (err = begin(fs)) == 0) {
        int which = value != NULL ? PUT_ATTR : DROP_ATTR;
        sqlite3_stmt *s = fs->sql[which];
        sqlite3_bind_int64(s, 1, (int64_t) name->node->ino);
        sqlite3_bind_text(s, 2, text, -1, SQLITE_STATIC);
        if (value != NULL)
            sqlite3_bind_blob(s, 3, value, (int) size, SQLITE_STATIC);
        err = end(fs, run(fs, which));
    }
    leave(fs);
    return err;
}

// The database was rolled back: what is in memory is as it says again. Only what is open stays, with its content.
static void review(struct dbfs *fs) {
    fs->erased_count = 0;
    while (fs->idle_count > 0)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    for (int i = 0; i < NAME_BUCKETS; i++) {
        for (struct name *name = fs->names[i], *next; name != NULL; name = next) {
            next = name->next;
            if (name->parent == NULL || name->node == NULL)
                continue;
            sqlite3_stmt *s = fs->sql[GET_NAME];
            sqlite3_bind_int64(s, 1, (int64_t) name->parent->node->ino);
            sqlite3_bind_blob(s, 2, name->text, (int) name->length, SQLITE_STATIC);
            bool is_there = sqlite3_step(s) == SQLITE_ROW && (uint64_t) sqlite3_column_int64(s, 0) == name->node->ino;
            sqlite3_reset(s);
            sqlite3_clear_bindings(s);
            // One that is in use, so nothing else goes with it.
            if (!is_there)
                name_forget(fs, name);
        }
    }
    for (int i = 0; i < NODE_BUCKETS; i++) {
        for (struct node *node = fs->nodes[i]; node != NULL; node = node->next) {
            sqlite3_stmt *s = fs->sql[GET_NODE];
            sqlite3_bind_int64(s, 1, (int64_t) node->ino);
            bool is_there = sqlite3_step(s) == SQLITE_ROW;
            lock(&node->lock);
            node->nlink = is_there ? (uint32_t) sqlite3_column_int64(s, 4) : 0;
            if (is_there) {
                node->mode = (uint32_t) sqlite3_column_int64(s, 0);
                node->uid = (uint32_t) sqlite3_column_int64(s, 1);
                node->gid = (uint32_t) sqlite3_column_int64(s, 2);
            }
            sqlite3_reset(s);
            // It says where the content is now, too.
            if (is_there && node->place == IN_FILE)
                put(fs, node);
            else if (is_there && S_ISREG(node->mode) && node->content != NULL)
                node->changed = true;
            unlock(&node->lock);
        }
    }
}

static int dbfs_group(struct mount *mount, int step) {
    struct dbfs *fs = of(mount);
    int err = 0;
    enter(fs);
    if (step == GROUP_BEGIN_) {
        assert(!fs->group);
        if ((err = run(fs, BEGIN)) == 0) {
            fs->group = true;
            fs->owner = pthread_self();
        }
        leave(fs);
        return err;
    }
    err = fs->lost ? fs->lost : step == GROUP_END_ ? run(fs, COMMIT) : 0;
    bool undone = err < 0 || step == GROUP_UNDO_;
    if (undone && !sqlite3_get_autocommit(fs->db))
        run(fs, ROLLBACK);
    fs->group = false;
    fs->lost = 0;
    if (undone)
        review(fs);
    for (size_t i = 0; i < fs->erased_count; i++) {
        // It may have got one again.
        sqlite3_stmt *s = fs->sql[GET_NODE];
        sqlite3_bind_int64(s, 1, (int64_t) fs->erased[i]);
        bool is_used = sqlite3_step(s) == SQLITE_ROW && sqlite3_column_int(s, 9) >= IN_FILE;
        sqlite3_reset(s);
        if (!is_used)
            erase_file(fs, fs->erased[i]);
    }
    fs->erased_count = 0;
    notify(&fs->group_ended);
    leave(fs);
    return err;
}

// ==== Mounting ====

static const char *const schema =
    "create table if not exists meta (key text primary key, value) without rowid;"
    // atime, mtime, ctime: ns since 1970.
    "create table if not exists nodes (ino integer primary key, mode integer, uid integer, gid integer, rdev integer, nlink integer, size integer,"
    " atime integer, mtime integer, ctime integer, place integer);"
    "create table if not exists contents (ino integer primary key, data blob);"
    "create table if not exists names (parent integer, name blob, ino integer, primary key (parent, name)) without rowid;"
    "create table if not exists attributes (ino integer, name text, value blob, primary key (ino, name)) without rowid;";

static int64_t ask(sqlite3 *db, const char *sql, int64_t other) {
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK)
        return other;
    if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_type(s, 0) != SQLITE_NULL)
        other = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return other;
}

static int open_db(const char *store, sqlite3 **db, bool make) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/fs.db", store) >= (int) sizeof(path))
        return _ENAMETOOLONG;
    int flags = make ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READWRITE;
    int result = sqlite3_open_v2(*store ? path : ":memory:", db, flags | SQLITE_OPEN_NOMUTEX, NULL);
    if (result == SQLITE_OK) {
        // The first one only counts for a new file. A commit survives the app's end; not each is forced to the disk.
        result = sqlite3_exec(*db, "pragma auto_vacuum=incremental; pragma page_size=8192; pragma journal_mode=wal; pragma synchronous=normal;"
                              "pragma locking_mode=exclusive; pragma cache_size=-4096; pragma temp_store=memory;", NULL, NULL, NULL);
    }
    if (result == SQLITE_OK)
        return 0;
    printk("dbfs: %s: %s\n", store, *db != NULL ? sqlite3_errmsg(*db) : "no memory");
    sqlite3_close(*db);
    *db = NULL;
    return result == SQLITE_FULL ? _ENOSPC : _EIO;
}

// What a sudden end left: files removed while they were open, and content nobody knows of.
static void clean(struct dbfs *fs) {
    sqlite3_exec(fs->db, "delete from contents where ino in (select ino from nodes where nlink = 0); delete from nodes where nlink = 0;", NULL, NULL, NULL);
    int copy = host_dup(fs->data);
    DIR *dir = copy >= 0 ? fdopendir(copy) : NULL;
    if (dir == NULL)
        return;
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(fs->db, "select 1 from nodes where ino = ? and place >= ?", -1, &s, NULL) == SQLITE_OK) {
        for (struct dirent *entry; (entry = readdir(dir)) != NULL; ) {
            if (entry->d_name[0] == '.')
                continue;
            sqlite3_bind_int64(s, 1, (int64_t) strtoull(entry->d_name, NULL, 10));
            sqlite3_bind_int(s, 2, IN_FILE);
            if (sqlite3_step(s) == SQLITE_DONE)
                unlinkat(fs->data, entry->d_name, 0);
            sqlite3_reset(s);
        }
        sqlite3_finalize(s);
    }
    closedir(dir);
}

static void discard(struct dbfs *fs) {
    for (int i = 0; i < STATEMENTS; i++)
        sqlite3_finalize(fs->sql[i]);
    if (fs->db != NULL && !fs->in_memory)
        sqlite3_exec(fs->db, "pragma incremental_vacuum; pragma wal_checkpoint(truncate);", NULL, NULL, NULL);
    sqlite3_close(fs->db);
    if (fs->data >= 0)
        close(fs->data);
    if (fs->dir >= 0)
        close(fs->dir);
    cond_destroy(&fs->group_ended);
    free(fs->erased);
    free(fs);
}

static int dbfs_mount(struct mount *mount) {
    struct dbfs *fs = calloc(1, sizeof(struct dbfs));
    if (fs == NULL)
        return _ENOMEM;
    lock_init(&fs->lock);
    cond_init(&fs->group_ended);
    list_init(&fs->idle);
    fs->dir = fs->data = -1;
    fs->in_memory = mount->source[0] == '\0' || strcmp(mount->source, "none") == 0;
    fs->dev = mount_new_dev();
    int err = 0;
    if (err == 0 && !fs->in_memory) {
        fs->dir = open(mount->source, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fs->dir < 0 || (mkdirat(fs->dir, "data", 0700) < 0 && errno != EEXIST) ||
                (fs->data = openat(fs->dir, "data", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
            err = errno_map();
    }
    if (err == 0)
        err = open_db(fs->in_memory ? "" : mount->source, &fs->db, true);
    if (err == 0 && sqlite3_exec(fs->db, schema, NULL, NULL, NULL) != SQLITE_OK)
        err = db_error(fs);
    for (int i = 0; err == 0 && i < STATEMENTS; i++) {
        if (sqlite3_prepare_v3(fs->db, statements[i], -1, SQLITE_PREPARE_PERSISTENT, &fs->sql[i], NULL) != SQLITE_OK)
            err = db_error(fs);
    }
    if (err == 0) {
        fs->next_ino = (uint64_t) ask(fs->db, "select max(ino) from nodes", 0) + 1;
        if (!fs->in_memory)
            clean(fs);
        struct node *root;
        if (fs->next_ino == ROOT_INO) {
            if ((root = node_new(ROOT_INO)) == NULL) {
                err = _ENOMEM;
            } else {
                root->mode = S_IFDIR | 0755;
                root->nlink = 1;
                root->atime = root->mtime = root->ctime = now();
                root->place = IN_DB;
                node_keep(fs, root);
                fs->next_ino++;
                err = put(fs, root);
            }
        } else {
            root = node_get(fs, ROOT_INO, &err);
        }
        if (err == 0 && (fs->root = name_new(fs, NULL, "", 0, root)) == NULL)
            err = _ENOMEM;
        if (err == 0)
            name_ref(fs, fs->root);
    }
    if (err < 0) {
        discard(fs);
        return err;
    }
    mount->data = fs;
    return 0;
}

static int dbfs_umount(struct mount *mount) {
    struct dbfs *fs = of(mount);
    // Nobody has anything open: all is written back. Leaves go first, then what was above them.
    while (fs->idle_count > 0)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    fs->root->gone = true;
    name_hide(fs, fs->root);
    name_unref(fs, fs->root);
    discard(fs);
    mount->data = NULL;
    return 0;
}

const struct fs_ops dbfs = {
    .name = "dbfs", .magic = 0x64626673,
    .mount = dbfs_mount,
    .umount = dbfs_umount,
    .statfs = dbfs_statfs,

    .open = dbfs_open,
    .readlink = dbfs_readlink,
    .link = dbfs_link,
    .unlink = dbfs_unlink,
    .rmdir = dbfs_rmdir,
    .rename = dbfs_rename,
    .symlink = dbfs_symlink,
    .mknod = dbfs_mknod,
    .mkdir = dbfs_mkdir,

    .close = dbfs_close,
    .stat = dbfs_stat,
    .fstat = dbfs_fstat,
    .setattr = dbfs_setattr,
    .fsetattr = dbfs_fsetattr,
    .utime = dbfs_utime,
    .futime = dbfs_futime,
    .getpath = dbfs_getpath,
    .flock = dbfs_flock,
    .getxattr = dbfs_getxattr,
    .setxattr = dbfs_setxattr,
    .group = dbfs_group,
};

static const struct fd_ops dbfs_fdops = {
    .read = dbfs_read,
    .write = dbfs_write,
    .pread = dbfs_pread,
    .pwrite = dbfs_pwrite,
    .lseek = dbfs_lseek,
    .readdir = dbfs_readdir,
    .telldir = dbfs_telldir,
    .seekdir = dbfs_seekdir,
    .mmap = dbfs_mmap,
    .poll = dbfs_poll,
    .ioctl_size = dbfs_ioctl_size,
    .ioctl = dbfs_ioctl,
    .fsync = dbfs_fsync,
};

// ==== For the host ====

void dbfs_sync(struct mount *mount) {
    struct dbfs *fs = of(mount);
    enter(fs);
    for (int i = 0; i < NODE_BUCKETS; i++) {
        for (struct node *node = fs->nodes[i]; node != NULL; node = node->next) {
            lock(&node->lock);
            write_back(fs, node);
            unlock(&node->lock);
        }
    }
    // Gives some of the room of what was removed back.
    if (!fs->in_memory)
        sqlite3_exec(fs->db, "pragma incremental_vacuum(256)", NULL, NULL, NULL);
    leave(fs);
}

int dbfs_put(struct mount *mount, const char *path, const void *data, size_t size, unsigned mode) {
    int err = 0;
    is_host = true;
    if (data == NULL) {
        err = remove_name(mount, path, false);
        if (err == _EISDIR)
            err = remove_name(mount, path, true);
    } else {
        char folder[MAX_PATH];
        for (const char *p = strchr(path + 1, '/'); p != NULL && err == 0; p = strchr(p + 1, '/')) {
            snprintf(folder, sizeof(folder), "%.*s", (int) (p - path), path);
            err = dbfs_mkdir(mount, folder, 0755);
            if (err == _EEXIST)
                err = 0;
        }
        // Another one is put in its place at once: whoever has the old one open reads that to its end.
        if (err == 0) {
            snprintf(folder, sizeof(folder), "%.*s.new", (int) (strrchr(path, '/') + 1 - path), path);
            remove_name(mount, folder, false);
            err = add(mount, folder, S_IFREG | (mode & 07777), 0, data, size);
            if (err == 0)
                err = dbfs_rename(mount, folder, path);
        }
    }
    is_host = false;
    return err;
}

int dbfs_list(const char *store, bool (*each)(void *context, const char *path, uint32_t mode, uint32_t rdev), void *context) {
    sqlite3 *db = NULL;
    int err = open_db(store, &db, false);
    if (err < 0)
        return err;
    sqlite3_stmt *files = NULL, *above = NULL;
    if (sqlite3_prepare_v2(db, "select n.parent, n.name, f.mode, f.rdev from names n join nodes f on f.ino = n.ino where f.mode & 61440 <> 16384", -1, &files, NULL) != SQLITE_OK ||
            sqlite3_prepare_v2(db, "select parent, name from names where ino = ?", -1, &above, NULL) != SQLITE_OK)
        err = _EIO;
    while (err == 0 && sqlite3_step(files) == SQLITE_ROW) {
        char path[MAX_PATH], *p = path + sizeof(path) - 1;
        *p = '\0';
        int64_t parent = sqlite3_column_int64(files, 0);
        const void *name = sqlite3_column_blob(files, 1);
        int length = sqlite3_column_bytes(files, 1);
        bool known = true;
        for (int depth = 0; known && depth < 256; depth++) {
            if (p - path < length + 2) {
                known = false;
                break;
            }
            p -= length;
            memcpy(p, name, (size_t) length);
            *--p = '/';
            if (parent == ROOT_INO)
                break;
            sqlite3_reset(above);
            sqlite3_bind_int64(above, 1, parent);
            if (sqlite3_step(above) != SQLITE_ROW) {
                known = false;
                break;
            }
            parent = sqlite3_column_int64(above, 0);
            name = sqlite3_column_blob(above, 1);
            length = sqlite3_column_bytes(above, 1);
        }
        if (known && !each(context, p, (uint32_t) sqlite3_column_int64(files, 2), (uint32_t) sqlite3_column_int64(files, 3)))
            break;
    }
    sqlite3_finalize(files);
    sqlite3_finalize(above);
    sqlite3_close(db);
    return err;
}
