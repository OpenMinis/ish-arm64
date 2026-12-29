#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/overlay.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/stat.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "util/list.h"
#include "util/sync.h"

// The number of a lower layer's file here. It stays when the file is copied up.
#define LOWER_INO(layer, ino) ((uint64_t) ((layer) + 1) << 48 | (ino))
// Names nobody uses are remembered up to this many.
#define IDLE_NAMES 8192
#define NAME_BUCKETS 4096
#define NODE_BUCKETS 1024
#define MAX_LOWER 64
#define WHOLE UINT64_MAX

// A folder of another mount. `root` is its path there, "" for all of it.
struct layer {
    struct mount *mount;
    char *root;
};

// A file, whatever its names and wherever it is.
struct node {
    uint64_t ino;
    struct node *next;          // of its bucket
    // By fs->lock:
    unsigned refs;              // names and descriptors that have it
    unsigned opens;             // descriptors
    mode_t_ type;
    bool upper;                 // the upper layer has it, with its attributes,
    bool partly;                // but what is in the file is still the lower one's
    bool closed;                // a folder: what the lower layers have under its name is not a part of it, only what `low` says
    bool mixed;                 // a folder: some of what is in it has another number here than in the upper layer
    unsigned links;             // of a lower file with several names: how many are left. The upper one is in the index then
    bool known;                 // `stat` is right. Never of a file in the upper layer, which is asked
    struct statbuf stat;
    // By `lock` (always taken after fs->lock):
    lock_t lock;
    struct fd *data;            // while it is open: the layer's descriptor with the content
    struct fd *before;          // the lower one's, if it was copied meanwhile: somebody may still have it mapped
    bool grown;                 // `data` is the upper layer's
    char *low[];                // its path in each lower mount, or NULL. Of a file only the first one counts
};

// A name in a folder. Those that are not there are remembered, too (without a node).
struct name {
    struct name *parent;
    struct name *next;          // of its bucket
    struct list idle;
    struct node *node;
    unsigned refs;              // names under it, and descriptors
    bool gone;                  // removed or replaced; found by nobody
    bool upper;                 // the upper layer has this name,
    bool white;                 // or says that it is gone
    unsigned length;
    char *text;
};

struct overlay {
    lock_t lock;
    dev_t_ dev;
    bool writes;                // it has an upper layer
    bool marks;                 // which keeps extended attributes
    struct layer upper, work, *lower;
    unsigned lowers;
    struct name *root;
    struct name *names[NAME_BUCKETS];
    struct node *nodes[NODE_BUCKETS];
    struct list idle;
    unsigned idle_count;
    // A change: see begin().
    unsigned depth;
    struct undo {
        struct name *name;
        struct node *node;
        bool name_upper, white, upper, partly, closed, mixed;
        unsigned links;
    } *undo;
    size_t undo_count, undo_room;
};

struct snapshot {
    size_t count, room;
    struct entry { uint64_t ino; unsigned rank; byte_t type; char *text; } *entries;
};

// fd->fs_data
struct open {
    struct name *name;
    struct node *node;
    struct snapshot *list;
    bool reads, writes;
};

static struct overlay *of(struct mount *mount) { return mount->data; }

// ==== The layers ====

static int join(char *out, const char *folder, const char *name, size_t length) {
    size_t above = strlen(folder);
    if (above + 1 + length >= MAX_PATH)
        return _ENAMETOOLONG;
    memmove(out, folder, above);
    out[above] = '/';
    memcpy(out + above + 1, name, length);
    out[above + 1 + length] = '\0';
    return 0;
}

static int layer_stat(const struct layer *layer, const char *path, struct statbuf *stat) {
    *stat = (struct statbuf) {0};
    return layer->mount->fs->stat(layer->mount, path, stat);
}

static struct fd *layer_open(const struct layer *layer, const char *path, int flags, int mode) {
    struct fd *fd = layer->mount->fs->open(layer->mount, path, flags, mode);
    if (!IS_ERR(fd)) {
        fd->mount = layer->mount;
        mount_retain(layer->mount);
        fd->flags = flags;
    }
    return fd;
}

#define UPPER(fs, op, ...) ((fs)->upper.mount->fs->op == NULL ? _EPERM : (fs)->upper.mount->fs->op((fs)->upper.mount, __VA_ARGS__))

static bool is_white(const struct statbuf *stat) { return S_ISCHR(stat->mode) && stat->rdev == 0; }

// ==== What is remembered of a file ====

// The extended attribute: strings, each with a NUL behind it. "i<number>": its number here. "c": closed. "p": partly.
// "m": mixed. "n<count>": links. "l<layer>:<path>": low, where it cannot be told from the folder it is in.
#define MARKS "trusted.overlay.node"

static int save_marks(struct overlay *fs, const char *path, const struct node *node) {
    if (!fs->marks)
        return 0;
    bool with_low = node->closed || node->partly;
    size_t size = 64, used = 0;
    for (unsigned i = 0; with_low && i < fs->lowers; i++)
        size += node->low[i] != NULL ? strlen(node->low[i]) + 16 : 0;
    char *marks = malloc(size);
    if (marks == NULL)
        return _ENOMEM;
#define SAY(...) (used += (size_t) snprintf(marks + used, size - used, __VA_ARGS__) + 1)
    SAY("i%" PRIu64, node->ino);
    if (node->closed)
        SAY("c");
    if (node->partly)
        SAY("p");
    if (node->mixed)
        SAY("m");
    if (node->links > 0)
        SAY("n%u", node->links);
    for (unsigned i = 0; with_low && i < fs->lowers; i++) {
        if (node->low[i] != NULL)
            SAY("l%u:%s", i, node->low[i]);
    }
#undef SAY
    int err = UPPER(fs, setxattr, path, MARKS, marks, used);
    free(marks);
    return err;
}

// The attribute's strings, to be freed; NULL without any (or with *err).
static char *read_marks(const struct layer *layer, const char *path, size_t *size, int *err) {
    const struct fs_ops *ops = layer->mount->fs;
    if (ops->getxattr == NULL)
        return NULL;
    size_t room = 256;
    for (;;) {
        char *marks = malloc(room + 1);
        if (marks == NULL) {
            *err = _ENOMEM;
            return NULL;
        }
        ssize_t n = ops->getxattr(layer->mount, path, MARKS, marks, room);
        if (n > 0) {
            marks[n] = '\0';
            *size = (size_t) n;
            return marks;
        }
        free(marks);
        if (n == _ERANGE && room < 1 << 20) {
            room *= 16;
            continue;
        }
        if (n < 0 && n != _ENODATA)
            *err = (int) n;
        return NULL;
    }
}

// ==== Nodes ====

static struct node *node_new(struct overlay *fs, uint64_t ino, mode_t_ mode) {
    struct node *node = calloc(1, sizeof(struct node) + fs->lowers * sizeof(char *));
    if (node == NULL)
        return NULL;
    node->ino = ino;
    node->type = mode & S_IFMT;
    lock_init(&node->lock);
    return node;
}

static void node_free(struct overlay *fs, struct node *node) {
    for (unsigned i = 0; i < fs->lowers; i++)
        free(node->low[i]);
    free(node);
}

static void node_keep(struct overlay *fs, struct node *node) {
    struct node **bucket = &fs->nodes[node->ino % NODE_BUCKETS];
    node->next = *bucket;
    *bucket = node;
}

static struct node *node_find(struct overlay *fs, uint64_t ino) {
    struct node *node = fs->nodes[ino % NODE_BUCKETS];
    while (node != NULL && node->ino != ino)
        node = node->next;
    return node;
}

static void node_ref(struct node *node) { node->refs++; }

static void node_unref(struct overlay *fs, struct node *node) {
    if (node == NULL || --node->refs > 0)
        return;
    struct node **link = &fs->nodes[node->ino % NODE_BUCKETS];
    while (*link != NULL && *link != node)
        link = &(*link)->next;
    if (*link != NULL)
        *link = node->next;
    node_free(fs, node);
}

// The first layer that has it. -1: only the upper one.
static int first_low(const struct overlay *fs, const struct node *node) {
    for (unsigned i = 0; i < fs->lowers; i++) {
        if (node->low[i] != NULL)
            return (int) i;
    }
    return -1;
}

// ==== Names ====

static unsigned bucket(const struct name *parent, const char *text, size_t length) {
    uint64_t hash = (uintptr_t) parent >> 4;
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ (unsigned char) text[i]) * 1099511628211ULL;
    return (unsigned) (hash ^ hash >> 32) % NAME_BUCKETS;
}

static void name_ref(struct overlay *fs, struct name *name) {
    if (name->refs++ == 0 && !list_null(&name->idle)) {
        list_remove(&name->idle);
        fs->idle_count--;
    }
}

static void name_hide(struct overlay *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    while (*link != NULL && *link != name)
        link = &(*link)->next;
    if (*link != NULL)
        *link = name->next;
    name->next = NULL;
}

static void name_show(struct overlay *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    name->next = *link;
    *link = name;
}

static void name_unref(struct overlay *fs, struct name *name);

static void name_free(struct overlay *fs, struct name *name) {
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

static void name_unref(struct overlay *fs, struct name *name) {
    if (--name->refs > 0)
        return;
    if (name->gone) {
        name_free(fs, name);
        return;
    }
    list_add_tail(&fs->idle, &name->idle);
    fs->idle_count++;
}

// Whoever has it open keeps it; nobody finds it any more.
static void name_forget(struct overlay *fs, struct name *name) {
    name_hide(fs, name);
    name->gone = true;
    node_unref(fs, name->node);
    name->node = NULL;
    if (name->refs == 0)
        name_free(fs, name);
}

static struct name *name_new(struct overlay *fs, struct name *parent, const char *text, size_t length, struct node *node) {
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

static void enter(struct overlay *fs) { lock(&fs->lock); }
// Names nobody uses go here, and nowhere else: what was looked up is there until then.
static void leave(struct overlay *fs) {
    while (fs->idle_count > IDLE_NAMES)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    unlock(&fs->lock);
}

// Where the upper layer has this name, or would have it.
static int upper_path(const struct overlay *fs, const struct name *name, char out[MAX_PATH]) {
    size_t above = strlen(fs->upper.root), length = above;
    for (const struct name *n = name; n->parent != NULL; n = n->parent)
        length += n->length + 1;
    if (length >= MAX_PATH)
        return _ENAMETOOLONG;
    memcpy(out, fs->upper.root, above);
    out[length] = '\0';
    for (const struct name *n = name; n->parent != NULL; n = n->parent) {
        length -= n->length;
        memcpy(out + length, n->text, n->length);
        out[--length] = '/';
    }
    return 0;
}

static int index_path(const struct overlay *fs, uint64_t ino, char out[MAX_PATH]) {
    return snprintf(out, MAX_PATH, "%s/index/%" PRIx64, fs->work.root, ino) < MAX_PATH ? 0 : _ENAMETOOLONG;
}

// Where the upper layer has the file. _ENOENT: nowhere any more, or it cannot be told; then node->stat is all there is.
static int upper_place(const struct overlay *fs, const struct name *name, const struct node *node, char out[MAX_PATH]) {
    if (node->links > 0)
        return index_path(fs, node->ino, out);
    return name->gone ? _ENOENT : upper_path(fs, name, out);
}

static void free_low(const struct overlay *fs, char **low) {
    for (unsigned i = 0; i < fs->lowers; i++) {
        free(low[i]);
        low[i] = NULL;
    }
}

// What the lower layers have under this name in a folder: its paths into `low`, all of a folder's, only the uppermost of
// anything else. That one's layer, with its attributes; -1: there is nothing, or *err.
static int find_lower(const struct overlay *fs, const struct node *folder, const char *text, size_t length, char **low, struct statbuf *first, int *err) {
    int found = -1;
    for (unsigned i = 0; i < fs->lowers; i++) {
        if (folder->low[i] == NULL)
            continue;
        char path[MAX_PATH];
        struct statbuf stat;
        if ((*err = join(path, folder->low[i], text, length)) < 0)
            break;
        int result = layer_stat(&fs->lower[i], path, &stat);
        if (result == _ENOENT)
            continue;
        if (result < 0) {
            *err = result;
            break;
        }
        // Hides what is below it. So does a file.
        if (is_white(&stat) || (found >= 0 && !S_ISDIR(stat.mode)))
            break;
        if ((low[i] = strdup(path)) == NULL) {
            *err = _ENOMEM;
            break;
        }
        if (found < 0) {
            found = (int) i;
            *first = stat;
        }
        if (!S_ISDIR(stat.mode))
            break;
        // It may have been an upper one itself.
        size_t size;
        char *marks = read_marks(&fs->lower[i], path, &size, err);
        bool closed = false;
        for (char *p = marks; marks != NULL && p < marks + size; p += strlen(p) + 1)
            closed |= *p == 'c';
        free(marks);
        if (closed || *err < 0)
            break;
    }
    if (*err == 0)
        return found;
    free_low(fs, low);
    return -1;
}

static bool is_below(const struct overlay *fs, const struct name *name, int *err) {
    char *low[MAX_LOWER] = {0};
    struct statbuf stat;
    bool is = find_lower(fs, name->parent->node, name->text, name->length, low, &stat, err) >= 0;
    free_low(fs, low);
    return is;
}

// The node of what the upper layer has at `path`.
static struct node *node_upper(struct overlay *fs, const struct node *folder, const char *text, size_t length, const char *path, const struct statbuf *stat, int *err) {
    size_t size = 0;
    char *marks = read_marks(&fs->upper, path, &size, err);
    uint64_t ino = stat->inode;
    for (char *p = marks; marks != NULL && p < marks + size; p += strlen(p) + 1) {
        if (*p == 'i')
            ino = strtoull(p + 1, NULL, 10);
    }
    struct node *node = *err < 0 ? NULL : node_find(fs, ino);
    if (node != NULL || *err < 0) {
        free(marks);
        return node;
    }
    if ((node = node_new(fs, ino, stat->mode)) == NULL)
        *err = _ENOMEM;
    for (char *p = marks; *err == 0 && marks != NULL && p < marks + size; p += strlen(p) + 1) {
        if (*p == 'c')
            node->closed = true;
        else if (*p == 'p')
            node->partly = true;
        else if (*p == 'm')
            node->mixed = true;
        else if (*p == 'n')
            node->links = (unsigned) strtoul(p + 1, NULL, 10);
        else if (*p == 'l') {
            char *rest;
            unsigned long layer = strtoul(p + 1, &rest, 10);
            if (*rest == ':' && layer < fs->lowers && (node->low[layer] = strdup(rest + 1)) == NULL)
                *err = _ENOMEM;
        }
    }
    free(marks);
    if (*err == 0) {
        node->upper = true;
        if (S_ISDIR(stat->mode) && !node->closed && folder != NULL) {
            struct statbuf below;
            if (find_lower(fs, folder, text, length, node->low, &below, err) >= 0 && !S_ISDIR(below.mode))
                free_low(fs, node->low);
        }
    }
    if (*err < 0) {
        if (node != NULL)
            node_free(fs, node);
        return NULL;
    }
    if (!S_ISREG(stat->mode)) {
        node->stat = *stat;
        node->known = true;
    }
    node_keep(fs, node);
    return node;
}

// Of what only the lower layers have under this name. NULL: nothing, or *err.
static struct node *node_lower(struct overlay *fs, const struct node *folder, const char *text, size_t length, int *err) {
    char *low[MAX_LOWER] = {0};
    struct statbuf stat;
    int layer = find_lower(fs, folder, text, length, low, &stat, err);
    if (layer < 0)
        return NULL;
    uint64_t ino = LOWER_INO(layer, stat.inode);
    bool several = !S_ISDIR(stat.mode) && stat.nlink > 1;
    struct node *node = several && !fs->marks && fs->writes ? NULL : node_find(fs, ino);
    if (node != NULL) {
        free_low(fs, low);
        return node;
    }
    if ((node = node_new(fs, ino, stat.mode)) == NULL) {
        free_low(fs, low);
        *err = _ENOMEM;
        return NULL;
    }
    memcpy(node->low, low, fs->lowers * sizeof(char *));
    node->stat = stat;
    node->known = true;
    char path[MAX_PATH];
    size_t size;
    char *marks = NULL;
    struct statbuf upper;
    // Another name of it was changed.
    if (several && fs->marks && index_path(fs, ino, path) == 0 && layer_stat(&fs->upper, path, &upper) == 0)
        marks = read_marks(&fs->upper, path, &size, err);
    for (char *p = marks; marks != NULL && p < marks + size; p += strlen(p) + 1) {
        if (*p == 'p')
            node->partly = true;
        else if (*p == 'n')
            node->links = (unsigned) strtoul(p + 1, NULL, 10);
    }
    if (marks != NULL) {
        node->upper = true;
        node->known = !S_ISREG(stat.mode);
        node->stat = upper;
    }
    free(marks);
    if (*err < 0) {
        node_free(fs, node);
        return NULL;
    }
    // Without marks its names are files of their own once they are changed.
    if (!several || fs->marks || !fs->writes)
        node_keep(fs, node);
    return node;
}

// Looks a name up. It may have no node: then nothing is there.
static struct name *child(struct overlay *fs, struct name *parent, const char *text, size_t length, int *err) {
    struct node *folder = parent->node, *node = NULL;
    if (folder == NULL || !S_ISDIR(folder->type)) {
        *err = folder == NULL ? _ENOENT : _ENOTDIR;
        return NULL;
    }
    for (struct name *name = fs->names[bucket(parent, text, length)]; name != NULL; name = name->next) {
        if (name->parent == parent && name->length == length && memcmp(name->text, text, length) == 0)
            return name;
    }
    bool upper = false, white = false;
    if (folder->upper) {
        char path[MAX_PATH];
        struct statbuf stat;
        if ((*err = upper_path(fs, parent, path)) < 0 || (*err = join(path, path, text, length)) < 0)
            return NULL;
        int found = layer_stat(&fs->upper, path, &stat);
        if (found < 0 && found != _ENOENT) {
            *err = found;
            return NULL;
        }
        white = found == 0 && is_white(&stat);
        upper = found == 0 && !white;
        if (upper && (node = node_upper(fs, folder, text, length, path, &stat, err)) == NULL)
            return NULL;
    }
    if (!upper && !white) {
        node = node_lower(fs, folder, text, length, err);
        if (*err < 0)
            return NULL;
    }
    struct name *name = name_new(fs, parent, text, length, node);
    if (name == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    name->upper = upper;
    name->white = white;
    return name;
}

// `path` is normalized. With `last`, stops at the folder and says what its last name is.
static struct name *walk(struct overlay *fs, const char *path, const char **last, int *err) {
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
    if (last != NULL && !S_ISDIR(name->node->type)) {
        *err = _ENOTDIR;
        return NULL;
    }
    return name;
}

static struct name *walk_child(struct overlay *fs, const char *path, struct name **parent, int *err) {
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

// ==== Attributes ====

// As the layer has them, with the number and the names it has here. With fs->lock.
static int attributes(struct overlay *fs, const struct name *name, struct node *node, struct statbuf *stat) {
    int err = 0;
    if (node->known) {
        *stat = node->stat;
    } else if (S_ISREG(node->type) && node->data != NULL && node->grown) {
        err = node->data->mount->fs->fstat(node->data, stat);
    } else {
        char path[MAX_PATH];
        struct statbuf low;
        int layer = first_low(fs, node);
        err = upper_place(fs, name, node, path);
        if (err == 0)
            err = layer_stat(&fs->upper, path, stat);
        if (err == 0 && node->partly) {
            err = layer < 0 ? _EIO : layer_stat(&fs->lower[layer], node->low[layer], &low);
            stat->size = low.size;
            stat->blocks = low.blocks;
        }
        if (err == 0 && !S_ISREG(node->type)) {
            node->stat = *stat;
            node->known = true;
        }
    }
    stat->dev = fs->dev;
    stat->inode = node->ino;
    if (S_ISDIR(node->type))
        stat->nlink = stat->nlink > 0;
    else if (node->links > 0)
        stat->nlink = node->links;
    return err;
}

// ==== Changes ====

// One is several of the upper layer's. If that can (fs_ops.group), all of them are done or none, also after a sudden end, and
// what is remembered here goes back with them. begin() and finish() may be nested: the outermost ones count.
static int begin(struct overlay *fs) {
    int err = fs->depth == 0 && fs->upper.mount->fs->group != NULL ? UPPER(fs, group, GROUP_BEGIN_) : 0;
    if (err == 0)
        fs->depth++;
    return err;
}

// Before any of these changes. `name` or `node` may be NULL.
static int remember(struct overlay *fs, struct name *name, struct node *node) {
    if (fs->undo_count == fs->undo_room) {
        size_t room = fs->undo_room ? fs->undo_room * 2 : 16;
        struct undo *more = realloc(fs->undo, room * sizeof(*more));
        if (more == NULL)
            return _ENOMEM;
        fs->undo = more;
        fs->undo_room = room;
    }
    struct undo undo = {.name = name, .node = node};
    if (name != NULL) {
        undo.name_upper = name->upper;
        undo.white = name->white;
    }
    if (node != NULL) {
        undo.upper = node->upper;
        undo.partly = node->partly;
        undo.closed = node->closed;
        undo.mixed = node->mixed;
        undo.links = node->links;
    }
    fs->undo[fs->undo_count++] = undo;
    return 0;
}

// `err`, or why it could not be done after all. Names go and nodes come only after it.
static int finish(struct overlay *fs, int err) {
    if (--fs->depth > 0)
        return err;
    bool can = fs->upper.mount->fs->group != NULL;
    if (can) {
        int result = UPPER(fs, group, err < 0 ? GROUP_UNDO_ : GROUP_END_);
        if (err == 0)
            err = result;
    }
    for (size_t i = fs->undo_count; can && err < 0 && i-- > 0; ) {
        const struct undo *undo = &fs->undo[i];
        if (undo->name != NULL) {
            undo->name->upper = undo->name_upper;
            undo->name->white = undo->white;
        }
        struct node *node = undo->node;
        if (node == NULL)
            continue;
        node->upper = undo->upper;
        node->partly = undo->partly;
        node->closed = undo->closed;
        node->mixed = undo->mixed;
        node->links = undo->links;
        int layer = first_low(fs, node);
        node->known = !node->upper && layer >= 0 && layer_stat(&fs->lower[layer], node->low[layer], &node->stat) == 0;
    }
    fs->undo_count = 0;
    return err;
}

// Something in a folder changed: so did its time.
static void stale(struct name *folder) {
    if (folder->node->upper)
        folder->node->known = false;
}

static struct timespec now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t;
}

// The last name of a file goes that somebody has open: these are its attributes from then on.
static void freeze(struct overlay *fs, const struct name *name, struct node *node) {
    struct statbuf stat;
    if (node->opens == 0 || attributes(fs, name, node, &stat) < 0)
        return;
    struct timespec t = now();
    stat.nlink -= stat.nlink > 0;
    stat.ctime = (dword_t) t.tv_sec;
    stat.ctime_nsec = (dword_t) t.tv_nsec;
    node->stat = stat;
    // The descriptor knows better.
    node->known = !(S_ISREG(node->type) && node->upper && !node->partly);
}

// ==== Copying up ====

static ssize_t read_part(struct fd *fd, void *buf, size_t size, uint64_t at) {
    if (fd->ops->pread != NULL)
        return fd->ops->pread(fd, buf, size, (off_t) at);
    lock(&fd->lock);
    off_t_ err = fd->ops->lseek != NULL ? fd->ops->lseek(fd, (off_t_) at, LSEEK_SET) : _ESPIPE;
    ssize_t n = err < 0 ? (ssize_t) err : fd->ops->read(fd, buf, size);
    unlock(&fd->lock);
    return n;
}

static ssize_t write_part(struct fd *fd, const void *buf, size_t size, uint64_t at) {
    if (fd->ops->pwrite != NULL)
        return fd->ops->pwrite(fd, buf, size, (off_t) at);
    lock(&fd->lock);
    off_t_ err = fd->ops->lseek != NULL ? fd->ops->lseek(fd, (off_t_) at, LSEEK_SET) : _ESPIPE;
    ssize_t n = err < 0 ? (ssize_t) err : fd->ops->write(fd, buf, size);
    unlock(&fd->lock);
    return n;
}

// `keep` bytes of what the lower layer has in a file.
static int copy_content(struct overlay *fs, const struct node *node, struct fd *to, uint64_t keep) {
    int layer = first_low(fs, node);
    if (layer < 0)
        return _EIO;
    if (keep == 0)
        return 0;
    struct fd *from = layer_open(&fs->lower[layer], node->low[layer], O_RDONLY_, 0);
    if (IS_ERR(from))
        return PTR_ERR(from);
    size_t room = 1 << 18;
    char *part = malloc(room);
    ssize_t n = part == NULL ? _ENOMEM : 0;
    for (uint64_t at = 0; n >= 0 && at < keep; at += (uint64_t) n) {
        n = read_part(from, part, keep - at < room ? (size_t) (keep - at) : room, at);
        if (n == 0)
            break;
        for (ssize_t done = 0, m; n > 0 && done < n; done += m) {
            m = write_part(to, part + done, (size_t) (n - done), at + (uint64_t) done);
            if (m <= 0) {
                n = m < 0 ? m : _EIO;
                break;
            }
        }
    }
    free(part);
    fd_close(from);
    return n < 0 ? (int) n : 0;
}

static struct timespec atime_of(const struct statbuf *stat) { return (struct timespec) {.tv_sec = stat->atime, .tv_nsec = stat->atime_nsec}; }
static struct timespec mtime_of(const struct statbuf *stat) { return (struct timespec) {.tv_sec = stat->mtime, .tv_nsec = stat->mtime_nsec}; }

// Opens what has the content, for all who have it open. Both locks.
static int open_data(struct overlay *fs, const struct name *name, struct node *node) {
    bool grown = node->upper && !node->partly;
    if (node->data != NULL && node->grown == grown)
        return 0;
    struct fd *data;
    if (grown) {
        char path[MAX_PATH];
        int err = upper_place(fs, name, node, path);
        if (err < 0)
            return err;
        data = layer_open(&fs->upper, path, O_RDWR_, 0);
        if (data == ERR_PTR(_EACCES))
            data = layer_open(&fs->upper, path, O_RDONLY_, 0);
    } else {
        int layer = first_low(fs, node);
        data = layer < 0 ? ERR_PTR(_EIO) : layer_open(&fs->lower[layer], node->low[layer], O_RDONLY_, 0);
    }
    if (IS_ERR(data))
        return PTR_ERR(data);
    node->before = node->data;
    node->data = data;
    node->grown = grown;
    return 0;
}

static int lift(struct overlay *fs, struct name *name, struct node *node, bool content, uint64_t keep);

// Makes the upper layer's file or folder: beside its place, then all at once there. Within begin() and finish().
static int copy_up(struct overlay *fs, struct name *name, bool content, uint64_t keep) {
    struct node *node = name->node;
    struct statbuf stat;
    char path[MAX_PATH], to[MAX_PATH], buf[MAX_PATH];
    int err = attributes(fs, name, node, &stat), layer = first_low(fs, node);
    if (err == 0)
        err = layer < 0 ? _EIO : join(path, fs->work.root, "new", 3);
    if (err == 0)
        err = upper_path(fs, name, to);
    if (err == 0)
        err = remember(fs, name, node);
    if (err < 0)
        return err;
    UPPER(fs, unlink, path); // left by a sudden end
    UPPER(fs, rmdir, path);
    if (S_ISREG(stat.mode)) {
        struct fd *fd = layer_open(&fs->upper, path, O_RDWR_ | O_CREAT_ | O_EXCL_, 0600);
        if (IS_ERR(fd))
            return PTR_ERR(fd);
        if (!content && !fs->marks) {
            content = true;
            keep = WHOLE;
        }
        if (content)
            err = copy_content(fs, node, fd, stat.size < keep ? stat.size : keep);
        int closed = fd_close(fd);
        if (err == 0)
            err = closed;
    } else if (S_ISLNK(stat.mode)) {
        ssize_t n = fs->lower[layer].mount->fs->readlink(fs->lower[layer].mount, node->low[layer], buf, sizeof(buf) - 1);
        if (n < 0)
            return (int) n;
        buf[n] = '\0';
        err = UPPER(fs, symlink, buf, path);
    } else if (S_ISDIR(stat.mode)) {
        err = UPPER(fs, mkdir, path, 0700);
    } else {
        err = UPPER(fs, mknod, path, (stat.mode & S_IFMT) | 0600, (dev_t_) stat.rdev);
    }
    if (err == 0)
        err = UPPER(fs, setattr, path, make_attr(uid, stat.uid));
    if (err == 0)
        err = UPPER(fs, setattr, path, make_attr(gid, stat.gid));
    if (err == 0 && !S_ISLNK(stat.mode))
        err = UPPER(fs, setattr, path, make_attr(mode, stat.mode & 07777));
    if (err == 0) {
        node->partly = S_ISREG(stat.mode) && !content;
        node->links = fs->marks && !S_ISDIR(stat.mode) && stat.nlink > 1 ? stat.nlink : 0;
        err = save_marks(fs, path, node);
    }
    if (err == 0)
        err = UPPER(fs, utime, path, atime_of(&stat), mtime_of(&stat));
    if (err == 0 && node->links > 0 && (err = index_path(fs, node->ino, buf)) == 0)
        err = UPPER(fs, link, path, buf);
    if (err == 0)
        err = UPPER(fs, rename, path, to);
    if (err < 0) {
        if (node->links > 0)
            UPPER(fs, unlink, buf);
        UPPER(fs, unlink, path);
        UPPER(fs, rmdir, path);
        node->partly = false;
        node->links = 0;
        return err;
    }
    name->upper = true;
    node->upper = true;
    node->known = false;
    return 0;
}

// Makes the upper layer have it, and the folders above it: before anything about it changes. With `content` also what is in
// the file, `keep` bytes of it. (`node` is the name's, which does not know it any more when it is gone.)
static int lift(struct overlay *fs, struct name *name, struct node *node, bool content, uint64_t keep) {
    if (node->upper && !(content && node->partly))
        return 0;
    if (name->gone && node->links == 0)
        return _ENOENT;
    int err = begin(fs);
    if (err < 0)
        return err;
    if (!node->upper) {
        err = lift(fs, name->parent, name->parent->node, false, 0);
        if (err == 0)
            err = copy_up(fs, name, content, keep);
    } else {
        // It is as it was before until its marks say so.
        char path[MAX_PATH];
        struct statbuf stat;
        err = attributes(fs, name, node, &stat);
        if (err == 0)
            err = upper_place(fs, name, node, path);
        struct fd *fd = err < 0 ? ERR_PTR(err) : layer_open(&fs->upper, path, O_RDWR_ | O_TRUNC_, 0);
        if (IS_ERR(fd)) {
            err = PTR_ERR(fd);
        } else {
            err = copy_content(fs, node, fd, stat.size < keep ? stat.size : keep);
            int closed = fd_close(fd);
            if (err == 0)
                err = closed;
        }
        if (err == 0)
            err = UPPER(fs, utime, path, atime_of(&stat), mtime_of(&stat));
        if (err == 0)
            err = remember(fs, NULL, node);
        if (err == 0) {
            node->partly = false;
            if ((err = save_marks(fs, path, node)) < 0)
                node->partly = true;
            else
                node->known = false;
        }
    }
    err = finish(fs, err);
    // Never within another change: who writes meanwhile has node->lock, and waits for the end of it.
    if (err == 0 && content && node->data != NULL) {
        lock(&node->lock);
        err = open_data(fs, name, node);
        unlock(&node->lock);
    }
    return err;
}

// Gives a file of several names this one in the upper layer, too: before the name moves. Within begin() and finish().
static int lift_name(struct overlay *fs, struct name *name) {
    char from[MAX_PATH], to[MAX_PATH];
    int err = lift(fs, name, name->node, false, 0);
    if (err < 0 || name->upper)
        return err;
    err = lift(fs, name->parent, name->parent->node, false, 0);
    if (err == 0)
        err = index_path(fs, name->node->ino, from);
    if (err == 0)
        err = upper_path(fs, name, to);
    if (err == 0)
        err = UPPER(fs, link, from, to);
    if (err == 0)
        err = remember(fs, name, NULL);
    if (err == 0)
        name->upper = true;
    return err;
}

// One name more or less of a file that has several. Within begin() and finish().
static int count_links(struct overlay *fs, struct node *node, int change) {
    char path[MAX_PATH];
    int err = index_path(fs, node->ino, path);
    if (err == 0)
        err = remember(fs, NULL, node);
    if (err < 0)
        return err;
    unsigned before = node->links;
    node->links = (unsigned) ((int) node->links + change);
    err = node->links == 0 ? UPPER(fs, unlink, path) : save_marks(fs, path, node);
    if (err < 0)
        node->links = before;
    return err;
}

// ==== Folders ====

static bool snapshot_add(struct snapshot *list, uint64_t ino, unsigned rank, byte_t type, const char *text) {
    if (list->count == list->room) {
        size_t room = list->room ? list->room * 2 : 32;
        struct entry *more = realloc(list->entries, room * sizeof(*more));
        if (more == NULL)
            return false;
        list->entries = more;
        list->room = room;
    }
    char *copy = strdup(text);
    if (copy == NULL)
        return false;
    list->entries[list->count++] = (struct entry) {.ino = ino, .rank = rank, .type = type, .text = copy};
    return true;
}

static int snapshot_order(const void *a, const void *b) {
    const struct entry *x = a, *y = b;
    int order = strcmp(x->text, y->text);
    return order != 0 ? order : (int) x->rank - (int) y->rank;
}

static void snapshot_free(struct snapshot *list) {
    if (list == NULL)
        return;
    for (size_t i = 0; i < list->count; i++)
        free(list->entries[i].text);
    free(list->entries);
    free(list);
}

static byte_t type_of(mode_t_ mode) { return (byte_t) ((mode & S_IFMT) >> 12); }

// Calls `each` with what one layer has in a folder, but "." and "..", until it says something else than 0.
static int list_layer(const struct layer *layer, const char *path, int (*each)(void *context, const struct dir_entry *entry), void *context) {
    struct fd *fd = layer_open(layer, path, O_RDONLY_ | O_DIRECTORY_, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    int result = 0;
    for (;;) {
        struct dir_entry entry;
        entry.type = 0;
        int n = fd->ops->readdir == NULL ? _ENOTDIR : fd->ops->readdir(fd, &entry);
        if (n <= 0) {
            result = n;
            break;
        }
        if (strcmp(entry.name, ".") != 0 && strcmp(entry.name, "..") != 0 && (result = each(context, &entry)) != 0)
            break;
    }
    fd_close(fd);
    return result;
}

struct lister {
    struct overlay *fs;
    struct name *folder;
    const char *path;
    struct snapshot *list;
    int layer;      // -1: the upper one
    bool looks;     // its entries are to be looked up
};

static int see_entry(void *context, const struct dir_entry *entry) {
    struct lister *lister = context;
    struct overlay *fs = lister->fs;
    uint64_t ino = entry->inode;
    byte_t type = entry->type;
    if (lister->layer < 0) {
        if (lister->looks || type == 0) {
            int err = 0;
            struct name *name = child(fs, lister->folder, entry->name, strlen(entry->name), &err);
            if (name == NULL)
                return err;
            // A 0 stands for one that is gone.
            ino = name->node != NULL ? name->node->ino : 0;
            type = name->node != NULL ? type_of(name->node->type) : 0;
        }
    } else {
        ino = LOWER_INO(lister->layer, ino);
        if (type == 0 || type == type_of(S_IFCHR)) {
            char path[MAX_PATH];
            struct statbuf stat;
            int err = join(path, lister->path, entry->name, strlen(entry->name));
            if (err == 0)
                err = layer_stat(&fs->lower[lister->layer], path, &stat);
            if (err < 0)
                return err;
            type = type_of(stat.mode);
            if (is_white(&stat))
                ino = 0;
        }
    }
    return snapshot_add(lister->list, ino, (unsigned) (lister->layer + 1), type, entry->name) ? 0 : _ENOMEM;
}

// Everything in a folder, each name once, in order. With fs->lock.
static struct snapshot *list_folder(struct overlay *fs, struct name *folder, int *err) {
    struct node *node = folder->node;
    struct snapshot *list = calloc(1, sizeof(struct snapshot));
    if (list == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    *err = 0;
    if (node == NULL) // removed
        return list;
    struct lister lister = {.fs = fs, .folder = folder, .list = list, .layer = -1, .looks = node->mixed || first_low(fs, node) >= 0};
    if (node->upper) {
        char path[MAX_PATH];
        *err = upper_path(fs, folder, path);
        if (*err == 0)
            *err = list_layer(&fs->upper, path, see_entry, &lister);
    }
    for (lister.layer = 0; *err == 0 && lister.layer < (int) fs->lowers; lister.layer++) {
        if ((lister.path = node->low[lister.layer]) != NULL)
            *err = list_layer(&fs->lower[lister.layer], lister.path, see_entry, &lister);
    }
    if (*err < 0) {
        snapshot_free(list);
        return NULL;
    }
    qsort(list->entries, list->count, sizeof(*list->entries), snapshot_order);
    // Of each name the uppermost counts, and one that is gone there is gone.
    size_t kept = 0;
    char last[NAME_MAX + 1] = "";
    for (size_t i = 0; i < list->count; i++) {
        struct entry entry = list->entries[i];
        bool again = strcmp(entry.text, last) == 0;
        if (!again)
            snprintf(last, sizeof(last), "%s", entry.text);
        if (again || entry.ino == 0)
            free(entry.text);
        else
            list->entries[kept++] = entry;
    }
    list->count = kept;
    return list;
}

static int is_empty(struct overlay *fs, struct name *folder) {
    int err;
    struct snapshot *list = list_folder(fs, folder, &err);
    if (list != NULL && list->count > 0)
        err = _ENOTEMPTY;
    snapshot_free(list);
    return err;
}

// ==== Names that come and go. All within begin() and finish(), with fs->lock. ====

static int collect(void *context, const struct dir_entry *entry) {
    return snapshot_add(context, entry->inode, 0, 0, entry->name) ? 0 : _ENOMEM;
}

// Removes a folder of the upper layer in which there are only names of what is gone.
static int remove_folder(struct overlay *fs, const char *path) {
    int err = UPPER(fs, rmdir, path);
    if (err != _ENOTEMPTY)
        return err;
    struct snapshot *list = calloc(1, sizeof(struct snapshot));
    if (list == NULL)
        return _ENOMEM;
    err = list_layer(&fs->upper, path, collect, list);
    for (size_t i = 0; err == 0 && i < list->count; i++) {
        char name[MAX_PATH];
        err = join(name, path, list->entries[i].text, strlen(list->entries[i].text));
        if (err == 0)
            err = UPPER(fs, unlink, name);
    }
    snapshot_free(list);
    return err < 0 ? err : UPPER(fs, rmdir, path);
}

static int whiten(struct overlay *fs, const char *path) { return UPPER(fs, mknod, path, S_IFCHR, 0); }

// Takes a name away, and what the lower layers have under it.
static int take_away(struct overlay *fs, struct name *name) {
    char path[MAX_PATH];
    int err = upper_path(fs, name, path);
    bool below = err == 0 && is_below(fs, name, &err);
    if (err == 0 && below)
        err = lift(fs, name->parent, name->parent->node, false, 0);
    if (err == 0 && name->upper)
        err = S_ISDIR(name->node->type) ? remove_folder(fs, path) : UPPER(fs, unlink, path);
    if (err == 0 && below)
        err = whiten(fs, path);
    return err;
}

// Before a file loses a name.
static int prepare_loss(struct overlay *fs, struct name *name) {
    struct node *node = name->node;
    int err = 0;
    // Its other names are to say how many are left.
    if (!node->upper && fs->marks && !S_ISDIR(node->type) && node->stat.nlink > 1)
        err = lift(fs, name, node, false, 0);
    if (err == 0)
        err = remember(fs, NULL, node);
    if (err == 0)
        freeze(fs, name, node);
    return err;
}

// Says of a folder of the upper layer that what the lower ones have under its name is not a part of it.
static int close_folder(struct overlay *fs, struct name *name, struct node *node, const char *path) {
    node->closed = true;
    if (fs->marks)
        return save_marks(fs, path, node);
    // Then each has to be named.
    char *low[MAX_LOWER] = {0};
    struct statbuf stat;
    int err = 0;
    struct snapshot *list = calloc(1, sizeof(struct snapshot));
    if (list == NULL)
        return _ENOMEM;
    if (find_lower(fs, name->parent->node, name->text, name->length, low, &stat, &err) >= 0 && S_ISDIR(stat.mode)) {
        for (unsigned i = 0; err == 0 && i < fs->lowers; i++) {
            if (low[i] != NULL)
                err = list_layer(&fs->lower[i], low[i], collect, list);
        }
    }
    for (size_t i = 0; err == 0 && i < list->count; i++) {
        char gone[MAX_PATH];
        err = join(gone, path, list->entries[i].text, strlen(list->entries[i].text));
        if (err == 0 && (err = whiten(fs, gone)) == _EEXIST)
            err = 0;
    }
    snapshot_free(list);
    free_low(fs, low);
    return err;
}

// Something whose number here is another one than the upper layer's comes into a folder.
static int mix(struct overlay *fs, struct name *folder, const struct node *comes) {
    struct node *node = folder->node;
    if (comes->ino >> 48 == 0 || !fs->marks || node->mixed || first_low(fs, node) >= 0)
        return 0;
    char path[MAX_PATH];
    int err = upper_path(fs, folder, path);
    if (err == 0)
        err = remember(fs, NULL, node);
    node->mixed = true;
    if (err == 0)
        err = save_marks(fs, path, node);
    if (err < 0)
        node->mixed = false;
    return err;
}

// - target: a link's
static int make(struct overlay *fs, struct name *name, mode_t_ mode, dev_t_ dev, const char *target) {
    char path[MAX_PATH];
    struct name *folder = name->parent;
    int err = begin(fs);
    if (err < 0)
        return err;
    err = lift(fs, folder, folder->node, false, 0);
    if (err == 0)
        err = upper_path(fs, name, path);
    if (err == 0 && name->white)
        err = UPPER(fs, unlink, path);
    if (err == 0 && S_ISREG(mode)) {
        struct fd *fd = layer_open(&fs->upper, path, O_RDWR_ | O_CREAT_ | O_EXCL_, mode & 07777);
        err = IS_ERR(fd) ? PTR_ERR(fd) : fd_close(fd);
    } else if (err == 0) {
        err = S_ISDIR(mode) ? UPPER(fs, mkdir, path, mode & 07777) : S_ISLNK(mode) ? UPPER(fs, symlink, target, path) : UPPER(fs, mknod, path, mode, dev);
    }
    struct statbuf stat;
    struct node *node = NULL;
    if (err == 0)
        err = layer_stat(&fs->upper, path, &stat);
    if (err == 0 && (node = node_new(fs, stat.inode, stat.mode)) == NULL)
        err = _ENOMEM;
    if (err == 0) {
        node->upper = true;
        bool below = S_ISDIR(mode) && is_below(fs, name, &err);
        if (err == 0 && below)
            err = close_folder(fs, name, node, path);
    }
    err = finish(fs, err);
    if (err == 0) {
        node_keep(fs, node);
        node_ref(node);
        name->node = node;
        name->upper = true;
        name->white = false;
    } else {
        if (node != NULL)
            node_free(fs, node);
        // Whatever is there now is looked up again.
        name_forget(fs, name);
    }
    stale(folder);
    return err;
}

// ==== File system operations ====

static const struct fd_ops overlay_fdops;
static bool is_readonly(struct mount *mount) { return mount->flags & MS_READONLY_ || !of(mount)->writes; }

static int overlay_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct overlay *fs = of(mount);
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL)
        err = attributes(fs, name, name->node, stat);
    leave(fs);
    return err;
}

static int overlay_fstat(struct fd *fd, struct statbuf *stat) {
    struct overlay *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    enter(fs);
    int err = attributes(fs, open->name, open->node, stat);
    leave(fs);
    return err;
}

// Of a file or its descriptor.
static int change(struct overlay *fs, struct name *name, struct node *node, struct attr attr) {
    char path[MAX_PATH];
    int err;
    if (attr.type == attr_size) {
        if (!S_ISREG(node->type))
            return S_ISDIR(node->type) ? _EISDIR : _EINVAL;
        if ((err = lift(fs, name, node, true, (uint64_t) attr.size)) < 0)
            return err;
        if (node->data != NULL && node->data->mount->fs->fsetattr != NULL)
            return node->data->mount->fs->fsetattr(node->data, attr);
    } else {
        err = lift(fs, name, node, false, 0);
    }
    if (err == 0)
        err = upper_place(fs, name, node, path);
    if (err == 0) {
        err = UPPER(fs, setattr, path, attr);
        if (node->upper)
            node->known = false;
        return err;
    }
    // Only descriptors are left of it.
    if (err != _ENOENT || !name->gone)
        return err;
    if (!node->known && node->data != NULL && node->grown)
        return node->data->mount->fs->fsetattr != NULL ? node->data->mount->fs->fsetattr(node->data, attr) : _EPERM;
    if (attr.type == attr_uid)
        node->stat.uid = attr.uid;
    else if (attr.type == attr_gid)
        node->stat.gid = attr.gid;
    else
        node->stat.mode = (node->stat.mode & S_IFMT) | (attr.mode & 07777);
    return 0;
}

static int overlay_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (is_readonly(mount))
        return _EROFS;
    struct overlay *fs = of(mount);
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL)
        err = change(fs, name, name->node, attr);
    leave(fs);
    return err;
}

static int overlay_fsetattr(struct fd *fd, struct attr attr) {
    struct open *open = fd->fs_data;
    if (is_readonly(fd->mount))
        return _EROFS;
    if (attr.type == attr_size && !open->writes)
        return _EINVAL;
    struct overlay *fs = of(fd->mount);
    enter(fs);
    int err = change(fs, open->name, open->node, attr);
    leave(fs);
    return err;
}

static int overlay_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    if (is_readonly(mount))
        return _EROFS;
    struct overlay *fs = of(mount);
    char place[MAX_PATH];
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && (err = lift(fs, name, name->node, false, 0)) == 0 && (err = upper_place(fs, name, name->node, place)) == 0) {
        err = UPPER(fs, utime, place, atime, mtime);
        name->node->known = false;
    }
    leave(fs);
    return err;
}

static int overlay_futime(struct fd *fd, struct timespec atime, struct timespec mtime) {
    struct open *open = fd->fs_data;
    if (is_readonly(fd->mount))
        return _EROFS;
    struct overlay *fs = of(fd->mount);
    char place[MAX_PATH];
    enter(fs);
    int err = lift(fs, open->name, open->node, false, 0);
    if (err == 0)
        err = upper_place(fs, open->name, open->node, place);
    if (err == 0) {
        err = UPPER(fs, utime, place, atime, mtime);
        open->node->known = false;
    } else if (err == _ENOENT && open->name->gone) {
        // Only descriptors are left of it.
        struct fd *data = open->node->data;
        err = data == NULL ? 0 : data->mount->fs->futime != NULL ? data->mount->fs->futime(data, atime, mtime) : _EPERM;
    }
    leave(fs);
    return err;
}

static void close_data(struct node *node) {
    if (node->data != NULL)
        fd_close(node->data);
    if (node->before != NULL)
        fd_close(node->before);
    node->data = node->before = NULL;
}

static struct fd *overlay_open(struct mount *mount, const char *path, int flags, int mode) {
    struct overlay *fs = of(mount);
    bool writes = flags & (O_WRONLY_ | O_RDWR_), cuts = flags & O_TRUNC_;
    int err = 0;
    struct open *open = calloc(1, sizeof(struct open));
    struct fd *fd = open != NULL ? fd_create(&overlay_fdops) : NULL;
    if (fd == NULL) {
        free(open);
        return ERR_PTR(_ENOMEM);
    }
    enter(fs);
    struct name *name, *parent;
    if (flags & O_CREAT_ && *path != '\0') {
        name = walk_child(fs, path, &parent, &err);
        if (name != NULL && name->node != NULL && flags & O_EXCL_)
            err = _EEXIST;
        else if (name != NULL && name->node == NULL) {
            err = is_readonly(mount) ? _EROFS : make(fs, name, S_IFREG | (mode & 07777), 0, NULL);
            cuts = false;
        }
    } else {
        name = walk(fs, path, NULL, &err);
    }
    struct node *node = err == 0 ? name->node : NULL;
    if (err == 0 && S_ISDIR(node->type) && writes)
        err = _EISDIR;
    if (err == 0 && S_ISREG(node->type)) {
        if (writes || cuts)
            err = is_readonly(mount) ? _EROFS : cuts ? change(fs, name, node, make_attr(size, 0)) : lift(fs, name, node, true, WHOLE);
        lock(&node->lock);
        if (err == 0)
            err = open_data(fs, name, node);
        unlock(&node->lock);
    }
    uint64_t ino = 0;
    if (err == 0) {
        name_ref(fs, name);
        node_ref(node);
        node->opens++;
        ino = node->ino;
        *open = (struct open) {.name = name, .node = node, .writes = writes, .reads = !(flags & O_WRONLY_)};
        fd->fs_data = open;
    } else if (node != NULL && node->opens == 0) {
        close_data(node);
    }
    leave(fs);
    if (err < 0) {
        free(open);
        fd_close(fd);
        return ERR_PTR(err);
    }
    // Here, not in generic_openat, which has inodes_lock while it asks for the attributes: a layer may take that one, too.
    fd->inode = inode_get(mount, ino);
    return fd;
}

static int overlay_close(struct fd *fd) {
    struct overlay *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    int proxy = atomic_load(&fd->flock_proxy);
    if (proxy != 0)
        close(proxy - 1); // its flock goes with it
    enter(fs);
    if (--node->opens == 0)
        close_data(node);
    node_unref(fs, node);
    name_unref(fs, open->name);
    leave(fs);
    snapshot_free(open->list);
    free(open);
    fd->fs_data = NULL;
    return 0;
}

static ssize_t overlay_readlink(struct mount *mount, const char *path, char *buf, size_t size) {
    struct overlay *fs = of(mount);
    char place[MAX_PATH];
    int err;
    ssize_t result = 0;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && !S_ISLNK(name->node->type))
        err = _EINVAL;
    if (err == 0) {
        struct node *node = name->node;
        int layer = first_low(fs, node);
        const struct layer *in = node->upper ? &fs->upper : &fs->lower[layer];
        if (node->upper)
            err = upper_place(fs, name, node, place);
        if (err == 0)
            result = in->mount->fs->readlink(in->mount, node->upper ? place : node->low[layer], buf, size);
    }
    leave(fs);
    return err < 0 ? err : result;
}

static int add(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev, const char *target) {
    struct overlay *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == _EBUSY || (name != NULL && name->node != NULL))
        err = _EEXIST;
    if (err == 0)
        err = make(fs, name, mode, dev, target);
    leave(fs);
    return err;
}

static int overlay_mkdir(struct mount *mount, const char *path, mode_t_ mode) { return add(mount, path, S_IFDIR | (mode & 07777), 0, NULL); }
static int overlay_symlink(struct mount *mount, const char *target, const char *link) { return add(mount, link, S_IFLNK | 0777, 0, target); }
static int overlay_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    if (S_ISCHR(mode) && dev == 0) // that is how the upper layer says that a file is gone
        return _EPERM;
    return add(mount, path, mode, S_ISCHR(mode) || S_ISBLK(mode) ? dev : 0, NULL);
}

static int overlay_link(struct mount *mount, const char *src, const char *dst) {
    struct overlay *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *from = walk(fs, src, NULL, &err), *parent, *to = err == 0 ? walk_child(fs, dst, &parent, &err) : NULL;
    if (err == 0 && to->node != NULL)
        err = _EEXIST;
    if (err == 0 && S_ISDIR(from->node->type))
        err = _EPERM;
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = from->node;
        char path[MAX_PATH], other[MAX_PATH];
        err = lift(fs, from, from->node, false, 0);
        if (err == 0)
            err = lift(fs, parent, parent->node, false, 0);
        if (err == 0)
            err = mix(fs, parent, node);
        if (err == 0)
            err = upper_place(fs, from, node, path);
        if (err == 0)
            err = upper_path(fs, to, other);
        if (err == 0 && to->white)
            err = UPPER(fs, unlink, other);
        if (err == 0)
            err = UPPER(fs, link, path, other);
        if (err == 0 && node->links > 0)
            err = count_links(fs, node, 1);
        err = finish(fs, err);
        if (err == 0) {
            node->known = false;
            node_ref(node);
            to->node = node;
            to->upper = true;
            to->white = false;
        } else {
            name_forget(fs, to);
        }
        stale(parent);
    }
    leave(fs);
    return err;
}

static int remove_name(struct mount *mount, const char *path, bool folder) {
    struct overlay *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == 0 && name->node == NULL)
        err = _ENOENT;
    if (err == 0 && S_ISDIR(name->node->type) != folder)
        err = folder ? _ENOTDIR : _EISDIR;
    if (err == 0 && folder)
        err = is_empty(fs, name);
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = name->node;
        err = prepare_loss(fs, name);
        if (err == 0)
            err = take_away(fs, name);
        if (err == 0 && node->links > 0)
            err = count_links(fs, node, -1);
        err = finish(fs, err);
        if (node->opens == 0 && node->upper)
            node->known = false; // its other names
        if (err == 0)
            name_forget(fs, name);
        stale(parent);
    }
    leave(fs);
    return err;
}

static int overlay_unlink(struct mount *mount, const char *path) { return remove_name(mount, path, false); }
static int overlay_rmdir(struct mount *mount, const char *path) { return remove_name(mount, path, true); }

static int move(struct overlay *fs, struct name *from, struct name *to) {
    struct node *node = from->node, *replaced = to->node;
    struct name *new = to->parent;
    bool is_folder = S_ISDIR(node->type);
    char src[MAX_PATH], dst[MAX_PATH];
    int err = 0;
    bool below = is_folder && is_below(fs, to, &err);
    // Only a mark can say where the rest of it is, or that the rest of the other one is not its.
    if (err == 0 && is_folder && !fs->marks && (below || first_low(fs, node) >= 0))
        return _EXDEV;
    if (err == 0)
        err = lift_name(fs, from);
    if (err == 0)
        err = lift(fs, new, new->node, false, 0);
    if (err == 0)
        err = mix(fs, new, node);
    if (err == 0 && replaced != NULL)
        err = prepare_loss(fs, to);
    if (err == 0)
        err = upper_path(fs, from, src);
    if (err == 0)
        err = upper_path(fs, to, dst);
    if (err == 0 && is_folder && !node->closed && (below || first_low(fs, node) >= 0)) {
        err = remember(fs, NULL, node);
        node->closed = true;
        if (err == 0)
            err = save_marks(fs, src, node);
    }
    // A folder replaces nothing but a folder with nothing in it.
    if (err == 0 && is_folder && to->white)
        err = UPPER(fs, unlink, dst);
    else if (err == 0 && is_folder && replaced != NULL && to->upper)
        err = remove_folder(fs, dst);
    if (err == 0)
        err = UPPER(fs, rename, src, dst);
    if (err == 0 && is_below(fs, from, &err))
        err = whiten(fs, src);
    if (err == 0 && replaced != NULL && replaced->links > 0)
        err = count_links(fs, replaced, -1);
    return err;
}

static int overlay_rename(struct mount *mount, const char *src, const char *dst) {
    struct overlay *fs = of(mount);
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
    bool is_folder = S_ISDIR(node->type);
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
        if (is_folder && !S_ISDIR(replaced->type))
            err = _ENOTDIR;
        else if (!is_folder && S_ISDIR(replaced->type))
            err = _EISDIR;
        else if (is_folder)
            err = is_empty(fs, to);
        if (err < 0)
            goto out;
    }
    char *text = strdup(to->text);
    if (text == NULL)
        err = _ENOMEM;
    if (err < 0 || (err = begin(fs)) < 0) {
        free(text);
        goto out;
    }
    err = finish(fs, move(fs, from, to));
    if (err < 0) {
        free(text);
        stale(old);
        stale(new);
        goto out;
    }
    if (replaced != NULL && replaced->opens == 0 && replaced->upper)
        replaced->known = false;
    unsigned length = to->length;
    name_ref(fs, new);
    name_forget(fs, to);
    name_hide(fs, from);
    free(from->text);
    from->text = text;
    from->length = length;
    from->parent = new;
    from->upper = true;
    name_unref(fs, old);
    name_show(fs, from);
    node->known = false;
    stale(old);
    stale(new);
out:
    leave(fs);
    return err;
}

static int overlay_getpath(struct fd *fd, char *buf) {
    struct overlay *fs = of(fd->mount);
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

static int overlay_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct overlay *fs = of(mount);
    struct mount *in = fs->writes ? fs->upper.mount : fs->lower[0].mount;
    return in->fs->statfs != NULL ? in->fs->statfs(in, stat) : 0;
}

static int overlay_flock(struct fd *fd, int operation) {
    return realfs_flock_as(fd, of(fd->mount)->dev, ((struct open *) fd->fs_data)->node->ino, operation);
}

// ==== Descriptor operations ====

// The layer's descriptor, to be closed. It stays when the file is copied up meanwhile.
static struct fd *data_of(struct node *node) {
    lock(&node->lock);
    struct fd *data = node->data != NULL ? fd_retain(node->data) : NULL;
    unlock(&node->lock);
    return data;
}

static ssize_t overlay_read(struct fd *fd, void *buf, size_t size) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(node->type) || node->data == NULL)
        return S_ISDIR(node->type) ? _EISDIR : _EINVAL;
    lock(&node->lock);
    ssize_t n = read_part(node->data, buf, size, fd->offset);
    if (n > 0)
        fd->offset += (uint64_t) n;
    unlock(&node->lock);
    return n;
}

static ssize_t overlay_pread(struct fd *fd, void *buf, size_t size, off_t at) {
    struct open *open = fd->fs_data;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(open->node->type))
        return _EISDIR;
    struct fd *data = data_of(open->node);
    if (data == NULL)
        return _EINVAL;
    ssize_t n = read_part(data, buf, size, (uint64_t) at);
    fd_close(data);
    return n;
}

static uint64_t size_of(struct node *node) {
    struct statbuf stat;
    if (node->data == NULL || node->data->mount->fs->fstat(node->data, &stat) < 0)
        return 0;
    return stat.size;
}

// - at: NULL: where the descriptor is. One that appends writes at the end, also when told where (as Linux does).
static ssize_t write_at(struct fd *fd, const void *buf, size_t size, const off_t *at) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->writes || node->data == NULL)
        return _EBADF;
    if (size == 0)
        return 0;
    lock(&node->lock);
    uint64_t offset = fd->flags & O_APPEND_ ? size_of(node) : at != NULL ? (uint64_t) *at : fd->offset;
    ssize_t n = write_part(node->data, buf, size, offset);
    if (n > 0 && at == NULL)
        fd->offset = offset + (uint64_t) n;
    unlock(&node->lock);
    return n;
}

static ssize_t overlay_write(struct fd *fd, const void *buf, size_t size) { return write_at(fd, buf, size, NULL); }
static ssize_t overlay_pwrite(struct fd *fd, const void *buf, size_t size, off_t at) { return write_at(fd, buf, size, &at); }

static void overlay_seekdir(struct fd *fd, unsigned long to) {
    struct open *open = fd->fs_data;
    if (to == 0) { // read anew
        snapshot_free(open->list);
        open->list = NULL;
    }
    fd->offset = to;
}

static off_t_ overlay_lseek(struct fd *fd, off_t_ off, int whence) {
    struct node *node = ((struct open *) fd->fs_data)->node;
    if (S_ISDIR(node->type)) {
        if (whence != LSEEK_SET || off < 0)
            return whence == LSEEK_CUR && off == 0 ? (off_t_) fd->offset : _EINVAL;
        overlay_seekdir(fd, (unsigned long) off);
        return off;
    }
    if (whence == LSEEK_SET && off < 0)
        return _EINVAL;
    lock(&node->lock);
    int err = generic_seek(fd, off, whence, whence == LSEEK_END ? size_of(node) : 0);
    off_t_ result = err < 0 ? err : (off_t_) fd->offset;
    unlock(&node->lock);
    return result;
}

static int overlay_readdir(struct fd *fd, struct dir_entry *entry) {
    struct overlay *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    if (!S_ISDIR(open->node->type))
        return _ENOTDIR;
    if (open->list == NULL) {
        int err;
        enter(fs);
        open->list = list_folder(fs, open->name, &err);
        leave(fs);
        if (open->list == NULL)
            return err;
    }
    uint64_t at = fd->offset;
    if (at < 2) {
        enter(fs);
        struct name *parent = open->name->parent;
        entry->inode = at == 0 || parent == NULL || parent->node == NULL ? open->node->ino : parent->node->ino;
        leave(fs);
        entry->type = type_of(S_IFDIR);
        strcpy(entry->name, at == 0 ? "." : "..");
    } else if (at - 2 < open->list->count) {
        const struct entry *of = &open->list->entries[at - 2];
        entry->inode = of->ino;
        entry->type = of->type;
        snprintf(entry->name, sizeof(entry->name), "%s", of->text);
    } else {
        return 0;
    }
    fd->offset++;
    return 1;
}

static unsigned long overlay_telldir(struct fd *fd) { return fd->offset; }

static int overlay_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct open *open = fd->fs_data;
    if (!S_ISREG(open->node->type))
        return _ENODEV;
    if (!open->reads || (flags & MMAP_SHARED && prot & P_WRITE && !open->writes))
        return _EACCES;
    // Whoever has it mapped has `fd`, which keeps the layer's descriptor.
    struct fd *data = data_of(open->node);
    if (data == NULL)
        return _ENODEV;
    int err = data->ops->mmap != NULL ? data->ops->mmap(data, mem, start, pages, offset, prot, flags) : _ENODEV;
    fd_close(data);
    return err;
}

static int overlay_poll(struct fd *UNUSED(fd)) { return POLLIN | POLLOUT; }

static ssize_t overlay_ioctl_size(int cmd) { return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1; }

static int overlay_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    struct node *node = ((struct open *) fd->fs_data)->node;
    lock(&node->lock);
    uint64_t size = size_of(node);
    *(dword_t *) arg = size > fd->offset ? (dword_t) (size - fd->offset) : 0;
    unlock(&node->lock);
    return 0;
}

static int overlay_fsync(struct fd *fd) {
    struct fd *data = data_of(((struct open *) fd->fs_data)->node);
    if (data == NULL)
        return 0;
    int err = data->ops->fsync != NULL ? data->ops->fsync(data) : 0;
    fd_close(data);
    return err;
}

// ==== Mounting ====

// Takes "key=" out of the options, without the backslashes; NULL: it is not there.
static char *option(const char *info, const char *key) {
    size_t length = strlen(key);
    while (strncmp(info, key, length) != 0 || info[length] != '=') {
        for (; *info != '\0' && *info != ','; info++)
            info += *info == '\\' && info[1] != '\0';
        if (*info++ == '\0')
            return NULL;
    }
    info += length + 1;
    char *value = malloc(strlen(info) + 1), *out = value;
    if (value == NULL)
        return NULL;
    // But of the lower ones, which are split first.
    bool several = strcmp(key, "lowerdir") == 0;
    for (; *info != '\0' && *info != ','; *out++ = *info++) {
        if (*info != '\\' || info[1] == '\0')
            continue;
        if (several)
            *out++ = *info;
        info++;
    }
    *out = '\0';
    return value;
}

static int layer_find(struct layer *layer, const char *path, bool writes) {
    char found[MAX_PATH];
    struct statbuf stat;
    int err = path_normalize(AT_PWD, path, found, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    bool readonly;
    layer->mount = find_mount_to_write(found, &readonly);
    if ((err = layer_stat(layer, found, &stat)) == 0 && !S_ISDIR(stat.mode))
        err = _ENOTDIR;
    // Whoever is root only in a user namespace may have it do no more than itself could.
    if (err == 0)
        err = access_check(&stat, writes ? AC_R | AC_W | AC_X : AC_R | AC_X);
    if (err == 0 && writes && readonly)
        err = _EINVAL;
    if (err == 0 && (layer->root = strdup(found)) == NULL)
        err = _ENOMEM;
    if (err < 0) {
        mount_release(layer->mount);
        layer->mount = NULL;
    }
    return err;
}

// - locked: the caller has mounts_lock
static void layer_drop(struct layer *layer, bool locked) {
    if (layer->mount != NULL && locked)
        mount_release_locked(layer->mount);
    else if (layer->mount != NULL)
        mount_release(layer->mount);
    free(layer->root);
}

static void discard(struct overlay *fs, bool locked) {
    for (unsigned i = 0; i < fs->lowers; i++)
        layer_drop(&fs->lower[i], locked);
    layer_drop(&fs->upper, locked);
    layer_drop(&fs->work, locked);
    free(fs->lower);
    free(fs->undo);
    free(fs);
}

static int find_lowers(struct overlay *fs, char *paths) {
    if ((fs->lower = calloc(MAX_LOWER, sizeof(struct layer))) == NULL)
        return _ENOMEM;
    for (char *p = paths, *from = paths, *out = paths; ; p++) {
        bool last = *p == '\0';
        if (last || *p == ':') {
            *out = '\0';
            if (fs->lowers == MAX_LOWER)
                return _EINVAL;
            int err = layer_find(&fs->lower[fs->lowers], from, false);
            if (err < 0) {
                printk("overlay: %s: %d\n", from, err);
                return err;
            }
            fs->lowers++;
            from = out = p + 1;
            if (last)
                return 0;
            continue;
        }
        if (*p == '\\' && p[1] != '\0')
            p++;
        *out++ = *p;
    }
}

// Whether the upper layer can do what is asked of it.
static int prepare(struct overlay *fs) {
    char path[MAX_PATH];
    struct statbuf stat;
    if (fs->upper.mount != fs->work.mount) {
        printk("overlay: upperdir and workdir are to be on one file system\n");
        return _EINVAL;
    }
    int err = join(path, fs->work.root, "new", 3);
    if (err < 0)
        return err;
    UPPER(fs, unlink, path);
    remove_folder(fs, path);
    err = whiten(fs, path);
    if (err == 0)
        err = layer_stat(&fs->upper, path, &stat);
    if (err < 0 || !is_white(&stat)) {
        printk("overlay: the file system of upperdir keeps no devices\n");
        return err < 0 ? err : _EINVAL;
    }
    const struct fs_ops *ops = fs->upper.mount->fs;
    fs->marks = ops->getxattr != NULL && ops->setxattr != NULL && ops->setxattr(fs->upper.mount, path, MARKS, "i1", 3) == 0;
    UPPER(fs, unlink, path);
    if (fs->marks) {
        err = join(path, fs->work.root, "index", 5);
        if (err == 0)
            err = UPPER(fs, mkdir, path, 0700);
        if (err == _EEXIST)
            err = 0;
    }
    return err;
}

static int overlay_mount(struct mount *mount) {
    struct overlay *fs = calloc(1, sizeof(struct overlay));
    if (fs == NULL)
        return _ENOMEM;
    lock_init(&fs->lock);
    list_init(&fs->idle);
    fs->dev = mount_new_dev();
    char *lower = option(mount->info, "lowerdir"), *upper = option(mount->info, "upperdir"), *work = option(mount->info, "workdir");
    int err = lower == NULL || (upper == NULL) != (work == NULL) ? _EINVAL : 0;
    if (err == 0)
        err = find_lowers(fs, lower);
    if (err == 0 && upper != NULL) {
        err = layer_find(&fs->upper, upper, true);
        if (err == 0)
            err = layer_find(&fs->work, work, true);
        if (err == 0)
            err = prepare(fs);
        fs->writes = true;
    } else {
        mount->flags |= MS_READONLY_;
    }
    free(lower);
    free(upper);
    free(work);
    struct node *root = NULL;
    struct statbuf stat;
    if (err == 0)
        err = layer_stat(fs->writes ? &fs->upper : &fs->lower[0], fs->writes ? fs->upper.root : fs->lower[0].root, &stat);
    if (err == 0 && fs->writes)
        root = node_upper(fs, NULL, "", 0, fs->upper.root, &stat, &err);
    else if (err == 0 && (root = node_new(fs, LOWER_INO(0, stat.inode), stat.mode)) != NULL) {
        root->stat = stat;
        root->known = true;
        node_keep(fs, root);
    }
    for (unsigned i = 0; root != NULL && i < fs->lowers; i++) {
        if ((root->low[i] = strdup(fs->lower[i].root)) == NULL)
            err = _ENOMEM;
    }
    if (err == 0 && (root == NULL || (fs->root = name_new(fs, NULL, "", 0, root)) == NULL))
        err = _ENOMEM;
    if (err < 0) {
        if (root != NULL)
            node_free(fs, root);
        discard(fs, false);
        return err;
    }
    fs->root->upper = fs->writes;
    name_ref(fs, fs->root);
    mount->data = fs;
    return 0;
}

static int overlay_umount(struct mount *mount) {
    struct overlay *fs = of(mount);
    // Leaves go first, then what was above them.
    while (fs->idle_count > 0)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    fs->root->gone = true;
    name_hide(fs, fs->root);
    name_unref(fs, fs->root);
    discard(fs, true);
    mount->data = NULL;
    return 0;
}

const struct fs_ops overlay = {
    .name = "overlay", .magic = 0x794c7630, .anybody = true,
    .mount = overlay_mount,
    .umount = overlay_umount,
    .statfs = overlay_statfs,

    .open = overlay_open,
    .readlink = overlay_readlink,
    .link = overlay_link,
    .unlink = overlay_unlink,
    .rmdir = overlay_rmdir,
    .rename = overlay_rename,
    .symlink = overlay_symlink,
    .mknod = overlay_mknod,
    .mkdir = overlay_mkdir,

    .close = overlay_close,
    .stat = overlay_stat,
    .fstat = overlay_fstat,
    .setattr = overlay_setattr,
    .fsetattr = overlay_fsetattr,
    .utime = overlay_utime,
    .futime = overlay_futime,
    .getpath = overlay_getpath,
    .flock = overlay_flock,
};

static const struct fd_ops overlay_fdops = {
    .read = overlay_read,
    .write = overlay_write,
    .pread = overlay_pread,
    .pwrite = overlay_pwrite,
    .lseek = overlay_lseek,
    .readdir = overlay_readdir,
    .telldir = overlay_telldir,
    .seekdir = overlay_seekdir,
    .mmap = overlay_mmap,
    .poll = overlay_poll,
    .ioctl_size = overlay_ioctl_size,
    .ioctl = overlay_ioctl,
    .fsync = overlay_fsync,
};
