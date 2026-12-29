#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "debug.h"
#include "kernel/errno.h"
#include "fs/fake-links.h"
#include "fs/fd.h"
#include "fs/fix_path.h"
#include "fs/real.h"
#include "platform/platform.h"
#include "util/sync.h"

struct fake_links {
    int dir;                // "links"
    char path[PATH_MAX];    // the same, as the names in "data" point to it
    lock_t lock;            // the set
    inode_t *set;           // sorted
    size_t count, room;
    sqlite3_stmt *count_paths, *each_path;
};

static bool host_dir(struct mount *mount, const char *name, char *out) {
    // mount->source is ".../data"
    size_t len = strlen(mount->source);
    return len >= 4 && snprintf(out, PATH_MAX, "%.*s%s", (int) (len - 4), mount->source, name) < PATH_MAX;
}

void fake_links_probe(struct mount *mount) {
    struct fakefs_db *fs = &mount->fakefs;
    fs->links = NULL;
    fs->no_hardlinks = false;
#if !defined(__APPLE__)     // its file systems all have them, but FAT and exFAT
    const char *pretend = getenv("ISH_NO_HARDLINKS");
    char parent[PATH_MAX];
    if (!host_dir(mount, "", parent))
        return;
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    fs->no_hardlinks = (pretend != NULL && pretend[0] == '1') ||
        (!platform_dir_supports_hardlinks(fd) && (errno == EPERM || errno == EACCES || errno == ENOTSUP || errno == ENOSYS));
    close(fd);
#endif
}

// With the lock: where inode is in the set, or belongs.
static size_t set_find(struct fake_links *links, inode_t inode) {
    size_t low = 0, high = links->count;
    while (low < high) {
        size_t mid = (low + high) / 2;
        if (links->set[mid] < inode)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}
static void set_add(struct fake_links *links, inode_t inode) {
    lock(&links->lock);
    size_t at = set_find(links, inode);
    if (at == links->count || links->set[at] != inode) {
        if (links->count == links->room)
            links->set = realloc(links->set, (links->room = links->room * 2 + 64) * sizeof(inode_t));
        memmove(&links->set[at + 1], &links->set[at], (links->count - at) * sizeof(inode_t));
        links->set[at] = inode;
        links->count++;
    }
    unlock(&links->lock);
}
bool fake_links_has(struct fakefs_db *fs, inode_t inode) {
    struct fake_links *links = fs->links;
    if (links == NULL || links->count == 0)
        return false;
    lock(&links->lock);
    size_t at = set_find(links, inode);
    bool has = at < links->count && links->set[at] == inode;
    unlock(&links->lock);
    return has;
}

static void file_name(inode_t inode, char name[24]) {
    snprintf(name, 24, "%llu", (unsigned long long) inode);
}

// Makes the name `path` in "data" point to the file, whatever is there.
static int point_to(struct mount *mount, const char *path, inode_t inode, bool replace) {
    struct fake_links *links = mount->fakefs.links;
    char target[PATH_MAX + 32], now[PATH_MAX + 32];
    snprintf(target, sizeof(target), "%s/%llu", links->path, (unsigned long long) inode);
    if (replace) {
        ssize_t n = readlinkat(mount->root_fd, fix_path(path), now, sizeof(now) - 1);
        if (n >= 0) {
            now[n] = '\0';
            if (strcmp(now, target) == 0)
                return 0;
        }
        if ((n >= 0 || errno != ENOENT) && unlinkat(mount->root_fd, fix_path(path), 0) < 0)
            return errno_map();
    }
    return symlinkat(target, mount->root_fd, fix_path(path)) < 0 ? errno_map() : 0;
}

// Moves the content of the file at path to "links". If it stops halfway, fake_links_init() ends it.
static int store(struct mount *mount, const char *path, inode_t inode) {
    struct fake_links *links = mount->fakefs.links;
    char name[24];
    file_name(inode, name);
    if (renameat(mount->root_fd, fix_path(path), links->dir, name) < 0)
        return errno_map();
    set_add(links, inode);
    int err = point_to(mount, path, inode, true);
    if (err < 0)
        printk("fakefs: %s was moved to links/%s, but its name could not be put back: %d\n", path, name, err);
    return err;
}

int fake_links_link(struct mount *mount, const char *src, const char *dst) {
    struct fakefs_db *fs = &mount->fakefs;
    inode_t inode = path_get_inode(fs, src);
    if (inode == 0)
        return _ENOENT;
    // Linux looks at the new name first
    struct stat st;
    if (fstatat(mount->root_fd, fix_path(dst), &st, AT_SYMLINK_NOFOLLOW) == 0)
        return _EEXIST;
    if (!fake_links_has(fs, inode)) {
        if (fstatat(mount->root_fd, fix_path(src), &st, AT_SYMLINK_NOFOLLOW) < 0)
            return errno_map();
        if (S_ISDIR(st.st_mode))
            return _EPERM;
        int err = store(mount, src, inode);
        if (err < 0)
            return err;
    }
    return point_to(mount, dst, inode, false);
}

unsigned fake_links_count(struct fakefs_db *fs, inode_t inode) {
    sqlite3_stmt *stmt = fs->links->count_paths;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64) inode);
    unsigned count = db_exec(fs, stmt) ? (unsigned) sqlite3_column_int(stmt, 0) : 1;
    db_reset(fs, stmt);
    return count;
}

int fake_links_stat(struct mount *mount, inode_t inode, struct statbuf *stat) {
    char name[24];
    file_name(inode, name);
    struct mount at_links = {.root_fd = mount->fakefs.links->dir};
    int err = realfs_stat(&at_links, name, stat);
    if (err >= 0)
        stat->nlink = fake_links_count(&mount->fakefs, inode);
    return err;
}

void fake_links_remove(struct fakefs_db *fs, inode_t inode) {
    struct fake_links *links = fs->links;
    char name[24];
    file_name(inode, name);
    unlinkat(links->dir, name, 0);
    lock(&links->lock);
    size_t at = set_find(links, inode);
    if (at < links->count && links->set[at] == inode)
        memmove(&links->set[at], &links->set[at + 1], (--links->count - at) * sizeof(inode_t));
    unlock(&links->lock);
}

bool fake_links_getpath(struct mount *mount, struct fd *fd, char *buf) {
    struct fakefs_db *fs = &mount->fakefs;
    if (!fake_links_has(fs, fd->fake_inode))
        return false;
    bool found = false;
    db_begin_read(fs);
    sqlite3_stmt *stmt = fs->links->each_path;
    sqlite3_bind_int64(stmt, 1, (sqlite3_int64) fd->fake_inode);
    if (db_exec(fs, stmt)) {
        int size = sqlite3_column_bytes(stmt, 0);
        if (size < MAX_PATH) {
            memcpy(buf, sqlite3_column_blob(stmt, 0), (size_t) size);
            buf[size] = '\0';
            found = true;
        }
    }
    db_reset(fs, stmt);
    db_commit(fs);
    return found;
}

// Files with several names that are not in "links" yet: a root that was made where there are hard links.
static int adopt(struct mount *mount) {
    struct fakefs_db *fs = &mount->fakefs;
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(fs->db, "select inode, path from paths where inode in "
            "(select inode from paths group by inode having count(*) > 1) order by inode", -1, &stmt, NULL) != SQLITE_OK)
        return _EIO;
    int err = 0;
    while (err == 0 && sqlite3_step(stmt) == SQLITE_ROW) {
        inode_t inode = (inode_t) sqlite3_column_int64(stmt, 0);
        char path[MAX_PATH];
        snprintf(path, sizeof(path), "%.*s", sqlite3_column_bytes(stmt, 1), (const char *) sqlite3_column_blob(stmt, 1));
        if (!fake_links_has(fs, inode)) {
            struct stat st;
            if (fstatat(mount->root_fd, fix_path(path), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
                err = store(mount, path, inode);
        } else {
            err = point_to(mount, path, inode, true);
        }
    }
    sqlite3_finalize(stmt);
    return err;
}

int fake_links_init(struct mount *mount) {
    struct fakefs_db *fs = &mount->fakefs;
    char path[PATH_MAX];
    if (!host_dir(mount, "links", path))
        return _ENAMETOOLONG;
    struct stat st;
    bool there = stat(path, &st) == 0;
    if (!there && !fs->no_hardlinks)
        return 0;
    if (!there && mkdir(path, 0700) < 0)
        return errno_map();
    struct fake_links *links = calloc(1, sizeof(*links));
    if (links == NULL)
        return _ENOMEM;
    lock_init(&links->lock);
    strcpy(links->path, path);
    links->dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (links->dir < 0 ||
            sqlite3_prepare_v2(fs->db, "select count(*) from paths where inode = ?", -1, &links->count_paths, NULL) != SQLITE_OK ||
            sqlite3_prepare_v2(fs->db, "select path from paths where inode = ?", -1, &links->each_path, NULL) != SQLITE_OK) {
        int err = links->dir < 0 ? errno_map() : _EIO;
        sqlite3_finalize(links->count_paths);
        if (links->dir >= 0)
            close(links->dir);
        free(links);
        return err;
    }
    fs->links = links;

    int listing = dup(links->dir);
    DIR *dir = fdopendir(listing);
    struct dirent *entry;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        char *end;
        inode_t inode = strtoull(entry->d_name, &end, 10);
        if (inode != 0 && *end == '\0')
            set_add(links, inode);
    }
    if (dir != NULL)
        closedir(dir);

    // Every name has to point here: the folder may have moved, or a crash come between two steps.
    for (size_t i = 0; i < links->count;) {
        inode_t inode = links->set[i];
        unsigned names = 0;
        sqlite3_bind_int64(links->each_path, 1, (sqlite3_int64) inode);
        while (sqlite3_step(links->each_path) == SQLITE_ROW) {
            char name[MAX_PATH];
            snprintf(name, sizeof(name), "%.*s", sqlite3_column_bytes(links->each_path, 0), (const char *) sqlite3_column_blob(links->each_path, 0));
            int err = point_to(mount, name, inode, true);
            if (err < 0)
                printk("fakefs: %s does not point to links/%llu: %d\n", name, (unsigned long long) inode, err);
            names++;
        }
        sqlite3_reset(links->each_path);
        if (names == 0)
            fake_links_remove(fs, inode);   // and the next one is at i
        else
            i++;
    }
    return !there || fs->moved ? adopt(mount) : 0;
}

void fake_links_deinit(struct mount *mount) {
    struct fake_links *links = mount->fakefs.links;
    if (links == NULL)
        return;
    sqlite3_finalize(links->count_paths);
    sqlite3_finalize(links->each_path);
    close(links->dir);
    free(links->set);
    free(links);
    mount->fakefs.links = NULL;
}
