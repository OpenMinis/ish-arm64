#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "fs/androidfs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/real.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

// A document as it was seen last. It stays while it is in the tree, while something
// is open on it, and while there is one below it.
struct document {
    unsigned refs;
    struct document *folder;    // where it is, or was; NULL for the root
    bool gone;                  // not in the tree any more
    struct list inside, others; // of a folder; in its folder
    struct document *same;      // in the hash table
    char *name;
    char *id;                   // NULL: it has another by now, which its folder's listing tells
    bool is_folder, writable;
    int64_t size, mtime;
    uint64_t inode;
    uint64_t seen;              // ms: when it was so; 0: ask
    uint64_t listed;            // ms: when all that is inside was listed; 0: what is known is wrong
    unsigned changes;           // of the guest's own, inside
    bool mark;
    struct list writers;        // descriptors that write to it: they know its size
};

struct android_fs {
    lock_t changing;            // one makes, renames or removes at a time; taken first
    lock_t lock;                // of all that is remembered; not held while the host is asked
    lock_t appending;           // one writes to the end of a file at a time
    const struct androidfs_host *calls;
    void *host;
    struct document *root;
    struct document **names;    // by folder and name
    size_t buckets, count;
    uint64_t last_inode;
    dev_t_ dev;
    uint64_t cache;             // ms
    uid_t_ uid, gid;
    mode_t_ fmask, dmask;
    bool quiet;
};

static struct android_fs *android_fs(struct mount *mount) {
    return mount->data;
}

static uint64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000 + now.tv_nsec / 1000000 + 1;
}

// ==== What is remembered. All with the lock. ====

static size_t bucket(struct android_fs *fs, struct document *folder, const char *name) {
    uint64_t hash = (uintptr_t) folder * 0x9e3779b97f4a7c15ull;
    for (; *name != '\0'; name++)
        hash = (hash ^ (unsigned char) *name) * 0x100000001b3ull;
    return (hash ^ hash >> 32) & (fs->buckets - 1);
}

static struct document *find(struct android_fs *fs, struct document *folder, const char *name) {
    struct document *document = fs->names[bucket(fs, folder, name)];
    while (document != NULL && (document->folder != folder || strcmp(document->name, name) != 0))
        document = document->same;
    return document;
}

static struct document *retain(struct document *document) {
    document->refs++;
    return document;
}
static void release(struct document *document) {
    while (document != NULL && --document->refs == 0) {
        struct document *folder = document->folder;
        free(document->name);
        free(document->id);
        free(document);
        document = folder;
    }
}

static void unlink_name(struct android_fs *fs, struct document *document) {
    struct document **at = &fs->names[bucket(fs, document->folder, document->name)];
    while (*at != document)
        at = &(*at)->same;
    *at = document->same;
    fs->count--;
    list_remove(&document->others);
}
static void link_name(struct android_fs *fs, struct document *document) {
    struct document **at = &fs->names[bucket(fs, document->folder, document->name)];
    document->same = *at;
    *at = document;
    fs->count++;
    list_add_tail(&document->folder->inside, &document->others);
}

// Out of the tree, with all that is in it.
static void forget(struct android_fs *fs, struct document *document) {
    while (!list_empty(&document->inside))
        forget(fs, list_first_entry(&document->inside, struct document, others));
    unlink_name(fs, document);
    document->gone = true;
    release(document);
}

static void grow(struct android_fs *fs) {
    size_t old = fs->buckets;
    struct document **names = fs->count >= old ? calloc(old * 2, sizeof(*names)) : NULL;
    if (names == NULL)
        return;
    struct document **before = fs->names;
    fs->names = names;
    fs->buckets = old * 2;
    for (size_t i = 0; i < old; i++) {
        for (struct document *document = before[i], *next; document != NULL; document = next) {
            next = document->same;
            size_t to = bucket(fs, document->folder, document->name);
            document->same = names[to];
            names[to] = document;
        }
    }
    free(before);
}

static struct document *new_document(struct android_fs *fs, struct document *folder, const char *name, const char *id) {
    struct document *document = calloc(1, sizeof(*document));
    if (document == NULL)
        return NULL;
    document->refs = 1;
    document->name = strdup(name);
    document->id = strdup(id);
    if (document->name == NULL || document->id == NULL) {
        release(document);
        return NULL;
    }
    document->inode = ++fs->last_inode;
    list_init(&document->inside);
    list_init(&document->writers);
    if (folder != NULL) {
        document->folder = retain(folder);
        grow(fs);
        link_name(fs, document);
    }
    return document;
}

static void learn(struct document *document, const struct androidfs_entry *entry) {
    document->is_folder = entry->folder;
    document->writable = entry->writable;
    document->size = entry->size;
    document->mtime = entry->mtime;
    document->seen = now_ms();
}

// The ids of all below it have changed with it, or may have.
static void unknown_ids(struct document *folder) {
    struct document *document;
    list_for_each_entry(&folder->inside, document, others) {
        free(document->id);
        document->id = NULL;
        unknown_ids(document);
    }
    folder->listed = 0;
}

// ==== Asking ====

struct answer {
    struct copy { char *id, *name; bool folder, writable; int64_t size, mtime; } *entries;
    size_t count, room;
    bool failed;
    sigset_t signals;
};

static void answer_add(void *arg, const struct androidfs_entry *entry) {
    struct answer *answer = arg;
    if (answer->count == answer->room) {
        size_t room = answer->room * 2 + 8;
        struct copy *more = realloc(answer->entries, room * sizeof(*more));
        if (more == NULL) {
            answer->failed = true;
            return;
        }
        answer->entries = more;
        answer->room = room;
    }
    struct copy *copy = &answer->entries[answer->count];
    *copy = (struct copy) {strdup(entry->id), strdup(entry->name), entry->folder, entry->writable, entry->size, entry->mtime};
    if (copy->id == NULL || copy->name == NULL) {
        free(copy->id);
        free(copy->name);
        answer->failed = true;
        return;
    }
    answer->count++;
}
static struct androidfs_entry answer_at(struct answer *answer, size_t i) {
    struct copy *copy = &answer->entries[i];
    return (struct androidfs_entry) {copy->id, copy->name, copy->folder, copy->writable, copy->size, copy->mtime};
}
static void answer_free(struct answer *answer) {
    for (size_t i = 0; i < answer->count; i++) {
        free(answer->entries[i].id);
        free(answer->entries[i].name);
    }
    free(answer->entries);
}

// The signal that gets a thread out of a system call of the host's is not for the
// program behind the host's functions.
static void begin(struct android_fs *fs, struct answer *answer) {
    sigset_t usr1;
    sigemptyset(&usr1);
#ifdef SIGUSR1
    sigaddset(&usr1, SIGUSR1);
#endif
    unlock(&fs->lock);
    pthread_sigmask(SIG_BLOCK, &usr1, &answer->signals);
}
static int end(struct android_fs *fs, struct answer *answer, int err, bool one) {
    pthread_sigmask(SIG_SETMASK, &answer->signals, NULL);
    lock(&fs->lock);
    if (err >= 0 && answer->failed)
        err = _ENOMEM;
    if (err >= 0 && one && answer->count != 1)
        err = _EIO;
    return err;
}

// Names that cannot be in a path are none, nor is there a second one of the same.
static bool good_name(const char *name) {
    size_t len = strlen(name);
    return len != 0 && len <= MAX_NAME && strchr(name, '/') == NULL && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

static int know_id(struct android_fs *fs, const char *tree, struct document *document);

// Lists a folder. The caller has a reference.
static int list_folder(struct android_fs *fs, const char *tree, struct document *folder) {
    int err = know_id(fs, tree, folder);
    if (err < 0)
        return err;
    char *id = strdup(folder->id);
    if (id == NULL)
        return _ENOMEM;
    const unsigned changes = folder->changes;
    const uint64_t began = now_ms();
    struct answer answer = {0};
    begin(fs, &answer);
    err = fs->calls->list(fs->host, tree, id, answer_add, &answer);
    err = end(fs, &answer, err, false);
    // It may have been renamed meanwhile, with all that is in it.
    bool same = folder->id != NULL && strcmp(folder->id, id) == 0;
    free(id);
    if (err == 0 && !same)
        err = folder->gone ? _ENOENT : 0;
    if (err < 0 || !same) {
        answer_free(&answer);
        return err;
    }
    struct document *document, *tmp;
    list_for_each_entry(&folder->inside, document, others)
        document->mark = false;
    for (size_t i = 0; i < answer.count; i++) {
        struct androidfs_entry entry = answer_at(&answer, i);
        if (!good_name(entry.name))
            continue;
        document = find(fs, folder, entry.name);
        if (document != NULL && document->mark)
            continue;
        if (document != NULL && (document->is_folder != entry.folder || (document->id != NULL && strcmp(document->id, entry.id) != 0))) {
            forget(fs, document);       // another one of that name
            document = NULL;
        }
        if (document == NULL)
            document = new_document(fs, folder, entry.name, entry.id);
        else if (document->id == NULL)
            document->id = strdup(entry.id);
        if (document == NULL || document->id == NULL) {
            err = _ENOMEM;
            break;
        }
        learn(document, &entry);
        document->mark = true;
    }
    answer_free(&answer);
    // What the guest itself did meanwhile is not in there.
    if (err == 0 && folder->changes == changes) {
        list_for_each_entry_safe(&folder->inside, document, tmp, others)
            if (!document->mark)
                forget(fs, document);
        folder->listed = began;
    } else {
        folder->listed = 0;
    }
    return err;
}

static int know_id(struct android_fs *fs, const char *tree, struct document *document) {
    if (document->gone)
        return _ENOENT;
    if (document->id != NULL)
        return 0;
    struct document *folder = retain(document->folder);
    int err = list_folder(fs, tree, folder);
    release(folder);
    return err < 0 ? err : document->gone || document->id == NULL ? _ENOENT : 0;
}

static bool is_old(struct android_fs *fs, uint64_t when) {
    return when == 0 || now_ms() - when >= fs->cache;     // (0: always)
}

// What it says of a document now, if that is not known well enough.
static int look_again(struct android_fs *fs, const char *tree, struct document *document) {
    if (!is_old(fs, document->seen) || document->folder == NULL)
        return 0;
    int err = know_id(fs, tree, document);
    if (err < 0 || !is_old(fs, document->seen))
        return err;
    char *id = strdup(document->id);
    if (id == NULL)
        return _ENOMEM;
    struct answer answer = {0};
    begin(fs, &answer);
    err = fs->calls->stat(fs->host, tree, id, answer_add, &answer);
    err = end(fs, &answer, err, true);
    free(id);
    if (err == 0) {
        struct androidfs_entry entry = answer_at(&answer, 0);
        if (entry.folder != document->is_folder || strcmp(entry.name, document->name) != 0)
            err = _ENOENT;      // it is another one, or somewhere else
        else
            learn(document, &entry);
    }
    answer_free(&answer);
    if (err == _ENOENT && document->folder != NULL)
        document->folder->listed = 0;
    return err;
}

// The host does not know it by what is remembered here: a folder above it may have
// been renamed.
static void old_above(struct document *document) {
    for (document = document->folder; document != NULL; document = document->folder)
        document->listed = 0;
}

// A path in the mount, retained. `full`: its size and time are wanted, too.
static struct document *look_up(struct mount *mount, const char *path, bool full) {
    struct android_fs *fs = android_fs(mount);
    // Once more if something was not where it was remembered.
    for (int again = 0; ; again++) {
        struct document *at = retain(fs->root);
        const char *rest = path;
        char name[MAX_NAME + 1];
        int err = 0;
        bool host_said = false;
        while (err == 0 && path_next_component(&rest, name, &err)) {
            if (!at->is_folder) {
                err = _ENOTDIR;
                break;
            }
            struct document *next = find(fs, at, name);
            if (at->listed == 0 || (next == NULL && is_old(fs, at->listed))) {
                err = list_folder(fs, mount->source, at);
                host_said = err == _ENOENT;
                next = err == 0 ? find(fs, at, name) : NULL;
            }
            if (err == 0 && next == NULL)
                err = _ENOENT;
            if (err < 0)
                break;
            retain(next);
            release(at);
            at = next;
        }
        if (err == 0 && full) {
            err = look_again(fs, mount->source, at);
            host_said = err == _ENOENT;
        }
        if (err == 0)
            return at;
        bool try_again = host_said && again == 0 && at != fs->root;
        if (try_again)
            old_above(at);
        release(at);
        if (!try_again)
            return ERR_PTR(err);
    }
}

// The folder a path is in, retained, and its last name.
static struct document *folder_of(struct mount *mount, const char *path, const char **name) {
    const char *slash = strrchr(path, '/');
    if (slash == NULL)
        return ERR_PTR(_EBUSY);     // the root
    char folder[MAX_PATH];
    memcpy(folder, path, slash - path);
    folder[slash - path] = '\0';
    *name = slash + 1;
    struct document *document = look_up(mount, folder, false);
    if (!IS_ERR(document) && !document->is_folder) {
        release(document);
        return ERR_PTR(_ENOTDIR);
    }
    return document;
}

// ==== Changing ====

static int ask_remove(struct android_fs *fs, const char *tree, const char *id) {
    struct answer answer = {0};
    begin(fs, &answer);
    int err = fs->calls->remove(fs->host, tree, id);
    return end(fs, &answer, err, false);
}

static struct fd *androidfs_open(struct mount *mount, const char *path, int flags, int mode);
static int androidfs_close(struct fd *fd);
static struct document *make(struct mount *mount, const char *path, bool is_folder) {
    struct android_fs *fs = android_fs(mount);
    const char *name;
    struct document *folder = folder_of(mount, path, &name), *made = NULL;
    if (IS_ERR(folder))
        return folder;
    char *id = NULL;
    int err = know_id(fs, mount->source, folder);
    if (err == 0 && (id = strdup(folder->id)) == NULL)
        err = _ENOMEM;
    struct answer answer = {0};
    if (err == 0) {
        folder->changes++;
        begin(fs, &answer);
        err = fs->calls->create(fs->host, mount->source, id, name, is_folder, answer_add, &answer);
        err = end(fs, &answer, err, true);
    }
    if (err == 0) {
        struct androidfs_entry entry = answer_at(&answer, 0);
        if (strcmp(entry.name, name) != 0) {
            // The name was taken: by one that is not known here, or that differs
            // only in capitals.
            ask_remove(fs, mount->source, entry.id);
            folder->listed = 0;
            err = _EEXIST;
        } else if (folder->gone) {
            err = _ENOENT;
        } else {
            struct document *old = find(fs, folder, name);
            if (old != NULL)
                forget(fs, old);
            made = new_document(fs, folder, name, entry.id);
            if (made != NULL) {
                learn(retain(made), &entry);
                if (is_folder)
                    made->listed = now_ms();
            } else {
                err = _ENOMEM;
            }
        }
        folder->changes++;
    }
    answer_free(&answer);
    free(id);
    release(folder);
    return err < 0 ? ERR_PTR(err) : made;
}

static int androidfs_mkdir(struct mount *mount, const char *path, mode_t_ UNUSED(mode)) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->changing);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, true);
    int err = IS_ERR(document) ? PTR_ERR(document) : _EEXIST;
    if (!IS_ERR(document))
        release(document);
    if (err == _ENOENT) {
        document = make(mount, path, true);
        err = IS_ERR(document) ? PTR_ERR(document) : 0;
        if (err == 0)
            release(document);
    }
    unlock(&fs->lock);
    unlock(&fs->changing);
    return err;
}

static int androidfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ UNUSED(dev)) {
    if (!S_ISREG(mode))
        return _EPERM;
    struct fd *fd = androidfs_open(mount, path, O_CREAT_ | O_EXCL_ | O_WRONLY_, mode);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    // (it is in no mount yet: fd_close() would not find this one's close)
    fd->mount = mount;
    androidfs_close(fd);
    fd->mount = NULL;
    return fd_close(fd);
}

// Whether there is nothing in it, by now.
static int must_be_empty(struct android_fs *fs, const char *tree, struct document *folder) {
    int err = list_folder(fs, tree, folder);
    return err < 0 ? err : list_empty(&folder->inside) ? 0 : _ENOTEMPTY;
}

static int remove_document(struct mount *mount, const char *path, bool is_folder) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->changing);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, false);
    if (IS_ERR(document)) {
        unlock(&fs->lock);
        unlock(&fs->changing);
        return PTR_ERR(document);
    }
    int err = document == fs->root ? _EBUSY : document->is_folder != is_folder ? (is_folder ? _ENOTDIR : _EISDIR) : 0;
    if (err == 0)
        err = know_id(fs, mount->source, document);
    if (err == 0 && is_folder)
        err = must_be_empty(fs, mount->source, document);
    char *id = err == 0 ? strdup(document->id) : NULL;
    if (err == 0 && id == NULL)
        err = _ENOMEM;
    if (err == 0) {
        document->folder->changes++;
        err = ask_remove(fs, mount->source, id);
        document->folder->changes++;
        if (err == _ENOENT)
            document->folder->listed = 0;
        if ((err == 0 || err == _ENOENT) && !document->gone)
            forget(fs, document);
    }
    free(id);
    release(document);
    unlock(&fs->lock);
    unlock(&fs->changing);
    return err;
}
static int androidfs_unlink(struct mount *mount, const char *path) {
    return remove_document(mount, path, false);
}
static int androidfs_rmdir(struct mount *mount, const char *path) {
    return remove_document(mount, path, true);
}

// The same document in this folder with this name, which nobody has there.
static int become(struct android_fs *fs, struct document *document, struct document *folder, const struct androidfs_entry *entry) {
    char *name = strdup(entry->name), *id = strdup(entry->id);
    if (name == NULL || id == NULL) {
        free(name);
        free(id);
        return _ENOMEM;
    }
    struct document *old = find(fs, folder, name);
    if (old != NULL && old != document)
        forget(fs, old);
    if (!document->gone)
        unlink_name(fs, document);
    bool other_id = document->id == NULL || strcmp(document->id, id) != 0;
    struct document *before = document->folder;
    document->folder = retain(folder);
    release(before);
    free(document->name);
    free(document->id);
    document->name = name;
    document->id = id;
    if (!document->gone)
        link_name(fs, document);
    document->seen = 0;
    if (other_id && document->is_folder)
        unknown_ids(document);
    folder->changes++;
    return 0;
}

// Gives it another name in its folder. EEXIST: the system made another one of it, and
// has undone that.
static int ask_rename(struct android_fs *fs, const char *tree, struct document *document, const char *name) {
    int err = know_id(fs, tree, document);
    char *id = err == 0 ? strdup(document->id) : NULL, *old_name = strdup(document->name);
    if (err == 0 && (id == NULL || old_name == NULL))
        err = _ENOMEM;
    struct answer answer = {0};
    if (err == 0) {
        document->folder->changes++;
        begin(fs, &answer);
        err = fs->calls->rename(fs->host, tree, id, name, answer_add, &answer);
        if (err == 0 && answer.count == 1 && strcmp(answer.entries[0].name, name) != 0) {
            struct answer back = {0};
            fs->calls->rename(fs->host, tree, answer.entries[0].id, old_name, answer_add, &back);
            answer_free(&answer);
            back.signals = answer.signals;
            answer = back;
            err = _EEXIST;
        }
        int res = end(fs, &answer, err, err == 0);
        // (after EEXIST it may have another id than before)
        if ((res == 0 || err == _EEXIST) && answer.count == 1) {
            struct androidfs_entry entry = answer_at(&answer, 0);
            int kept = become(fs, document, document->folder, &entry);
            if (res == 0)
                res = kept;
        }
        err = res;
    }
    answer_free(&answer);
    free(id);
    free(old_name);
    return err;
}

static int ask_move(struct android_fs *fs, const char *tree, struct document *document, struct document *to) {
    int err = know_id(fs, tree, document);
    if (err == 0)
        err = know_id(fs, tree, document->folder);
    if (err == 0)
        err = know_id(fs, tree, to);
    char *id = err == 0 ? strdup(document->id) : NULL, *from = err == 0 ? strdup(document->folder->id) : NULL, *into = err == 0 ? strdup(to->id) : NULL;
    if (err == 0 && (id == NULL || from == NULL || into == NULL))
        err = _ENOMEM;
    struct answer answer = {0};
    if (err == 0) {
        document->folder->changes++;
        to->changes++;
        begin(fs, &answer);
        err = fs->calls->move(fs->host, tree, id, from, into, answer_add, &answer);
        err = end(fs, &answer, err, true);
        if (err == 0) {
            struct androidfs_entry entry = answer_at(&answer, 0);
            err = become(fs, document, to, &entry);
        }
    }
    answer_free(&answer);
    free(id);
    free(from);
    free(into);
    return err;
}

// A name that nobody has, for a moment.
static void spare_name(struct android_fs *fs, char *buf, size_t size, const char *name) {
    // (cut where a character ends)
    int len = 200;
    if ((int) strlen(name) <= len)
        len = strlen(name);
    else
        while (len > 0 && (name[len] & 0xc0) == 0x80)
            len--;
    snprintf(buf, size, ".%.*s.%x.%llx~", len, name, (unsigned) getpid(), (unsigned long long) ++fs->last_inode);
}

static int do_rename(struct android_fs *fs, struct mount *mount, struct document *document, struct document *folder, const char *name, struct document *over) {
    const char *tree = mount->source;
    char spare[MAX_NAME + 1], old_name[MAX_NAME + 1];
    int err;
    strcpy(old_name, document->name);
    // What is there now steps aside, and only goes once the other one is there.
    if (over != NULL) {
        spare_name(fs, spare, sizeof(spare), name);
        if ((err = ask_rename(fs, tree, over, spare)) < 0)
            return err;
    }
    struct document *from = retain(document->folder);
    if (from == folder) {
        err = ask_rename(fs, tree, document, name);
    } else {
        // A name that is good in both places, for the way.
        char way[MAX_NAME + 1];
        if (strcmp(old_name, name) == 0) {
            err = 0;
        } else {
            spare_name(fs, way, sizeof(way), name);
            err = ask_rename(fs, tree, document, way);
        }
        if (err == 0 && (err = ask_move(fs, tree, document, folder)) < 0 && strcmp(old_name, name) != 0)
            ask_rename(fs, tree, document, old_name);
        else if (err == 0 && strcmp(old_name, name) != 0 && (err = ask_rename(fs, tree, document, name)) < 0 && ask_move(fs, tree, document, from) == 0)
            ask_rename(fs, tree, document, old_name);
    }
    release(from);
    if (over != NULL) {
        if (err < 0) {
            ask_rename(fs, tree, over, name);
        } else if (know_id(fs, tree, over) == 0) {
            char *id = strdup(over->id);
            int gone = id != NULL ? ask_remove(fs, tree, id) : _ENOMEM;
            free(id);
            if (gone == 0 && !over->gone)
                forget(fs, over);
            folder->changes++;
        }
    }
    return err;
}

static int androidfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct android_fs *fs = android_fs(mount);
    const char *name = NULL;
    lock(&fs->changing);
    lock(&fs->lock);
    struct document *document = look_up(mount, src, false), *folder = NULL, *over = NULL;
    int err = IS_ERR(document) ? PTR_ERR(document) : document == fs->root ? _EBUSY : 0;
    if (err == 0) {
        folder = folder_of(mount, dst, &name);
        err = IS_ERR(folder) ? PTR_ERR(folder) : 0;
    }
    if (err == 0)
        for (struct document *up = folder; up != NULL; up = up->folder)
            if (up == document)
                err = _EINVAL;      // into itself
    if (err == 0) {
        over = look_up(mount, dst, false);
        if (IS_ERR(over)) {
            err = PTR_ERR(over) == _ENOENT ? 0 : PTR_ERR(over);
            over = NULL;
        }
    }
    if (err == 0 && over != document) {
        if (over != NULL && over->is_folder != document->is_folder)
            err = over->is_folder ? _EISDIR : _ENOTDIR;
        else if (over != NULL && over->is_folder)
            err = must_be_empty(fs, mount->source, over);
        if (err == 0)
            err = do_rename(fs, mount, document, folder, name, over);
    }
    if (over != NULL)
        release(over);
    if (folder != NULL && !IS_ERR(folder))
        release(folder);
    if (!IS_ERR(document))
        release(document);
    unlock(&fs->lock);
    unlock(&fs->changing);
    return err;
}

// ==== Open files ====

// What was in a folder when it was opened, or read again from the beginning.
struct androidfs_listing {
    size_t count;
    struct { char *name; uint64_t inode; } entries[];
};
static void listing_free(struct androidfs_listing *listing) {
    for (size_t i = 0; listing != NULL && i < listing->count; i++)
        free(listing->entries[i].name);
    free(listing);
}

static const struct fd_ops androidfs_fdops;
static struct fd_ops file_fdops, write_only_fdops;

static int host_open(struct android_fs *fs, const char *tree, struct document *document, const char *mode) {
    int err = know_id(fs, tree, document);
    char *id = err == 0 ? strdup(document->id) : NULL;
    if (err == 0 && id == NULL)
        err = _ENOMEM;
    if (err < 0)
        return err;
    struct answer answer = {0};
    begin(fs, &answer);
    int fd = fs->calls->open(fs->host, tree, id, mode);
    if (fd >= 0)
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    fd = end(fs, &answer, fd, false);
    free(id);
    return fd;
}

static struct fd *androidfs_open(struct mount *mount, const char *path, int flags, int UNUSED(mode)) {
    struct android_fs *fs = android_fs(mount);
    const bool writes = flags & (O_WRONLY_ | O_RDWR_) || flags & O_TRUNC_, makes = flags & O_CREAT_ && !(flags & O_PATH_);
    int host = -1, err = 0;
    bool made = false;
    struct document *document;
    if (makes)
        lock(&fs->changing);
    lock(&fs->lock);
    for (int again = 0; ; again++) {
        document = look_up(mount, path, makes && !made);
        if (makes && !made && IS_ERR(document) && PTR_ERR(document) == _ENOENT) {
            document = make(mount, path, false);
            made = true;
        } else if (makes && !made && !IS_ERR(document) && flags & O_EXCL_) {
            err = _EEXIST;
        }
        if (makes && again == 0) {
            unlock(&fs->lock);
            unlock(&fs->changing);
            lock(&fs->lock);
        }
        if (IS_ERR(document)) {
            unlock(&fs->lock);
            return ERR_PTR(PTR_ERR(document));
        }
        if (err < 0)
            break;
        if (document->is_folder) {
            err = writes ? _EISDIR : 0;
            break;
        }
        if (flags & O_PATH_)
            break;
        host = -1;
        if (writes && !document->writable)
            err = look_again(fs, mount->source, document);
        if (err == 0 && writes && !document->writable)
            err = _EACCES;
        else if (err == 0 && (host = host_open(fs, mount->source, document, writes ? "rw" : "r")) < 0)
            err = host;
        if (err != _ENOENT || again == 2)
            break;
        old_above(document);
        release(document);
        err = 0;
    }
    if (err == 0 && host >= 0 && flags & O_TRUNC_ && !made && ftruncate(host, 0) < 0)
        err = errno_map();
    struct fd *fd = NULL;
    if (err == 0) {
        fd = fd_create(host < 0 ? &androidfs_fdops : flags & O_WRONLY_ ? &write_only_fdops : &file_fdops);
        if (fd == NULL)
            err = _ENOMEM;
    }
    if (err < 0) {
        if (host >= 0)
            close(host);
        release(document);
        unlock(&fs->lock);
        return ERR_PTR(err);
    }
    fd->real_fd = host;
    fd->androidfs.document = document;
    fd->androidfs.listing = NULL;
    fd->androidfs.writes = host >= 0 && writes;
    fd->androidfs.appends = flags & O_APPEND_;
    if (fd->androidfs.writes)
        list_add(&document->writers, &fd->androidfs.writers);
    unlock(&fs->lock);
    return fd;
}

static int androidfs_close(struct fd *fd) {
    struct android_fs *fs = android_fs(fd->mount);
    struct document *document = fd->androidfs.document;
    lock(&fs->lock);
    if (fd->androidfs.writes) {
        list_remove(&fd->androidfs.writers);
        document->seen = 0;
    }
    listing_free(fd->androidfs.listing);
    release(document);
    unlock(&fs->lock);
    return 0;
}

static int androidfs_getpath(struct fd *fd, char *buf) {
    struct android_fs *fs = android_fs(fd->mount);
    char path[MAX_PATH];
    size_t at = sizeof(path) - 1;
    path[at] = '\0';
    int err = 0;
    lock(&fs->lock);
    bool gone = false;
    for (struct document *document = fd->androidfs.document; document->folder != NULL; document = document->folder) {
        size_t len = strlen(document->name);
        gone = gone || document->gone;
        if (len + 1 > at) {
            err = _ENAMETOOLONG;
            break;
        }
        at -= len;
        memcpy(path + at, document->name, len);
        path[--at] = '/';
    }
    unlock(&fs->lock);
    if (err == 0 && gone && sizeof(path) - at + strlen(" (deleted)") > MAX_PATH)
        gone = false;
    if (err == 0)
        sprintf(buf, "%s%s", path + at, gone ? " (deleted)" : "");
    return err;
}

static int read_listing(struct fd *fd) {
    struct android_fs *fs = android_fs(fd->mount);
    struct document *folder = fd->androidfs.document, *document;
    listing_free(fd->androidfs.listing);
    fd->androidfs.listing = NULL;
    int err = is_old(fs, folder->listed) ? list_folder(fs, fd->mount->source, folder) : 0;
    if (err == _ENOENT)
        err = 0;        // a folder that is gone is empty
    if (err < 0)
        return err;
    size_t count = 2;
    list_for_each_entry(&folder->inside, document, others)
        count++;
    struct androidfs_listing *listing = calloc(1, sizeof(*listing) + count * sizeof(listing->entries[0]));
    if (listing == NULL)
        return _ENOMEM;
    listing->entries[0].name = strdup(".");
    listing->entries[0].inode = folder->inode;
    listing->entries[1].name = strdup("..");
    listing->entries[1].inode = folder->folder != NULL ? folder->folder->inode : folder->inode;
    listing->count = 2;
    list_for_each_entry(&folder->inside, document, others) {
        listing->entries[listing->count].name = strdup(document->name);
        listing->entries[listing->count++].inode = document->inode;
    }
    fd->androidfs.listing = listing;
    for (size_t i = 0; i < listing->count; i++)
        if (listing->entries[i].name == NULL)
            return _ENOMEM;
    return 0;
}

static int androidfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct android_fs *fs = android_fs(fd->mount);
    if (!fd->androidfs.document->is_folder)
        return _ENOTDIR;
    lock(&fs->lock);
    int res = fd->offset == 0 || fd->androidfs.listing == NULL ? read_listing(fd) : 0;
    struct androidfs_listing *listing = fd->androidfs.listing;
    if (res == 0 && (size_t) fd->offset < listing->count) {
        entry->inode = listing->entries[fd->offset].inode;
        strcpy(entry->name, listing->entries[fd->offset++].name);
        res = 1;
    }
    unlock(&fs->lock);
    return res;
}
static unsigned long androidfs_telldir(struct fd *fd) {
    return fd->offset;
}
static void androidfs_seekdir(struct fd *fd, unsigned long ptr) {
    free(fd->dir_pending);
    fd->dir_pending = NULL;
    fd->offset = ptr;
}
static off_t_ androidfs_lseek(struct fd *fd, off_t_ off, int whence) {
    if (whence == LSEEK_CUR)
        off += fd->offset;
    if (whence == LSEEK_END || off < 0)
        return _EINVAL;
    androidfs_seekdir(fd, off);
    return off;
}
static ssize_t no_reading(struct fd *fd, void *UNUSED(buf), size_t UNUSED(size)) {
    return fd->real_fd >= 0 ? _EBADF : _EISDIR;
}
static ssize_t no_pread(struct fd *fd, void *buf, size_t size, off_t UNUSED(off)) {
    return no_reading(fd, buf, size);
}
static int no_mmap(struct fd *UNUSED(fd), struct mem *UNUSED(mem), page_t UNUSED(start), pages_t UNUSED(pages), off_t UNUSED(offset), int UNUSED(prot), int UNUSED(flags)) {
    return _EACCES;
}
static int file_getflags(struct fd *fd) {
    int flags = realfs_getflags(fd);
    return flags < 0 ? flags : flags | (fd->androidfs.appends ? O_APPEND_ : 0);
}
static int write_only_getflags(struct fd *fd) {
    int flags = file_getflags(fd);
    return flags < 0 ? flags : (flags & ~O_ACCMODE_) | O_WRONLY_;
}
static int file_setflags(struct fd *fd, dword_t flags) {
    fd->androidfs.appends = flags & O_APPEND_;
    return realfs_setflags(fd, flags & ~O_APPEND_);
}
// To the end of the file with each write: the host is opened with "r" or "rw" only, and
// Android 10 forgets O_APPEND if it is set afterwards.
static ssize_t file_write(struct fd *fd, const void *buf, size_t size) {
    if (!fd->androidfs.appends)
        return realfs_write(fd, buf, size);
    struct android_fs *fs = android_fs(fd->mount);
    lock(&fs->appending);
    off_t end = lseek(fd->real_fd, 0, SEEK_END);
    ssize_t res = end < 0 ? errno_map() : realfs_write(fd, buf, size);
    unlock(&fs->appending);
    return res;
}

static const struct fd_ops androidfs_fdops = {
    .read = no_reading,
    .lseek = androidfs_lseek,
    .readdir = androidfs_readdir,
    .telldir = androidfs_telldir,
    .seekdir = androidfs_seekdir,
};

// ==== Attributes ====

static mode_t_ shown_mode(struct android_fs *fs, struct document *document) {
    if (document->is_folder)
        return S_IFDIR | (0777 & ~fs->dmask);
    return S_IFREG | (0777 & ~fs->fmask & (document->writable ? 0777 : 0555));
}

static void fill(struct android_fs *fs, struct document *document, int host, struct statbuf *stat) {
    *stat = (struct statbuf) {
        .dev = fs->dev, .inode = document->inode, .nlink = document->is_folder ? 2 : 1,
        .mode = shown_mode(fs, document), .uid = fs->uid, .gid = fs->gid, .blksize = 4096,
        .size = document->is_folder ? 4096 : document->size > 0 ? document->size : 0,
    };
    int64_t mtime = document->mtime > 0 ? document->mtime : 0;
    stat->mtime = stat->ctime = stat->atime = mtime / 1000;
    stat->mtime_nsec = stat->ctime_nsec = stat->atime_nsec = mtime % 1000 * 1000000;
    struct stat now;
    if (host < 0 && !list_empty(&document->writers))
        host = list_first_entry(&document->writers, struct fd, androidfs.writers)->real_fd;
    if (host >= 0 && fstat(host, &now) == 0 && S_ISREG(now.st_mode)) {
        stat->size = now.st_size;
#if __APPLE__
        stat->mtime = now.st_mtimespec.tv_sec, stat->mtime_nsec = now.st_mtimespec.tv_nsec;
#else
        stat->mtime = now.st_mtim.tv_sec, stat->mtime_nsec = now.st_mtim.tv_nsec;
#endif
        stat->ctime = stat->mtime, stat->ctime_nsec = stat->mtime_nsec;
    }
    stat->blocks = (stat->size + 511) / 512;
}

static int androidfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, true);
    if (!IS_ERR(document)) {
        fill(fs, document, -1, stat);
        release(document);
    }
    unlock(&fs->lock);
    return IS_ERR(document) ? PTR_ERR(document) : 0;
}
static int androidfs_stat_walk(struct mount *mount, const char *path, struct statbuf *stat) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, false);
    if (!IS_ERR(document)) {
        fill(fs, document, -1, stat);
        release(document);
    }
    unlock(&fs->lock);
    return IS_ERR(document) ? PTR_ERR(document) : 0;
}
static int androidfs_fstat(struct fd *fd, struct statbuf *stat) {
    struct android_fs *fs = android_fs(fd->mount);
    lock(&fs->lock);
    fill(fs, fd->androidfs.document, fd->real_fd, stat);
    unlock(&fs->lock);
    return 0;
}

static int set_attr(struct android_fs *fs, struct mount *mount, struct document *document, int host, struct attr attr) {
    bool same = false;
    switch (attr.type) {
        case attr_uid: same = attr.uid == fs->uid; break;
        case attr_gid: same = attr.gid == fs->gid; break;
        case attr_mode: same = (attr.mode & 07777) == (shown_mode(fs, document) & 07777); break;
        case attr_size: {
            if (document->is_folder)
                return _EISDIR;
            int own = host < 0 ? host_open(fs, mount->source, document, "rw") : -1, err = 0;
            if (host < 0 && own < 0)
                return own;
            if (ftruncate(host < 0 ? own : host, attr.size) < 0)
                err = errno_map();
            if (own >= 0)
                close(own);
            document->seen = 0;
            return err;
        }
    }
    return same || fs->quiet ? 0 : _EPERM;
}
static int androidfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, false);
    int err = IS_ERR(document) ? PTR_ERR(document) : set_attr(fs, mount, document, -1, attr);
    if (!IS_ERR(document))
        release(document);
    unlock(&fs->lock);
    return err;
}
static int androidfs_fsetattr(struct fd *fd, struct attr attr) {
    struct android_fs *fs = android_fs(fd->mount);
    lock(&fs->lock);
    int err = set_attr(fs, fd->mount, fd->androidfs.document, fd->real_fd, attr);
    unlock(&fs->lock);
    return err;
}

static int set_times(struct document *document, int host, struct timespec atime, struct timespec mtime) {
    int err = futimens(host, (struct timespec [2]) {atime, mtime}) < 0 ? errno_map() : 0;
    document->seen = 0;
    return err;
}
static int androidfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->lock);
    struct document *document = look_up(mount, path, false);
    int err = IS_ERR(document) ? PTR_ERR(document) : document->is_folder ? (fs->quiet ? 0 : _EPERM) : 0;
    if (err == 0 && !document->is_folder) {
        int host = host_open(fs, mount->source, document, "rw");
        err = host < 0 ? host : set_times(document, host, atime, mtime);
        if (host >= 0)
            close(host);
    }
    if (!IS_ERR(document))
        release(document);
    unlock(&fs->lock);
    return err;
}
static int androidfs_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct android_fs *fs = android_fs(fd->mount);
    if (fd->real_fd < 0)
        return fs->quiet ? 0 : _EPERM;
    lock(&fs->lock);
    int err = set_times(fd->androidfs.document, fd->real_fd, atime, mtime);
    unlock(&fs->lock);
    return err;
}

static int androidfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct android_fs *fs = android_fs(mount);
    uint64_t total = 0, available = 0;
    if (fs->calls->space != NULL)
        fs->calls->space(fs->host, mount->source, &total, &available);
    stat->bsize = stat->frsize = 4096;
    stat->blocks = total / 4096;
    stat->bfree = stat->bavail = available / 4096;
    stat->namelen = MAX_NAME;
    return 0;
}

// ==== The mount ====

static int options(const char *info, struct android_fs *fs) {
    char *copy = strdup(info), *rest = copy, *option;
    int err = copy == NULL ? _ENOMEM : 0;
    while (err == 0 && (option = strsep(&rest, ",")) != NULL) {
        char *value = strchr(option, '='), *end;
        if (strcmp(option, "quiet") == 0)
            fs->quiet = true;
        if (value == NULL)
            continue;
        *value++ = '\0';
        bool octal = strcmp(option, "fmask") == 0 || strcmp(option, "dmask") == 0;
        unsigned long number = strtoul(value, &end, octal ? 8 : 10);
        if (*value < '0' || *value > '9' || *end != '\0')
            err = _EINVAL;
        else if (strcmp(option, "cache") == 0)
            fs->cache = number;
        else if (strcmp(option, "uid") == 0)
            fs->uid = number;
        else if (strcmp(option, "gid") == 0)
            fs->gid = number;
        else if (strcmp(option, "fmask") == 0)
            fs->fmask = number & 0777;
        else if (strcmp(option, "dmask") == 0)
            fs->dmask = number & 0777;
    }
    free(copy);
    return err;
}

// (What the mount is of comes from androidfs_mount(), on the same thread.)
struct given { const struct androidfs_host *calls; void *host; const char *id; };
static __thread const struct given *given;

static void make_fdops(void) {
    file_fdops = realfs_fdops;
    file_fdops.write = file_write;
    file_fdops.getflags = file_getflags;
    file_fdops.setflags = file_setflags;
    write_only_fdops = file_fdops;
    write_only_fdops.read = no_reading;
    write_only_fdops.pread = no_pread;
    write_only_fdops.mmap = no_mmap;
    write_only_fdops.getflags = write_only_getflags;
}

static int androidfs_mount_new(struct mount *mount) {
    if (given == NULL)
        return _ENODEV;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, make_fdops);
    struct android_fs *fs = calloc(1, sizeof(*fs));
    if (fs == NULL)
        return _ENOMEM;
    static _Atomic unsigned last;
    lock_init(&fs->changing);
    lock_init(&fs->lock);
    lock_init(&fs->appending);
    fs->calls = given->calls;
    fs->host = given->host;
    fs->dev = dev_make(0, 0x50000 + ++last);
    fs->cache = 1000;
    fs->fmask = 0133;
    fs->dmask = 022;
    fs->buckets = 64;
    fs->names = calloc(fs->buckets, sizeof(*fs->names));
    int err = fs->names == NULL ? _ENOMEM : options(mount->info, fs);
    if (err == 0 && (fs->root = new_document(fs, NULL, "", given->id)) == NULL)
        err = _ENOMEM;
    if (err < 0) {
        free(fs->names);
        free(fs);
        return err;
    }
    fs->root->is_folder = fs->root->writable = true;
    mount->data = fs;
    return 0;
}
static int androidfs_umount(struct mount *mount) {
    struct android_fs *fs = android_fs(mount);
    lock(&fs->lock);
    while (!list_empty(&fs->root->inside))
        forget(fs, list_first_entry(&fs->root->inside, struct document, others));
    release(fs->root);
    unlock(&fs->lock);
    free(fs->names);
    free(fs);
    return 0;
}

int androidfs_mount(const struct androidfs_host *calls, void *host, const char *tree, const char *id, const char *point, const char *info, int flags) {
    struct given what = {calls, host, id};
    given = &what;
    struct mount *mount = mount_make(&androidfs, tree, point, info, flags);
    given = NULL;
    if (IS_ERR(mount))
        return PTR_ERR(mount);
    lock(&mounts_lock);
    int err = mount_add(mount);
    unlock(&mounts_lock);
    return err;
}

struct change { const char *tree, *id; };
static void changed(struct vfsmount *place, void *arg) {
    const struct change *change = arg;
    if (strcmp(place->mount->source, change->tree) != 0)
        return;
    struct android_fs *fs = android_fs(place->mount);
    lock(&fs->lock);
    if (change->id == NULL || (fs->root->id != NULL && strcmp(fs->root->id, change->id) == 0))
        fs->root->listed = 0;
    for (size_t i = 0; i < fs->buckets; i++)
        for (struct document *document = fs->names[i]; document != NULL; document = document->same)
            if (change->id == NULL || (document->id != NULL && strcmp(document->id, change->id) == 0) ||
                    (document->folder->id != NULL && strcmp(document->folder->id, change->id) == 0))
                document->listed = document->seen = 0;
    unlock(&fs->lock);
}
void androidfs_changed(const char *tree, const char *id) {
    mounts_of(&androidfs, changed, &(struct change) {tree, id});
}

const struct fs_ops androidfs = {
    .name = "androidfs", .magic = 0x616e6472,
    .mount = androidfs_mount_new,
    .umount = androidfs_umount,
    .statfs = androidfs_statfs,
    .open = androidfs_open,
    .close = androidfs_close,
    .unlink = androidfs_unlink,
    .rmdir = androidfs_rmdir,
    .rename = androidfs_rename,
    .mkdir = androidfs_mkdir,
    .mknod = androidfs_mknod,
    .stat = androidfs_stat,
    .stat_walk = androidfs_stat_walk,
    .fstat = androidfs_fstat,
    .setattr = androidfs_setattr,
    .fsetattr = androidfs_fsetattr,
    .utime = androidfs_utime,
    .futime = androidfs_futime,
    .getpath = androidfs_getpath,
    .flock = realfs_flock,
};
