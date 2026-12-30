#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/clone.h"
#include "kernel/fs.h"
#include "kernel/mm.h"
#include "kernel/ns.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/netfs.h"
#include "kernel/cgroup.h"

#define MAX_FILESYSTEMS 16
static const struct fs_ops *filesystems[MAX_FILESYSTEMS] = {
    &realfs,
    &procfs,
    &sysfs,
    &devptsfs,
    &tmpfs,
    &cgroupfs,
    &erofs,
    &dbfs,
    &overlay,
    // [T-netfs-host-call] Registered always, used only when the host mounts one.
    &netfs,
};

// Far from what Linux as the host counts from 0 for its own file systems of
// this kind, which programs see through realfs.
dev_t_ mount_new_dev(void) {
    static _Atomic int number = 0x10000;
    return dev_make(0, number++);
}

void fs_register(const struct fs_ops *fs) {
    for (unsigned i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i] == NULL) {
            filesystems[i] = fs;
            return;
        }
    }
    assert(!"reached filesystem limit");
}

// Every place, of all namespaces and also those that were taken away while a
// file was open in them.
static struct list places = LIST_INITIALIZER(places);

static struct mnt_ns first_mnt = {
    .ns = {.refcount = 1, .number = 4026531841u, .type = &mnt_ns_type},
    .mounts = LIST_INITIALIZER(first_mnt.mounts),
};

struct mnt_ns *mounts_here(void) {
    return (struct mnt_ns *) ns_current(NS_MNT);
}

// ==== Finding ====

// The length of what of path is point, if it is in it, or -1.
static ssize_t path_under(const char *path, const char *point) {
    size_t n = strlen(point);
    return strncmp(path, point, n) == 0 && (path[n] == '/' || path[n] == '\0') ? (ssize_t) n : -1;
}

// With mounts_lock. Where path is, by the paths of ns.
static struct vfsmount *place_at(struct mnt_ns *ns, const char *path) {
    struct vfsmount *place;
    // The longest come first.
    list_for_each_entry(&ns->mounts, place, mounts) {
        size_t n = place->point_len;
        if (strncmp(path, place->point, n) == 0 && (path[n] == '/' || path[n] == '\0') && !place->covered)
            return place;
    }
    return NULL;
}

// A place that a path of the caller's does not lead to, because it is another
// namespace's, was taken away or has something mounted over it, but that a file
// of the caller's is in: "/\1N/..." is from place N on.
static struct vfsmount *place_numbered(const char *path, size_t *len) {
    if (path[0] != '/' || path[1] != '\1')
        return NULL;
    char *end;
    int id = (int) strtol(path + 2, &end, 10);
    struct vfsmount *place;
    list_for_each_entry(&places, place, all) {
        if (place->id == id) {
            *len = end - path;
            return place;
        }
    }
    return NULL;
}

// With mounts_lock. Makes of path the path in the file system.
static struct vfsmount *place_find(char *path) {
    size_t len;
    struct vfsmount *place = place_numbered(path, &len);
    if (place != NULL && place->ns != NULL && !place->covered) {
        // others are mounted in it
        char full[MAX_PATH];
        if (snprintf(full, sizeof(full), "%s%s", place->point, path + len) < (int) sizeof(full)) {
            struct vfsmount *inner = place_at(place->ns, full);
            if (inner != place) {
                strcpy(path, full);
                len = strlen(inner->point);
                place = inner;
            }
        }
    } else if (place == NULL) {
        place = place_at(mounts_here(), path);
        assert(place != NULL);  // this would mean there's no root FS mounted
        len = strlen(place->point);
    }
    size_t rest = strlen(path + len), root = strlen(place->root);
    if (root + rest >= MAX_PATH) {
        // There is no such name; the file system says so.
        memset(path + 1, 'x', MAX_PATH - 2);
        path[0] = '/';
        path[MAX_PATH - 1] = '\0';
        return place;
    }
    memmove(path + root, path + len, rest + 1);
    memcpy(path, place->root, root);
    return place;
}

struct mount *find_mount_and_place(char *path, struct vfsmount **place_out) {
    assert(path_is_normalized(path));
    lock(&mounts_lock);
    struct vfsmount *place = place_find(path);
    struct mount *mount = place->mount;
    mount->refcount++;
    if (place_out != NULL) {
        place->refcount++;
        *place_out = place;
    }
    unlock(&mounts_lock);
    return mount;
}

struct mount *find_mount_and_trim_path(char *path) {
    return find_mount_and_place(path, NULL);
}

struct mount *mount_find(char *path) {
    char trimmed[MAX_PATH];
    strcpy(trimmed, path);
    return find_mount_and_place(trimmed, NULL);
}

struct mount *find_mount_to_write(char *path, bool *readonly) {
    struct vfsmount *place;
    struct mount *mount = find_mount_and_place(path, &place);
    *readonly = vfsmount_readonly(place);
    vfsmount_release(place);
    return mount;
}

bool vfsmount_readonly(struct vfsmount *place) {
    return place != NULL && (place->flags | place->mount->flags) & MS_READONLY_;
}

int vfsmount_getpath(struct vfsmount *place, char *path) {
    lock(&mounts_lock);
    char number[16];
    const char *point = place->point;
    if (place->ns != mounts_here() || place->covered) {
        snprintf(number, sizeof(number), "/\1%d", place->id);
        point = number;
    }
    ssize_t root = path_under(path, place->root);
    size_t len = strlen(point);
    int err = 0;
    if (root < 0) {
        err = _ENOENT;      // it was moved out of what is seen here
    } else if (strlen(path + root) + len >= MAX_PATH) {
        err = _ENAMETOOLONG;
    } else {
        memmove(path + len, path + root, strlen(path + root) + 1);
        memcpy(path, point, len);
    }
    unlock(&mounts_lock);
    return err;
}

bool contains_mount_point(const char *path) {
    bool contains = false;
    lock(&mounts_lock);
    struct vfsmount *place;
    list_for_each_entry(&mounts_here()->mounts, place, mounts) {
        if (path_under(place->point, path) >= 0)
            contains = true;
    }
    unlock(&mounts_lock);
    return contains;
}

// ==== Coming and going ====

static void mount_destroy(struct mount *mount) {
    if (mount->fs->umount)
        mount->fs->umount(mount);
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free(mount);
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    mount_release_locked(mount);
    unlock(&mounts_lock);
}

// The same for who has mounts_lock: a file system on top of it goes.
void mount_release_locked(struct mount *mount) {
    if (--mount->refcount == 0 && mount->gone)
        mount_destroy(mount);
}

// With mounts_lock: it is in no namespace any more, and no file is open in it.
static void place_destroy(struct vfsmount *place) {
    struct mount *mount = place->mount;
    list_remove(&place->all);
    free(place->point);
    free(place->root);
    free(place);
    if (--mount->places == 0) {
        mount->gone = true;
        if (mount->refcount == 0)
            mount_destroy(mount);
    }
}

struct vfsmount *vfsmount_retain(struct vfsmount *place) {
    lock(&mounts_lock);
    place->refcount++;
    unlock(&mounts_lock);
    return place;
}

void vfsmount_release(struct vfsmount *place) {
    lock(&mounts_lock);
    if (--place->refcount == 0 && place->ns == NULL)
        place_destroy(place);
    unlock(&mounts_lock);
}

static struct vfsmount *place_new(struct mount *mount, const char *root, const char *point, int flags) {
    static int next_id = 21;
    struct vfsmount *place = calloc(1, sizeof(*place));
    if (place == NULL)
        return NULL;
    place->point = strdup(point);
    place->root = strdup(root);
    if (place->point == NULL || place->root == NULL) {
        free(place->point);
        free(place->root);
        free(place);
        return NULL;
    }
    place->point_len = strlen(point);
    place->mount = mount;
    place->flags = flags;
    place->id = next_id++;
    list_add_tail(&places, &place->all);
    mount->places++;
    return place;
}

// Where a path ends when every place is entered on the way to it.
static struct vfsmount *place_walk(struct mnt_ns *ns, const char *path) {
    struct vfsmount *at = NULL, *place, *next;
    do {
        next = NULL;
        list_for_each_entry(&ns->mounts, place, mounts) {
            if (place->parent == at && path_under(path, place->point) >= 0 &&
                    (next == NULL || strlen(place->point) < strlen(next->point)))
                next = place;
        }
        if (next != NULL)
            at = next;
    } while (next != NULL);
    return at;
}

// After any change: which can be reached by their path.
static void mounts_changed(struct mnt_ns *ns) {
    struct vfsmount *place;
    list_for_each_entry(&ns->mounts, place, mounts)
        place->covered = place_walk(ns, place->point) != place;
    path_cache_invalidate();
}

// The longest first, and of those at one point the newest.
static void place_list(struct mnt_ns *ns, struct vfsmount *place) {
    struct vfsmount *other;
    list_for_each_entry(&ns->mounts, other, mounts) {
        if (strlen(other->point) <= strlen(place->point))
            break;
    }
    list_add_before(&other->mounts, &place->mounts);
    place->ns = ns;
}

static void place_link(struct mnt_ns *ns, struct vfsmount *place) {
    place->parent = place_at(ns, place->point);
    place_list(ns, place);
    mounts_changed(ns);
}

struct mount *mount_make(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    return mount_make_of(fs, -1, source, point, info, flags);
}
struct mount *mount_make_of(const struct fs_ops *fs, int folder, const char *source, const char *point, const char *info, int flags) {
    struct mount *mount = calloc(1, sizeof(struct mount));
    if (mount == NULL)
        return ERR_PTR(_ENOMEM);
    mount->point = strdup(point);
    mount->source = strdup(source);
    mount->info = strdup(info);
    mount->flags = flags;
    mount->fs = fs;
    mount->root_fd = folder;
    mount->by_folder = folder >= 0;
    static _Atomic int next_id = 1;
    mount->id = next_id++;
    if (fs->mount) {
        int err = fs->mount(mount);
        if (err < 0) {
            free((void *) mount->point);
            free((void *) mount->source);
            free((void *) mount->info);
            free(mount);
            return ERR_PTR(err);
        }
    }
    return mount;
}

int mount_add(struct mount *mount) {
    struct vfsmount *place = place_new(mount, "", mount->point, mount->flags);
    if (place == NULL) {
        mount_destroy(mount);
        return _ENOMEM;
    }
    // Of the whole file system there is only this; the rest is the place's.
    mount->flags &= MS_READONLY_;
    place_link(mounts_here(), place);
    return 0;
}

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    struct mount *mount = mount_make(fs, source, point, info, flags);
    return IS_ERR(mount) ? PTR_ERR(mount) : mount_add(mount);
}

// With what is mounted in it. A file that is open keeps its place.
static void place_detach(struct mnt_ns *ns, struct vfsmount *place) {
    struct vfsmount *inner;
again:
    list_for_each_entry(&ns->mounts, inner, mounts) {
        if (inner->parent == place) {
            place_detach(ns, inner);
            goto again;
        }
    }
    list_remove(&place->mounts);
    place->ns = NULL;
    place->parent = NULL;
    place->covered = false;
    if (place->refcount == 0)
        place_destroy(place);
}

static int place_remove(struct vfsmount *place) {
    struct mnt_ns *ns = place->ns;
    struct vfsmount *other;
    list_for_each_entry(&ns->mounts, other, mounts) {
        if (other->parent == place)
            return _EBUSY;
    }
    for (int again = 0; place->refcount != 0 || (place->mount->places == 1 && place->mount->refcount != 0); again++) {
        if (again == 1)
            return _EBUSY;
        // A process that is gone may have had files of it mapped.
        place->refcount++;
        unlock(&mounts_lock);
        mm_wait_destroyed();
        lock(&mounts_lock);
        place->refcount--;
        if (place->ns != ns) {  // somebody else was faster
            if (place->ns == NULL && place->refcount == 0)
                place_destroy(place);
            return _EINVAL;
        }
    }
    place_detach(ns, place);
    mounts_changed(ns);
    return 0;
}

int do_umount(const char *point) {
    struct vfsmount *place = place_at(mounts_here(), point);
    return place == NULL || strcmp(place->point, point) != 0 ? _EINVAL : place_remove(place);
}

void umount_all(void) {
    // The newest first: one that is over others gives them back.
    for (struct list *item = places.prev, *next; item != &places; item = next) {
        next = item->prev;
        struct mount *mount = list_entry(item, struct vfsmount, all)->mount;
        if (!mount->gone && mount->fs->umount != NULL && mount->refcount == 0)
            mount->fs->umount(mount);
        mount->gone = true;
    }
}

// ==== Namespaces ====

static void mnt_ns_free(struct ns *old) {
    struct mnt_ns *ns = (struct mnt_ns *) old;
    lock(&mounts_lock);
    while (!list_empty(&ns->mounts))
        place_detach(ns, list_last_entry(&ns->mounts, struct vfsmount, mounts));
    path_cache_invalidate();
    unlock(&mounts_lock);
    free(ns);
}

static struct ns *mnt_ns_copy(struct ns *old_ns) {
    struct mnt_ns *old = (struct mnt_ns *) old_ns, *new = calloc(1, sizeof(*new));
    if (new == NULL)
        return NULL;
    ns_init(&new->ns, &mnt_ns_type);
    list_init(&new->mounts);
    lock(&mounts_lock);
    struct vfsmount *place, *copy;
    list_for_each_entry(&old->mounts, place, mounts) {
        copy = place->copy = place_new(place->mount, place->root, place->point, place->flags);
        if (copy == NULL) {
            unlock(&mounts_lock);
            mnt_ns_free(&new->ns);
            return NULL;
        }
        copy->copy_of = place->id;
        copy->covered = place->covered;
        copy->locked = place->locked;
        copy->locked_flags = place->locked_flags;
        copy->ns = new;
        list_add_tail(&new->mounts, &copy->mounts);
    }
    list_for_each_entry(&old->mounts, place, mounts)
        if (place->parent != NULL)
            place->copy->parent = place->parent->copy;
    unlock(&mounts_lock);
    return &new->ns;
}
const struct ns_type mnt_ns_type = {"mnt", CLONE_NEWNS_, &first_mnt.ns, mnt_ns_copy, mnt_ns_free};

#define MS_LOCKABLE (MS_READONLY_ | MS_NOSUID_ | MS_NODEV_ | MS_NOEXEC_)
void mnt_ns_lock(struct mnt_ns *ns) {
    struct vfsmount *place;
    lock(&mounts_lock);
    list_for_each_entry(&ns->mounts, place, mounts) {
        place->locked = place->parent != NULL;
        place->locked_flags = place->flags & MS_LOCKABLE;
    }
    unlock(&mounts_lock);
}

void mounts_of(const struct fs_ops *fs, void (*each)(struct vfsmount *place, void *arg), void *arg) {
    struct vfsmount *place;
    lock(&mounts_lock);
    list_for_each_entry(&places, place, all)
        if (place->mount->fs == fs)
            each(place, arg);
    unlock(&mounts_lock);
}

// The same folder in the copy of its place. NULL: it is not there any more.
static struct fd *folder_in(struct mnt_ns *ns, struct fd *folder) {
    if (folder == NULL || folder->place == NULL)
        return NULL;
    char path[MAX_PATH];
    if (folder->mount->fs->getpath(folder, path) < 0)
        return NULL;
    struct vfsmount *place, *found = NULL;
    lock(&mounts_lock);
    list_for_each_entry(&ns->mounts, place, mounts)
        if (place->copy_of == folder->place->id)
            found = place;
    if (found != NULL)
        found->refcount++;
    unlock(&mounts_lock);
    if (found == NULL)
        return NULL;
    struct fd *copy = place_open(found, path, O_RDONLY_ | O_DIRECTORY_);
    vfsmount_release(found);
    return IS_ERR(copy) ? NULL : copy;
}

static void fs_info_put(struct fs_info *fs, struct fd *root, struct fd *pwd) {
    lock(&fs->lock);
    struct fd *old_root = fs->root, *old_pwd = fs->pwd;
    if (root != NULL)
        fs->root = root;
    if (pwd != NULL)
        fs->pwd = pwd;
    unlock(&fs->lock);
    if (root != NULL)
        fd_close(old_root);
    if (pwd != NULL)
        fd_close(old_pwd);
}

void fs_info_follow(struct fs_info *fs, struct mnt_ns *ns) {
    fs_info_put(fs, folder_in(ns, fs->root), folder_in(ns, fs->pwd));
}

int fs_info_enter(struct fs_info *fs, struct mnt_ns *ns) {
    lock(&mounts_lock);
    struct vfsmount *place = place_at(ns, "");
    place->refcount++;
    unlock(&mounts_lock);
    struct fd *root = place_open(place, place->root, O_RDONLY_ | O_DIRECTORY_);
    vfsmount_release(place);
    if (IS_ERR(root))
        return PTR_ERR(root);
    fs_info_put(fs, root, fd_retain(root));
    fs->chrooted = false;
    return 0;
}

// ==== The calls ====

// FIXME: this is shit
bool mount_param_flag(const char *info, const char *flag) {
    while (*info != '\0') {
        if (strncmp(info, flag, strlen(flag)) == 0)
            return true;
        info += strcspn(info, ",");
    }
    return false;
}

#define MS_FLAGS (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_)
#define MS_REMOUNT_ (1 << 5)
#define MS_BIND_ (1 << 12)
#define MS_MOVE_ (1 << 13)
#define MS_REC_ (1 << 14)
// Whether what is mounted in one namespace shows in another one: it never does.
#define MS_PROPAGATION (1 << 17 | 1 << 18 | 1 << 19 | 1 << 20)
// How the times of reading are kept: the host does as it does. And others that
// change nothing here.
#define MS_IGNORED (MS_SILENT_ | 1 << 4 | 1 << 6 | 1 << 7 | 1 << 10 | 1 << 11 | 1 << 21 | 1 << 24 | 1 << 25)

// With mounts_lock. The topmost place at a path that is its root, or NULL.
static struct vfsmount *place_of_mount(const char *path) {
    char trimmed[MAX_PATH];
    strcpy(trimmed, path);
    struct vfsmount *place = place_find(trimmed), *other;
    if (strcmp(trimmed, place->root) != 0 || place->ns != mounts_here())
        return NULL;
again:
    list_for_each_entry(&place->ns->mounts, other, mounts) {
        if (other->parent == place && strcmp(other->point, place->point) == 0) {
            place = other;
            goto again;
        }
    }
    return place;
}

static bool place_is_in(struct vfsmount *place, struct vfsmount *tree) {
    while (place != NULL && place != tree)
        place = place->parent;
    return place != NULL;
}

static int mount_type(const char *path, bool *is_folder) {
    char trimmed[MAX_PATH];
    strcpy(trimmed, path);
    struct mount *mount = find_mount_and_trim_path(trimmed);
    struct statbuf stat = {};
    int err = mount->fs->stat(mount, trimmed, &stat);
    mount_release(mount);
    if (err >= 0)
        *is_folder = S_ISDIR(stat.mode);
    return err;
}

int mount_add_locked(struct mount *mount) {
    char point[MAX_PATH];
    snprintf(point, sizeof(point), "%s", mount->point);
    int err = mount_add(mount);
    struct vfsmount *place = err < 0 ? NULL : place_of_mount(point);
    if (place != NULL) {
        place->locked = true;
        place->locked_flags = place->flags & MS_LOCKABLE;
    }
    return err;
}

void mounts_unlock(const char *point_raw) {
    char point[MAX_PATH];
    if (point_raw != NULL && path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW) < 0)
        return;
    lock(&mounts_lock);
    struct vfsmount *place, *only = point_raw != NULL ? place_of_mount(point) : NULL;
    list_for_each_entry(&mounts_here()->mounts, place, mounts)
        if (point_raw == NULL || place == only)
            place->locked = false;
    unlock(&mounts_lock);
}

// mount --bind: the file or folder is seen at a second place, too.
int mount_bind(const char *source, const char *point, bool deep) {
    char from[MAX_PATH], root[MAX_PATH], at[MAX_PATH];
    int err = path_normalize(AT_PWD, source, from, N_SYMLINK_FOLLOW);
    bool folder, onto_folder;
    if (err < 0 || (err = mount_type(from, &folder)) < 0 || (err = mount_type(point, &onto_folder)) < 0)
        return err;
    if (folder != onto_folder)
        return _ENOTDIR;
    strcpy(root, from);
    lock(&mounts_lock);
    struct mnt_ns *ns = mounts_here();
    struct vfsmount *place = place_find(root), *inner;
    if (!deep && place->ns == ns) {
        // it would show what is under one that must stay
        list_for_each_entry(&ns->mounts, inner, mounts) {
            if (inner != place && inner->locked && !inner->covered && place_is_in(inner, place) && path_under(inner->point, from) >= 0) {
                unlock(&mounts_lock);
                return _EINVAL;
            }
        }
    }
    // All are made before the first one shows: it may be in what is copied.
    size_t count = 0;
    struct vfsmount **copies = calloc(list_size(&ns->mounts) + 1, sizeof(*copies));
    if (copies != NULL && (copies[0] = place_new(place->mount, root, point, place->flags)) != NULL) {
        copies[0]->locked_flags = place->locked_flags;
        count = 1;
    }
    if (count != 0 && deep && place->ns == ns) {
        list_for_each_entry_reverse(&ns->mounts, inner, mounts) {   // the outer ones first
            if (inner == place || inner->covered || !place_is_in(inner, place) || path_under(inner->point, from) < 0)
                continue;
            if (snprintf(at, sizeof(at), "%s%s", point, inner->point + strlen(from)) < (int) sizeof(at) &&
                    (copies[count] = place_new(inner->mount, inner->root, at, inner->flags)) != NULL) {
                copies[count]->locked = inner->locked;
                copies[count++]->locked_flags = inner->locked_flags;
            }
        }
    }
    for (size_t i = 0; i < count; i++)
        place_link(ns, copies[i]);
    free(copies);
    unlock(&mounts_lock);
    return count != 0 ? 0 : _ENOMEM;
}

// With mounts_lock: every place under `tree` gets another path, `to` in place
// of `from`. The order of the list is made anew after.
static int places_move(struct mnt_ns *ns, struct vfsmount *tree, struct vfsmount *not_in, const char *from, const char *to) {
    struct vfsmount *place;
    list_for_each_entry(&ns->mounts, place, mounts) {
        if (!place_is_in(place, tree) || (not_in != NULL && place_is_in(place, not_in)))
            continue;
        const char *rest = place->point + strlen(from);
        char *point = malloc(strlen(to) + strlen(rest) + 1);
        if (point == NULL)
            return _ENOMEM;
        strcpy(point, to);
        strcat(point, rest);
        free(place->moved);
        place->moved = point;
    }
    return 0;
}
static void places_moved(struct mnt_ns *ns, bool really) {
    struct list old;
    list_init(&old);
    struct vfsmount *place, *tmp;
    // from the shortest and oldest on, as place_list() puts one before its equals
    while (!list_empty(&ns->mounts)) {
        place = list_last_entry(&ns->mounts, struct vfsmount, mounts);
        list_remove(&place->mounts);
        list_add_tail(&old, &place->mounts);
    }
    list_for_each_entry_safe(&old, place, tmp, mounts) {
        list_remove(&place->mounts);
        if (place->moved != NULL && really) {
            free(place->point);
            place->point = place->moved;
            place->point_len = strlen(place->point);
        } else {
            free(place->moved);
        }
        place->moved = NULL;
        place_list(ns, place);
    }
    mounts_changed(ns);
}

static int mount_move(const char *source, const char *point) {
    char from[MAX_PATH];
    int err = path_normalize(AT_PWD, source, from, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    lock(&mounts_lock);
    struct vfsmount *place = place_of_mount(from), *onto = place_at(mounts_here(), point);
    if (place == NULL || place->parent == NULL || place->locked)
        err = _EINVAL;
    else if (place_is_in(onto, place))
        err = _ELOOP;
    if (err >= 0) {
        err = places_move(place->ns, place, NULL, place->point, point);
        if (err >= 0)
            place->parent = onto;
        places_moved(place->ns, err >= 0);
    }
    unlock(&mounts_lock);
    return err;
}

static int mount_remount(const char *point, dword_t flags) {
    lock(&mounts_lock);
    struct vfsmount *place = place_of_mount(point);
    int err = 0;
    if (place == NULL)
        err = _EINVAL;
    else if (place->locked_flags & ~flags)
        err = _EPERM;
    else if (!(flags & MS_BIND_) && !superuser() && place->mount->user_ns != ns_current(NS_USER)->number)
        err = _EPERM;       // the file system itself, which is somebody else's
    if (err >= 0) {
        place->flags = flags & MS_FLAGS;
        if (!(flags & MS_BIND_))
            place->mount->flags = (place->mount->flags & ~MS_READONLY_) | (flags & MS_READONLY_);
    }
    unlock(&mounts_lock);
    return err;
}

const struct fs_ops *fs_find(const char *name) {
    for (size_t i = 0; i < sizeof(filesystems)/sizeof(filesystems[0]); i++) {
        if (filesystems[i] && (strcmp(filesystems[i]->name, name) == 0))
            return filesystems[i];
    }
    return NULL;
}

static int mount_new(const char *source, const char *point, const char *type, const char *data, dword_t flags) {
    const struct fs_ops *fs = fs_find(type);
    if (fs == NULL)
        return _ENODEV;
    // Processes are seen by who is root over their namespace.
    if (!superuser() && (!fs->anybody || (fs == &procfs && !root_in((current->pid_ns != NULL ? &current->pid_ns->ns : pid_ns_type.first)->user))))
        return _EPERM;
    bool folder;
    int err = mount_type(point, &folder);
    if (err < 0)
        return err;
    if (!folder)
        return _ENOTDIR;
    // Making it may take long: until then all others find their files.
    struct mount *mount = mount_make(fs, source, point, data, flags & MS_FLAGS);
    if (IS_ERR(mount))
        return PTR_ERR(mount);
    mount->user_ns = ns_current(NS_USER)->number;
    lock(&mounts_lock);
    err = mount_add(mount);
    unlock(&mounts_lock);
    return err;
}

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    char source[MAX_PATH] = "", point_raw[MAX_PATH], data[MAX_PATH] = "", type[100] = "";
    if ((source_addr != 0 && user_read_string(source_addr, source, sizeof(source))) ||
            user_read_string(point_addr, point_raw, sizeof(point_raw)) ||
            (type_addr != 0 && user_read_string(type_addr, type, sizeof(type))))
        return _EFAULT;
    if (data_addr != 0 && !(flags & (MS_BIND_ | MS_MOVE_ | MS_PROPAGATION)) && user_read_string(data_addr, data, sizeof(data)))
        return _EFAULT;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x, \"%s\")", source, point_raw, type, flags, data);
    if ((flags & 0xffff0000) == 0xc0ed0000)
        flags &= 0xffff;    // what programs had to put there long ago
    flags &= ~MS_IGNORED;
    if (!root_in(mounts_here()->ns.user))
        return _EPERM;

    char point[MAX_PATH];
    int err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;
    if (flags & MS_REMOUNT_)
        return mount_remount(point, flags);
    if (flags & MS_PROPAGATION) {
        lock(&mounts_lock);
        bool is_mount = place_of_mount(point) != NULL;
        unlock(&mounts_lock);
        return is_mount ? 0 : _EINVAL;
    }
    if (point[0] == '/' && point[1] == '\1')
        return _EINVAL;     // not in this namespace
    if (flags & MS_BIND_)
        return mount_bind(source, point, flags & MS_REC_);
    if (flags & MS_MOVE_)
        return mount_move(source, point);
    if (flags & ~MS_FLAGS & ~MS_REC_) {
        FIXME("missing mount flags %#x", flags & ~MS_FLAGS);
        return _EINVAL;
    }
    return mount_new(source, point, type, data, flags);
}

#define MNT_FORCE_ 1
#define UMOUNT_NOFOLLOW_ 8

dword_t sys_umount2(addr_t target_addr, dword_t flags) {
    char target_raw[MAX_PATH];
    if (user_read_string(target_addr, target_raw, sizeof(target_raw)))
        return _EFAULT;
    STRACE("umount2(\"%s\", %#x)", target_raw, flags);
    return mount_take_away(target_raw, flags);
}

int mount_take_away(const char *target_raw, dword_t flags) {
    if (flags & ~(MNT_FORCE_ | MNT_DETACH_ | UMOUNT_NOFOLLOW_))
        return _EINVAL;
    if (!root_in(mounts_here()->ns.user))
        return _EPERM;
    char target[MAX_PATH];
    int err = path_normalize(AT_PWD, target_raw, target,
            flags & UMOUNT_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    struct vfsmount *place = place_of_mount(target);
    if (place == NULL) {
        unlock(&mounts_lock);
        bool folder;
        err = mount_type(target, &folder);
        return err < 0 ? err : _EINVAL;
    }
    if (place->parent == NULL) {
        err = _EBUSY;       // the root
    } else if (place->locked) {
        err = _EINVAL;
    } else if (flags & MNT_DETACH_) {
        struct mnt_ns *ns = place->ns;
        place_detach(ns, place);
        mounts_changed(ns);
    } else {
        err = place_remove(place);
    }
    unlock(&mounts_lock);
    return err;
}

// Whoever has the old root as its root or working folder gets the new one.
static void folders_pivot(struct mnt_ns *ns, struct fd *old, struct fd *new) {
    for (dword_t pid = 1; pid <= MAX_PID; pid++) {
        struct fs_info *fs = NULL;
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        if (task != NULL) {
            lock(&task->general_lock);
            if (task->nsproxy != NULL && task->nsproxy->ns[NS_MNT] == &ns->ns)
                fs = task->fs;
            if (fs != NULL)
                fs->refcount++;
            unlock(&task->general_lock);
        }
        unlock(&pids_lock);
        if (fs == NULL)
            continue;
        lock(&fs->lock);
        struct fd *closes[2] = {NULL, NULL}, **which[2] = {&fs->root, &fs->pwd};
        for (int i = 0; i < 2; i++) {
            struct fd *folder = *which[i];
            if (folder->place == old->place && folder->inode == old->inode) {
                closes[i] = folder;
                *which[i] = fd_retain(new);
            }
        }
        unlock(&fs->lock);
        for (int i = 0; i < 2; i++)
            if (closes[i] != NULL)
                fd_close(closes[i]);
        fs_info_release(fs);
    }
}

dword_t sys_pivot_root(addr_t new_addr, addr_t old_addr) {
    char new_raw[MAX_PATH], old_raw[MAX_PATH];
    if (user_read_string(new_addr, new_raw, sizeof(new_raw)) || user_read_string(old_addr, old_raw, sizeof(old_raw)))
        return _EFAULT;
    STRACE("pivot_root(\"%s\", \"%s\")", new_raw, old_raw);
    return mount_pivot(new_raw, old_raw);
}

int mount_pivot(const char *new_raw, const char *old_raw) {
    if (!root_in(mounts_here()->ns.user))
        return _EPERM;
    struct fd *new_root = generic_open(new_raw, O_RDONLY_ | O_DIRECTORY_, 0);
    if (IS_ERR(new_root))
        return PTR_ERR(new_root);
    char new[MAX_PATH], old[MAX_PATH], root[MAX_PATH];
    struct fd *old_root = NULL;
    int err = path_normalize(AT_PWD, new_raw, new, N_SYMLINK_FOLLOW);
    if (err >= 0)
        err = path_normalize(AT_PWD, old_raw, old, N_SYMLINK_FOLLOW);
    bool folder = false;
    if (err >= 0)
        err = mount_type(old, &folder);
    if (err >= 0 && !folder)
        err = _ENOTDIR;
    if (err >= 0)
        err = fs_root_path(current->fs, root);
    if (err < 0)
        goto out;
    if (strcmp(root, "/") == 0)
        root[0] = '\0';
    lock(&current->fs->lock);
    old_root = fd_retain(current->fs->root);
    unlock(&current->fs->lock);

    lock(&mounts_lock);
    struct mnt_ns *ns = mounts_here();
    struct vfsmount *was = place_of_mount(root), *becomes = place_of_mount(new);
    err = _EINVAL;
    if (was != NULL && (place_at(ns, new) == was || place_at(ns, old) == was))
        err = _EBUSY;
    else if (was != NULL && becomes != NULL && !becomes->locked && path_under(old, new) >= 0 && place_is_in(becomes, was)) {
        // `was` goes to where old is in the new root, and that to where `was` is
        char put[MAX_PATH];
        struct vfsmount *onto = place_at(ns, old), *above = was->parent;
        if (snprintf(put, sizeof(put), "%s%s", root, old + strlen(new)) >= (int) sizeof(put))
            err = _ENAMETOOLONG;
        else if ((err = places_move(ns, was, becomes, root, put)) >= 0)
            err = places_move(ns, becomes, NULL, new, root);
        if (err >= 0) {
            becomes->parent = above;
            was->parent = onto;
        }
        places_moved(ns, err >= 0);
    }
    unlock(&mounts_lock);
    if (err >= 0)
        folders_pivot(ns, old_root, new_root);
out:
    if (old_root != NULL)
        fd_close(old_root);
    fd_close(new_root);
    return err;
}

lock_t mounts_lock = LOCK_INITIALIZER;
