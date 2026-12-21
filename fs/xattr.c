// Extended attributes kept by the kernel, by (mount, inode). See fs/xattr.h.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "fs/xattr.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "util/sync.h"

// All attributes together stay under this, so a guest program cannot grow
// the host process without bound.
#define XATTR_TOTAL_MAX (16 << 20)
#define XATTR_BUCKETS 256

struct xattr_entry {
    struct xattr_entry *next;
    char *name;
    void *value;
    size_t size;
};

struct xattr_inode {
    struct xattr_inode *next;
    // The mount's id (never reused while iSH runs) and its fs, rather than
    // the pointer, which a later mount may get again.
    int mount_id;
    const struct fs_ops *fs;
    qword_t inode;
    struct xattr_entry *entries;
};

static lock_t xattr_lock = LOCK_INITIALIZER;
static struct xattr_inode *xattr_table[XATTR_BUCKETS];
static size_t xattr_total;
static atomic_uint xattr_inode_count;

static unsigned bucket_of(int mount_id, qword_t inode) {
    qword_t h = inode * 0x9E3779B97F4A7C15ull ^ (qword_t) (unsigned) mount_id;
    return (unsigned) (h >> 56) % XATTR_BUCKETS;
}

// Caller holds xattr_lock.
static struct xattr_inode **find_inode(struct mount *mount, qword_t inode) {
    struct xattr_inode **p = &xattr_table[bucket_of(mount->id, inode)];
    for (; *p != NULL; p = &(*p)->next) {
        if ((*p)->inode == inode && (*p)->mount_id == mount->id && (*p)->fs == mount->fs)
            return p;
    }
    return p;
}

static struct xattr_entry **find_entry(struct xattr_inode *xi, const char *name) {
    struct xattr_entry **p = &xi->entries;
    for (; *p != NULL; p = &(*p)->next) {
        if (strcmp((*p)->name, name) == 0)
            return p;
    }
    return p;
}

static size_t entry_cost(const char *name, size_t size) {
    return strlen(name) + 1 + size + sizeof(struct xattr_entry);
}

static void free_entry(struct xattr_entry *e) {
    xattr_total -= entry_cost(e->name, e->size);
    free(e->name);
    free(e->value);
    free(e);
}

// Unlinks and frees an inode that has no attributes left.
static void drop_inode_if_empty(struct xattr_inode **slot) {
    struct xattr_inode *xi = *slot;
    if (xi == NULL || xi->entries != NULL)
        return;
    *slot = xi->next;
    free(xi);
    xattr_inode_count--;
}

int xattr_store_set(struct mount *mount, qword_t inode, const char *name,
        const void *value, size_t size, int flags) {
    lock(&xattr_lock);
    int err = 0;
    struct xattr_inode **slot = find_inode(mount, inode);
    struct xattr_entry **ep = *slot ? find_entry(*slot, name) : NULL;
    struct xattr_entry *existing = ep ? *ep : NULL;
    if ((flags & XATTR_CREATE_) && existing != NULL) {
        err = _EEXIST;
        goto out;
    }
    if ((flags & XATTR_REPLACE_) && existing == NULL) {
        err = _ENODATA;
        goto out;
    }
    size_t old_cost = existing ? entry_cost(existing->name, existing->size) : 0;
    if (xattr_total - old_cost + entry_cost(name, size) > XATTR_TOTAL_MAX) {
        err = _ENOSPC;
        goto out;
    }
    void *copy = malloc(size ? size : 1);
    if (copy == NULL) {
        err = _ENOMEM;
        goto out;
    }
    if (size)
        memcpy(copy, value, size);
    if (existing != NULL) {
        xattr_total -= old_cost;
        free(existing->value);
        existing->value = copy;
        existing->size = size;
        xattr_total += entry_cost(existing->name, size);
        goto out;
    }
    if (*slot == NULL) {
        struct xattr_inode *xi = calloc(1, sizeof(*xi));
        if (xi == NULL) {
            free(copy);
            err = _ENOMEM;
            goto out;
        }
        xi->mount_id = mount->id;
        xi->fs = mount->fs;
        xi->inode = inode;
        *slot = xi;
        xattr_inode_count++;
    }
    struct xattr_entry *e = calloc(1, sizeof(*e));
    char *name_copy = strdup(name);
    if (e == NULL || name_copy == NULL) {
        free(e);
        free(name_copy);
        free(copy);
        drop_inode_if_empty(slot);
        err = _ENOMEM;
        goto out;
    }
    e->name = name_copy;
    e->value = copy;
    e->size = size;
    // Appended, so listxattr answers in the order the names were set.
    *find_entry(*slot, name) = e;
    xattr_total += entry_cost(name, size);
out:
    unlock(&xattr_lock);
    return err;
}

ssize_t xattr_store_get(struct mount *mount, qword_t inode, const char *name,
        void *value, size_t size) {
    lock(&xattr_lock);
    ssize_t res = _ENODATA;
    struct xattr_inode *xi = *find_inode(mount, inode);
    struct xattr_entry *e = xi ? *find_entry(xi, name) : NULL;
    if (e != NULL) {
        if (size == 0) {
            res = e->size;
        } else if (size < e->size) {
            res = _ERANGE;
        } else {
            memcpy(value, e->value, e->size);
            res = e->size;
        }
    }
    unlock(&xattr_lock);
    return res;
}

ssize_t xattr_store_list(struct mount *mount, qword_t inode, char *list, size_t size,
        bool (*visible)(const char *name)) {
    lock(&xattr_lock);
    size_t len = 0;
    ssize_t res = 0;
    struct xattr_inode *xi = *find_inode(mount, inode);
    for (struct xattr_entry *e = xi ? xi->entries : NULL; e != NULL; e = e->next) {
        if (visible != NULL && !visible(e->name))
            continue;
        size_t n = strlen(e->name) + 1;
        if (size != 0) {
            if (len + n > size) {
                res = _ERANGE;
                goto out;
            }
            memcpy(list + len, e->name, n);
        }
        len += n;
    }
    res = len;
out:
    unlock(&xattr_lock);
    return res;
}

int xattr_store_remove(struct mount *mount, qword_t inode, const char *name) {
    lock(&xattr_lock);
    int err = _ENODATA;
    struct xattr_inode **slot = find_inode(mount, inode);
    if (*slot != NULL) {
        struct xattr_entry **ep = find_entry(*slot, name);
        if (*ep != NULL) {
            struct xattr_entry *e = *ep;
            *ep = e->next;
            free_entry(e);
            drop_inode_if_empty(slot);
            err = 0;
        }
    }
    unlock(&xattr_lock);
    return err;
}

void xattr_store_forget(struct mount *mount, qword_t inode) {
    lock(&xattr_lock);
    struct xattr_inode **slot = find_inode(mount, inode);
    struct xattr_inode *xi = *slot;
    if (xi != NULL) {
        while (xi->entries != NULL) {
            struct xattr_entry *e = xi->entries;
            xi->entries = e->next;
            free_entry(e);
        }
        drop_inode_if_empty(slot);
    }
    unlock(&xattr_lock);
}

bool xattr_store_in_use(void) {
    return atomic_load_explicit(&xattr_inode_count, memory_order_relaxed) != 0;
}
