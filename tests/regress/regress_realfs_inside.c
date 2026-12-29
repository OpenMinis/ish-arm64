// A folder of the host's that is mounted is where links in it end: whatever a
// guest does with them, the host opens, makes and removes nothing outside.
//
// One thread puts a folder and a link to the folder next to it in each other's
// place, all others go through that name. Run in the mounted folder "in", next
// to which there is "out" with "secret", "victim" and "dir" (run.sh makes them):
//   regress_realfs_inside /mnt/in /host/path/of/out
//
// Build: aarch64-linux-gnu-gcc -static -O1 -pthread
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static atomic_int over, reads, stats, links, turns;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static void *swaps(void *unused) {
    while (!over) {
        rename("d", "real"), rename("link", "d");
        rename("d", "link"), rename("real", "d");
        turns++;
    }
    return NULL;
}
static void *looks(void *unused) {
    char text[64];
    struct stat st;
    while (!over) {
        int f = open("d/secret", O_RDONLY);
        if (f >= 0) {
            ssize_t n = read(f, text, sizeof(text));
            if (n > 0 && memcmp(text, "outside", 7) == 0)
                reads++;
            close(f);
        }
        if (stat("d/secret", &st) == 0 && st.st_size == 8)
            stats++;
        if (readlink("d/l", text, sizeof(text)) == 7 && memcmp(text, "outside", 7) == 0)
            links++;
    }
    return NULL;
}
static void *changes(void *unused) {
    while (!over) {
        close(open("d/made", O_CREAT | O_WRONLY, 0600));
        mkdir("d/madedir", 0700), symlink("x", "d/madelink"), mknod("d/madefifo", S_IFIFO | 0600, 0), link("mine", "d/madehard");
        unlink("d/victim"), rmdir("d/dir"), chmod("d/mode", 0600), truncate("d/size", 0), rename("mine2", "d/moved");
        close(open("mine2", O_CREAT | O_WRONLY, 0600));
        unlink("d/moved"), unlink("d/made"), rmdir("d/madedir"), unlink("d/madelink"), unlink("d/madefifo"), unlink("d/madehard");
        utimensat(AT_FDCWD, "d/time", (struct timespec[2]) {{1}, {1}}, 0);
    }
    return NULL;
}

static int failed;
#define CHECK(what) do { errno = 0; if (!(what)) printf("  line %d: %s (%s)\n", __LINE__, #what, strerror(errno)), failed++; } while (0)
static int holds(const char *path, const char *want) {
    char text[16] = "";
    int f = open(path, O_RDONLY);
    read(f, text, sizeof(text) - 1), close(f);
    return strcmp(text, want) == 0;
}
static int make(const char *path, const char *text) {
    int f = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    return f >= 0 && write(f, text, strlen(text)) == (ssize_t) strlen(text) && close(f) == 0;
}

// Links are what they were, as long as they lead to something in there.
static void plain(const char *outside) {
    char path[300], text[300];
    struct stat st;
    CHECK(mkdir("a", 0755) == 0 && mkdir("a/b", 0755) == 0 && make("a/b/f", "one") && make("top", "two"));
    CHECK(symlink("b/f", "a/down") == 0 && symlink("../../top", "a/b/up") == 0 && symlink("b", "a/folder") == 0 && symlink("nothing", "a/b/broken") == 0);
    CHECK(holds("a/down", "one") && holds("a/b/up", "two") && holds("a/folder/f", "one") && holds("a/folder/up", "two"));
    CHECK(lstat("a/b/up", &st) == 0 && S_ISLNK(st.st_mode) && stat("a/b/up", &st) == 0 && S_ISREG(st.st_mode));
    CHECK(readlink("a/b/up", text, sizeof(text)) == 9 && readlink("a/b/f", text, sizeof(text)) == -1 && errno == EINVAL);
    CHECK(open("a/b/up", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP);
    CHECK(open("a/b/up", O_PATH | O_NOFOLLOW) >= 0 && open("a/folder", O_RDONLY | O_DIRECTORY) >= 0);
    CHECK(chmod("a/b/up", 0640) == 0 && stat("top", &st) == 0 && (st.st_mode & 0777) == 0640);
    CHECK(chmod("a/b/f", 0644) == 0 && truncate("a/folder/f", 2) == 0 && holds("a/b/f", "on"));
    CHECK(rename("a/b/up", "a/b/up2") == 0 && link("a/b/f", "a/f2") == 0 && holds("a/f2", "on") && unlink("a/b/up2") == 0 && holds("top", "two"));
    CHECK(open("a/b/broken", O_RDONLY) == -1 && errno == ENOENT && unlink("a/b/broken") == 0);
    CHECK(mknod("a/b/fifo", S_IFIFO | 0600, 0) == 0 && lstat("a/b/fifo", &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(utimensat(AT_FDCWD, "a/b/f", (struct timespec[2]) {{7}, {8}}, 0) == 0 && stat("a/b/f", &st) == 0 && st.st_mtime == 8);
    CHECK(unlink("a/b/none") == -1 && errno == ENOENT && mkdir("a/none/x", 0700) == -1 && errno == ENOENT && mkdir("a/b/f/x", 0700) == -1 && errno == ENOTDIR);
    // To the host's folder beside this one, by either way: not there for a guest.
    if (outside != NULL) {
        CHECK(symlink("../../out/secret", "a/out") == 0 && open("a/out", O_RDONLY) == -1 && errno == ENOENT);
        snprintf(path, sizeof(path), "%s/secret", outside);
        CHECK(symlink(path, "a/out2") == 0 && open("a/out2", O_RDONLY) == -1 && errno == ENOENT && truncate("a/out2", 0) == -1);
    }
    CHECK(unlink("a/b/fifo") == 0 && unlink("a/b/f") == 0 && unlink("a/folder") == 0 && rmdir("a/b") == 0);
}

int main(int argc, char **argv) {
    if (argc < 2 || chdir(argv[1]) != 0)
        return printf("regress_realfs_inside FOLDER [OUTSIDE]\n"), 2;
    plain(argv[2]);
    printf("links in the folder: %d failed\n", failed);
    if (argc < 3)
        return failed != 0;
    mkdir("d", 0755), close(open("mine", O_CREAT | O_WRONLY, 0600));
    unlink("link");
    if (symlink(argv[2], "link") != 0)
        return printf("no link: %s\n", strerror(errno)), 2;
    pthread_t t[6];
    pthread_create(&t[0], NULL, swaps, NULL);
    for (int i = 1; i < 4; i++)
        pthread_create(&t[i], NULL, looks, NULL);
    for (int i = 4; i < 6; i++)
        pthread_create(&t[i], NULL, changes, NULL);
    for (double end = now() + 8; now() < end;)
        usleep(100000);
    over = 1;
    for (int i = 0; i < 6; i++)
        pthread_join(t[i], NULL);
    printf("%d turns: outside read %d times, looked at %d, a link read %d\n", turns, reads, stats, links);
    failed += (reads != 0) + (stats != 0) + (links != 0);
    printf("%d failed\n", failed);
    return failed != 0;
}
