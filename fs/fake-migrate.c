#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/fs.h"
#include "debug.h"
#include "kernel/errno.h"
#include "fs/fake-db.h"
#include "fs/sqlutil.h"

// The value of the user_version pragma is used to decide what needs migrating.

// fakefs keeps a guest's symlinks in files, so every host symlink under data/
// is a bind mount's link, and links made before bind_links existed were never
// recorded. Remove them all once; the host mounts its folders again at boot.
// Only where no other process can be using them: an ish that predates
// bind_links may still be running on a shared rootfs, and nothing shows it.
#if FAKEFS_SOLE_PROCESS
static void remove_host_symlinks(int dir_fd) {
    int fd = dup(dir_fd);
    if (fd < 0)
        return;
    DIR *dir = fdopendir(fd);
    if (dir == NULL) {
        close(fd);
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        unsigned char type = entry->d_type;
        if (type == DT_UNKNOWN) {
            struct stat stat;
            if (fstatat(dirfd(dir), entry->d_name, &stat, AT_SYMLINK_NOFOLLOW) < 0)
                continue;
            type = S_ISLNK(stat.st_mode) ? DT_LNK : S_ISDIR(stat.st_mode) ? DT_DIR : DT_REG;
        }
        if (type == DT_LNK) {
            unlinkat(dirfd(dir), entry->d_name, 0);
            continue;
        }
        if (type != DT_DIR)
            continue;
        int child = openat(dirfd(dir), entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (child < 0)
            continue;
        remove_host_symlinks(child);
        close(child);
    }
    closedir(dir);
}

static void remove_unrecorded_bind_links(struct fakefs_db *UNUSED(fs), int root_fd) {
    remove_host_symlinks(root_fd);
}
#else
static void remove_unrecorded_bind_links(struct fakefs_db *UNUSED(fs), int UNUSED(root_fd)) {}
#endif

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
static struct migration {
    const char *sql;
    void (*migrate)(struct fakefs_db *fs, int root_fd);
} migrations[] = {
    // version 1: add another index
    {
        "create index inode_to_path on paths (inode, path);"
    },
    // version 2: add foreign key constraint on paths, create trigger to automatically cleanup stats
    {
        "create table paths_new (path blob primary key, inode integer references stats(inode));"
        "insert into paths_new select * from paths where exists (select 1 from stats where inode = paths.inode);"
        "drop table paths; alter table paths_new rename to paths;"
        "create index inode_to_path on paths (inode, path);"
        "delete from stats where not exists (select 1 from paths where inode = stats.inode);"
        "create trigger delete_path after delete on paths "
        "when not exists (select 1 from paths where inode = old.inode) "
        "begin "
            "delete from stats where not exists (select 1 from paths where inode = old.inode) and inode = old.inode; "
        "end;"
    },
    // version 3: the trigger was a mistake
    {
        "drop trigger delete_path"
    },
    // version 4: inodes that may have lost their last path, so mount only
    // checks those instead of sweeping the whole stats table; one last sweep
    {
        "create table orphans (inode integer primary key);"
        "delete from stats where not exists (select 1 from paths where inode = stats.inode);"
    },
    // version 5: the host links of bind mounts, removed at a later mount so a
    // folder no longer mounted there stops showing through
    {
        "create table bind_links (path blob primary key);",
        remove_unrecorded_bind_links,
    },
};

int fakefs_migrate(struct fakefs_db *fs, int root_fd) {
    sqlite3 *db = fs->db;
    int err;
    sqlite3_stmt *user_version = PREPARE("pragma user_version");
    STEP(user_version);
    int version = sqlite3_column_int(user_version, 0);
    FINALIZE(user_version);

    int versions = sizeof(migrations)/sizeof(migrations[0]);
    // up to date: no write (it would cost every start a sync of the WAL)
    if (version >= versions)
        return 0;
    EXEC("begin");
    while (version < versions) {
        struct migration m = migrations[version];
        if (m.sql != NULL)
            EXEC(m.sql);
        if (m.migrate != NULL)
            m.migrate(fs, root_fd);
        version++;
    }
    // for some reason placeholders aren't allowed in pragmas
    char *pragma_user_version = sqlite3_mprintf("pragma user_version = %d", version);
    EXEC(pragma_user_version);
    sqlite3_free(pragma_user_version);
    EXEC("commit");

    return 0;
}
