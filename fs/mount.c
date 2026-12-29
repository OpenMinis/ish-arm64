#include <string.h>
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/mm.h"
#include "fs/dev.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/netfs.h"

#define MAX_FILESYSTEMS 10
static const struct fs_ops *filesystems[MAX_FILESYSTEMS] = {
    &realfs,
    &procfs,
    &sysfs,
    &devptsfs,
    &tmpfs,
    // [T-netfs-host-call] Registered always, used only when the host mounts one.
    &netfs,
};

void fs_register(const struct fs_ops *fs) {
    for (unsigned i = 0; i < MAX_FILESYSTEMS; i++) {
        if (filesystems[i] == NULL) {
            filesystems[i] = fs;
            return;
        }
    }
    assert(!"reached filesystem limit");
}

// === MOUNT CACHE: Thread-local cache for mount lookups ===
// Most file operations use the same mount point (e.g., realfs at "/")
// Caching the last lookup can save repeated list traversals
static __thread struct mount *last_mount_cache = NULL;
static __thread uint64_t mount_cache_version = 0;
static uint64_t global_mount_version = 0;  // Incremented on mount/umount

// Check if cached mount is valid for given path
static inline bool mount_cache_check(struct mount *cached, const char *path) {
    if (cached == NULL)
        return false;

    // Check if mount table changed (mount/umount invalidates cache)
    if (mount_cache_version != global_mount_version)
        return false;

    // Check if path is under cached mount point
    size_t n = strlen(cached->point);
    if (n == 0) {
        // Root mount: only cache if path doesn't start with any other mount point
        // For now, don't cache root mount lookups since they're ambiguous
        return false;
    }
    return (strncmp(path, cached->point, n) == 0 &&
            (path[n] == '/' || path[n] == '\0'));
}

// Hold mounts_lock.
static bool has_inner_mount(struct mount *outer) {
    size_t n = strlen(outer->point);
    struct mount *mount;
    // The longest come first.
    list_for_each_entry(&mounts, mount, mounts) {
        if (mount == outer)
            break;
        if (strncmp(mount->point, outer->point, n) == 0 && mount->point[n] == '/')
            return true;
    }
    return false;
}

struct mount *mount_find(char *path) {
    assert(path_is_normalized(path));

    // === FAST PATH: Check thread-local cache ===
    struct mount *cached = last_mount_cache;
    if (mount_cache_check(cached, path)) {
        // Cache hit - just increment refcount
        lock(&mounts_lock);
        cached->refcount++;
        unlock(&mounts_lock);
        return cached;
    }

    // === SLOW PATH: Full mount table search ===
    lock(&mounts_lock);
    struct mount *mount = NULL;
    assert(!list_empty(&mounts)); // this would mean there's no root FS mounted
    list_for_each_entry(&mounts, mount, mounts) {
        size_t n = strlen(mount->point);
        if (strncmp(path, mount->point, n) == 0 && (path[n] == '/' || path[n] == '\0')) {
            break;
        }
    }
    mount->refcount++;

    // Update cache. Not with one that has others in it: a path under it may be theirs.
    last_mount_cache = has_inner_mount(mount) ? NULL : mount;
    mount_cache_version = global_mount_version;

    unlock(&mounts_lock);
    return mount;
}

void mount_retain(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount++;
    unlock(&mounts_lock);
}

void mount_release(struct mount *mount) {
    lock(&mounts_lock);
    mount->refcount--;
    unlock(&mounts_lock);
}

int do_mount(const struct fs_ops *fs, const char *source, const char *point, const char *info, int flags) {
    struct mount *new_mount = malloc(sizeof(struct mount));
    if (new_mount == NULL)
        return _ENOMEM;
    new_mount->point = strdup(point);
    new_mount->source = strdup(source);
    new_mount->info = strdup(info);
    new_mount->flags = flags;
    new_mount->fs = fs;
    new_mount->data = NULL;
    new_mount->refcount = 0;
    static _Atomic int next_mount_id = 21;
    new_mount->id = next_mount_id++;
    if (fs->mount) {
        int err = fs->mount(new_mount);
        if (err < 0) {
            free((void *) new_mount->point);
            free((void *) new_mount->source);
            free(new_mount);
            return err;
        }
    }

    // the list must stay in descending order of mount point length
    struct mount *mount;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strlen(mount->point) <= strlen(new_mount->point))
            break;
    }
    list_add_before(&mount->mounts, &new_mount->mounts);
    path_cache_invalidate();

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int mount_remove(struct mount *mount) {
    if (mount->refcount != 0) {
        // A process that is gone may have had files of it mapped.
        mount->refcount++;
        unlock(&mounts_lock);
        mm_wait_destroyed();
        lock(&mounts_lock);
        if (--mount->refcount != 0)
            return _EBUSY;
    }

    if (mount->fs->umount)
        mount->fs->umount(mount);
    list_remove(&mount->mounts);
    path_cache_invalidate();
    free((void *) mount->info);
    free((void *) mount->source);
    free((void *) mount->point);
    free(mount);

    // Invalidate all mount caches
    global_mount_version++;

    return 0;
}

int do_umount(const char *point) {
    struct mount *mount;
    bool found = false;
    list_for_each_entry(&mounts, mount, mounts) {
        if (strcmp(point, mount->point) == 0) {
            found = true;
            break;
        }
    }
    if (!found)
        return _EINVAL;
    return mount_remove(mount);
}

// FIXME: this is shit
bool mount_param_flag(const char *info, const char *flag) {
    while (*info != '\0') {
        if (strncmp(info, flag, strlen(flag)) == 0)
            return true;
        info += strcspn(info, ",");
    }
    return false;
}

#define MS_SUPPORTED (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_|MS_SILENT_)
#define MS_FLAGS (MS_READONLY_|MS_NOSUID_|MS_NODEV_|MS_NOEXEC_)
// How the times of reading are kept: the host does as it does.
#define MS_TIMES (1 << 10 | 1 << 11 | 1 << 21 | 1 << 24 | 1 << 25)

dword_t sys_mount(addr_t source_addr, addr_t point_addr, addr_t type_addr, dword_t flags, addr_t data_addr) {
    char source[MAX_PATH];
    if (user_read_string(source_addr, source, sizeof(source)))
        return _EFAULT;
    char point_raw[MAX_PATH];
    if (user_read_string(point_addr, point_raw, sizeof(point_raw)))
        return _EFAULT;
    char data[MAX_PATH];
    if (data_addr != 0) {
        if (user_read_string(data_addr, data, sizeof(data)))
            return _EFAULT;
    }
    char type[100];
    if (user_read_string(type_addr, type, sizeof(type)))
        return _EFAULT;
    STRACE("mount(\"%s\", \"%s\", \"%s\", %#x, \"%s\")", source, point_raw, type, flags, data_addr != 0 ? data : NULL);
    if (!superuser())
        return _EPERM;

    flags &= ~MS_TIMES;
    if (flags & ~MS_SUPPORTED) {
        FIXME("missing mount flags %#x", flags & ~MS_SUPPORTED);
        return _EINVAL;
    }

    const struct fs_ops *fs = NULL;
    for (size_t i = 0; i < sizeof(filesystems)/sizeof(filesystems[0]); i++) {
        if (filesystems[i] && (strcmp(filesystems[i]->name, type) == 0)) {
            fs = filesystems[i];
            break;
        }
    }
    if (fs == NULL)
        return _EINVAL;

    struct statbuf stat;
    int err = generic_statat(AT_PWD, point_raw, &stat, true);
    if (err < 0)
        return err;
    if (!S_ISDIR(stat.mode))
        return _ENOTDIR;

    char point[MAX_PATH];
    err = path_normalize(AT_PWD, point_raw, point, N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    err = do_mount(fs, source, point, data, flags & MS_FLAGS);
    unlock(&mounts_lock);
    return err;
}

#define UMOUNT_NOFOLLOW_ 8

dword_t sys_umount2(addr_t target_addr, dword_t flags) {
    char target_raw[MAX_PATH];
    if (user_read_string(target_addr, target_raw, sizeof(target_raw)))
        return _EFAULT;
    if (!superuser())
        return _EPERM;
    char target[MAX_PATH];
    int err = path_normalize(AT_PWD, target_raw, target,
            flags & UMOUNT_NOFOLLOW_ ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW);
    if (err < 0)
        return err;

    lock(&mounts_lock);
    err = do_umount(target);
    unlock(&mounts_lock);
    return err;
}

struct list mounts = {&mounts, &mounts};
lock_t mounts_lock = LOCK_INITIALIZER;
