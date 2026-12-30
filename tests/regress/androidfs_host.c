// What Android's provider of its own storage does, for tests of fs/androidfs.c on
// other hosts: ids that say nothing, "name (1)" for a name that is taken, a move
// that does not go over anything, and a folder that is removed with all in it. The
// id of what is renamed changes, and those of all below it, as they do there.
//   ISH_TEST_ANDROIDFS=/guest=/host[,option...]
//   ISH_TEST_ANDROIDFS_MS=<n>        every call takes that long
//   ISH_TEST_ANDROIDFS_LOG=<file>    a line for each: what was asked
//   ISH_TEST_ANDROIDFS_FAIL=<file>   while it is there, the calls that it names
//                                    ("rename move") fail with EIO; "rename+1": only
//                                    the one after the first
//   ISH_TEST_ANDROIDFS_CHANGED=<file>  as soon as it is there: androidfs_changed(),
//                                    and it is removed
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fs/androidfs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "kernel/errno.h"

static char top[PATH_MAX];
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static void to_id(const char *path, char *id) {
    strcpy(id, "#");
    for (id++; *path != '\0'; path++, id += 2)
        sprintf(id, "%02x", (unsigned char) *path ^ 0x5a);
}
static int to_path(const char *id, char *path) {    // on the host
    size_t at = snprintf(path, PATH_MAX, "%s", top);
    if (*id++ != '#')
        return _ENOENT;
    for (unsigned byte; sscanf(id, "%2x", &byte) == 1 && at < PATH_MAX - 1; id += 2)
        path[at++] = byte ^ 0x5a;
    path[at] = '\0';
    return 0;
}
static int asked(const char *what, const char *path) {
    const char *ms = getenv("ISH_TEST_ANDROIDFS_MS"), *log = getenv("ISH_TEST_ANDROIDFS_LOG"), *fail = getenv("ISH_TEST_ANDROIDFS_FAIL");
    if (ms != NULL)
        usleep(atoi(ms) * 1000);
    int err = 0;
    pthread_mutex_lock(&log_lock);
    FILE *f = log != NULL ? fopen(log, "a") : NULL;
    if (f != NULL) {
        fprintf(f, "%s %s\n", what, path + strlen(top));
        fclose(f);
    }
    f = fail != NULL ? fopen(fail, "r") : NULL;
    static int passed;
    if (f == NULL) {
        passed = 0;
    } else {
        char word[64];
        while (fscanf(f, "%63s", word) == 1) {
            char *plus = strchr(word, '+');
            int which = plus != NULL ? atoi(plus + 1) : -1;
            if (plus != NULL)
                *plus = '\0';
            if (strcmp(word, what) == 0 && (passed++ == which || which < 0))
                err = _EIO;
        }
        fclose(f);
    }
    pthread_mutex_unlock(&log_lock);
    return err;
}
static int say(const char *path, androidfs_each_t each, void *arg) {
    struct stat stat;
    if (lstat(path, &stat) < 0)
        return err_map(errno);
    char id[2 * PATH_MAX];
    to_id(path + strlen(top), id);
#if __APPLE__
    int64_t mtime = stat.st_mtimespec.tv_sec * 1000ll + stat.st_mtimespec.tv_nsec / 1000000;
#else
    int64_t mtime = stat.st_mtim.tv_sec * 1000ll + stat.st_mtim.tv_nsec / 1000000;
#endif
    each(arg, &(struct androidfs_entry) {id, strrchr(path, '/') + 1, S_ISDIR(stat.st_mode), stat.st_mode & 0200, stat.st_size, mtime});
    return 0;
}
// "name (1).txt" and so on, if it is taken: by who differs in capitals only, too.
static void make_unique(const char *folder, const char *name, char *path) {
    char base[NAME_MAX + 1];
    snprintf(base, sizeof(base), "%s", name);
    char *dot = strrchr(base, '.');
    char ending[NAME_MAX + 1] = "";
    if (dot != NULL && dot != base) {
        strcpy(ending, dot);
        *dot = '\0';
    }
    for (int n = 0; ; n++) {
        char now[2 * NAME_MAX + 32];
        if (n == 0)
            snprintf(now, sizeof(now), "%s", name);
        else
            snprintf(now, sizeof(now), "%s (%d)%s", base, n, ending);
        bool taken = false;
        DIR *dir = opendir(folder);
        for (struct dirent *entry; dir != NULL && (entry = readdir(dir)) != NULL;)
            taken = taken || strcasecmp(entry->d_name, now) == 0;
        if (dir != NULL)
            closedir(dir);
        snprintf(path, PATH_MAX, "%s/%s", folder, now);
        if (!taken)
            return;
    }
}

static int fake_list(void *host, const char *tree, const char *id, androidfs_each_t each, void *arg) {
    (void) host, (void) tree;
    char path[PATH_MAX], inside[PATH_MAX + NAME_MAX + 2];
    int err = to_path(id, path);
    if (err == 0)
        err = asked("list", path);
    DIR *dir = err == 0 ? opendir(path) : NULL;
    if (err == 0 && dir == NULL)
        return err_map(errno);
    for (struct dirent *entry; dir != NULL && (entry = readdir(dir)) != NULL;) {
        snprintf(inside, sizeof(inside), "%s/%s", path, entry->d_name);
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            say(inside, each, arg);
    }
    if (dir != NULL)
        closedir(dir);
    return err;
}
static int fake_stat(void *host, const char *tree, const char *id, androidfs_each_t each, void *arg) {
    (void) host, (void) tree;
    char path[PATH_MAX];
    int err = to_path(id, path);
    if (err == 0)
        err = asked("stat", path);
    return err < 0 ? err : say(path, each, arg);
}
static int fake_open(void *host, const char *tree, const char *id, const char *mode) {
    (void) host, (void) tree;
    char path[PATH_MAX];
    int err = to_path(id, path);
    if (err == 0)
        err = asked(strcmp(mode, "r") == 0 ? "open" : "open-rw", path);
    if (err < 0)
        return err;
    int fd = open(path, strcmp(mode, "r") == 0 ? O_RDONLY : O_RDWR);
    return fd < 0 ? err_map(errno) : fd;
}
static int fake_create(void *host, const char *tree, const char *folder, const char *name, bool is_folder, androidfs_each_t each, void *arg) {
    (void) host, (void) tree;
    char in[PATH_MAX], path[PATH_MAX];
    int err = to_path(folder, in);
    if (err == 0)
        err = asked("create", in);
    if (err < 0)
        return err;
    if (strpbrk(name, "\"*:<>?\\|") != NULL)
        return _EINVAL;
    make_unique(in, name, path);
    int fd = is_folder ? mkdir(path, 0755) : open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0)
        return err_map(errno);
    if (!is_folder)
        close(fd);
    return say(path, each, arg);
}
static int fake_rename(void *host, const char *tree, const char *id, const char *name, androidfs_each_t each, void *arg) {
    (void) host, (void) tree;
    char path[PATH_MAX], in[PATH_MAX], now[PATH_MAX];
    int err = to_path(id, path);
    if (err == 0)
        err = asked("rename", path);
    if (err < 0)
        return err;
    if (strpbrk(name, "\"*:<>?\\|") != NULL)
        return _EINVAL;
    strcpy(in, path);
    *strrchr(in, '/') = '\0';
    make_unique(in, name, now);
    return rename(path, now) < 0 ? err_map(errno) : say(now, each, arg);
}
static int fake_move(void *host, const char *tree, const char *id, const char *from, const char *to, androidfs_each_t each, void *arg) {
    (void) host, (void) tree, (void) from;
    char path[PATH_MAX], in[PATH_MAX], now[2 * PATH_MAX];
    int err = to_path(id, path);
    if (err == 0)
        err = to_path(to, in);
    if (err == 0)
        err = asked("move", path);
    if (err < 0)
        return err;
    snprintf(now, sizeof(now), "%s%s", in, strrchr(path, '/'));
    if (access(now, F_OK) == 0)
        return _EIO;    // "Already exists"
    return rename(path, now) < 0 ? err_map(errno) : say(now, each, arg);
}
static int remove_all(const char *path) {
    struct stat stat;
    char inside[PATH_MAX + NAME_MAX + 2];
    if (lstat(path, &stat) < 0)
        return err_map(errno);
    DIR *dir = S_ISDIR(stat.st_mode) ? opendir(path) : NULL;
    for (struct dirent *entry; dir != NULL && (entry = readdir(dir)) != NULL;) {
        snprintf(inside, sizeof(inside), "%s/%s", path, entry->d_name);
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            remove_all(inside);
    }
    if (dir != NULL)
        closedir(dir);
    return remove(path) < 0 ? err_map(errno) : 0;
}
static int fake_remove(void *host, const char *tree, const char *id) {
    (void) host, (void) tree;
    char path[PATH_MAX];
    int err = to_path(id, path);
    if (err == 0)
        err = asked("remove", path);
    // (never the folder itself, nor anything outside of it)
    if (err == 0 && (strlen(path) <= strlen(top) + 1 || strstr(path, "/../") != NULL))
        err = _EPERM;
    return err < 0 ? err : remove_all(path);
}
static int fake_space(void *host, const char *tree, uint64_t *total, uint64_t *available) {
    (void) host, (void) tree;
    *total = 64ull << 30;
    *available = 5ull << 30;
    return 0;
}

static void *look_for_changes(void *file) {
    for (;; usleep(10000))
        if (access(file, F_OK) == 0) {
            androidfs_changed("content://test/tree/x", NULL);
            unlink(file);
        }
    return NULL;
}

void test_androidfs_install(const char *spec) {
    static const struct androidfs_host calls = {fake_list, fake_stat, fake_open, fake_create, fake_rename, fake_move, fake_remove, fake_space};
    char point[PATH_MAX], *host, *options;
    if (spec == NULL)
        return;
    snprintf(point, sizeof(point), "%s", spec);
    if ((host = strchr(point, '=')) == NULL)
        return;
    *host++ = '\0';
    if ((options = strchr(host, ',')) != NULL)
        *options++ = '\0';
    if (realpath(host, top) == NULL)
        return perror(host);
    generic_mkdirat(AT_PWD, point, 0755);
    int err = androidfs_mount(&calls, NULL, "content://test/tree/x", "#", point, options != NULL ? options : "", 0);
    if (err < 0)
        fprintf(stderr, "ISH_TEST_ANDROIDFS: %d\n", err);
    pthread_t thread;
    if (getenv("ISH_TEST_ANDROIDFS_CHANGED") != NULL)
        pthread_create(&thread, NULL, look_for_changes, getenv("ISH_TEST_ANDROIDFS_CHANGED"));
}
