// Three file systems: "erofs" (a read-only image), "dbfs" and, over folders of either, "overlay".
// regress_overlay [FOLDER]: FOLDER is where the lower layers go (/tmp). The upper one is a "dbfs"; with FOLDER on a file
// system that keeps no extended attributes also a folder there, for which some operations are not possible.
// Passes on Linux, too, as root: there the upper one is a tmpfs, and what Linux itself does otherwise is left out.
// Prints "N passed, M failed".
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <sched.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed, is_linux;
static char base[200];
static void check(const char *what, int ok) { printf("%-58s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }

// Paths under `base`, of the last few calls.
static const char *at(const char *path) {
    static char out[8][400]; static int next;
    char *p = out[next++ % 8];
    snprintf(p, 400, "%s/%s", base, path);
    return p;
}
static int put(const char *path, const char *text) {
    int fd = open(at(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ssize_t n = fd < 0 ? -1 : write(fd, text, strlen(text));
    return fd < 0 || close(fd) != 0 || n != (ssize_t) strlen(text) ? -1 : 0;
}
static const char *get(const char *path) {
    static char out[4][200]; static int next;
    char *p = out[next++ % 4];
    int fd = open(at(path), O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, p, 199);
    if (fd >= 0) close(fd);
    if (n < 0) return "none";
    p[n] = '\0';
    return p;
}
static int says(const char *path, const char *text) { return strcmp(get(path), text) == 0; }
static uint64_t number(const char *path) { struct stat st; return lstat(at(path), &st) == 0 ? st.st_ino : 0; }
static int links(const char *path) { struct stat st; return lstat(at(path), &st) == 0 ? (int) st.st_nlink : -1; }
static int mode(const char *path) { struct stat st; return lstat(at(path), &st) == 0 ? (int) (st.st_mode & 07777) : -1; }
static int gives(int result, int error) { return result == -1 && errno == error; }
// What is in a folder, sorted, each with a blank behind it.
static const char *list(const char *path) {
    static char out[2][1000]; static int next;
    char *p = out[next++ % 2], *q = p;
    struct dirent **names;
    int n = scandir(at(path), &names, NULL, alphasort);
    *p = '\0';
    for (int i = 0; i < n; i++) {
        struct stat st;
        char full[700];
        snprintf(full, sizeof(full), "%s/%s", at(path), names[i]->d_name);
        if (names[i]->d_name[0] != '.' && q - p < 700) {
            q += sprintf(q, "%s ", names[i]->d_name);
            if (!is_linux && (lstat(full, &st) != 0 || st.st_ino != names[i]->d_ino || (names[i]->d_type != 0 && names[i]->d_type != (st.st_mode & S_IFMT) >> 12)))
                q += sprintf(q, "(as something else) ");
        }
        free(names[i]);
    }
    if (n >= 0) free(names);
    return p;
}

// A path as the host has it: under the source of the root's mount.
static const char *on_host(const char *path) {
    static char out[900];
    char line[600];
    FILE *mounts = fopen("/proc/mounts", "r");
    out[0] = '\0';
    while (mounts != NULL && fgets(line, sizeof(line), mounts)) {
        char point[300], from[300];
        if (sscanf(line, "%299s %299s", from, point) == 2 && strcmp(point, "/") == 0) snprintf(out, sizeof(out), "%s", from);
    }
    if (mounts != NULL) fclose(mounts);
    snprintf(out + strlen(out), sizeof(out) - strlen(out), "%s", path);
    return out;
}

static int over(const char *lower, const char *upper) {
    char options[2000];
    int used = snprintf(options, sizeof(options), "lowerdir=%s", lower);
    if (upper != NULL)
        snprintf(options + used, sizeof(options) - used, ",upperdir=%s/upper,workdir=%s/work%s", at(upper), at(upper),
            is_linux ? ",index=on,metacopy=on,redirect_dir=on,xino=on" : "");
    return mount("overlay", at("m"), "overlay", 0, options);
}

static void lower_folders(void) {
    const char *folders[] = {"low", "low/a", "low/a/deep", "low/gone", "low/replaced", "top", "top/a", "m", "up"};
    for (size_t i = 0; i < sizeof(folders) / sizeof(*folders); i++)
        mkdir(at(folders[i]), 0755);
    put("low/a/one", "low one"); put("low/a/two", "low two"); put("top/a/two", "top two"); put("top/three", "three");
    put("low/a/deep/file", "deep"); put("low/gone/x", "x"); put("low/replaced/x", "x"); put("low/plain", "plain");
    put("low/hard", "hard"); link(at("low/hard"), at("low/a/harder")); symlink("plain", at("low/link"));
}

// - marks: the upper layer keeps extended attributes
static void changes(const char *lower, const char *upper, int marks) {
    char pair[1000];
    snprintf(pair, sizeof(pair), "%s", lower);
    if (over(pair, upper) != 0) { printf("mount: %s\n", strerror(errno)); check("mounted", 0); return; }
    check("both layers are one", strcmp(list("m/a"), "deep harder one two ") == 0 && strcmp(list("m"), "a gone hard link plain replaced three ") == 0);
    check("the upper one of two counts", says("m/a/two", "top two") && says("m/a/one", "low one"));

    int before = open(at("m/a/one"), O_RDONLY);
    uint64_t was = number("m/a/one");
    int fd = open(at("m/a/one"), O_WRONLY | O_APPEND);
    check("changed", fd >= 0 && write(fd, "+", 1) == 1 && close(fd) == 0 && says("m/a/one", "low one+") && says("low/a/one", "low one"));
    if (marks)
        check("and the same file as before", was != 0 && number("m/a/one") == was);
    char buf[20] = "";
    if (!is_linux)
        check("who had it open sees it", pread(before, buf, 19, 0) == 8 && strcmp(buf, "low one+") == 0);
    close(before);
    check("a mode of its own", chmod(at("m/plain"), 0600) == 0 && mode("m/plain") == 0600 && says("m/plain", "plain") && mode("low/plain") == 0644);
    fd = open(at("m/plain"), O_RDWR);
    char *map = mmap(NULL, 5, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map != MAP_FAILED) { map[0] = 'P'; munmap(map, 5); }
    close(fd);
    check("then changed in memory", map != MAP_FAILED && says("m/plain", "Plain") && says("low/plain", "plain"));

    check("removed", unlink(at("m/a/two")) == 0 && says("m/a/two", "none") && strcmp(list("m/a"), "deep harder one ") == 0 && says("top/a/two", "top two"));
    check("made again", put("m/a/two", "new") == 0 && says("m/a/two", "new"));
    check("a folder with something in it stays", gives(rmdir(at("m/gone")), ENOTEMPTY));
    check("removed when it is empty", unlink(at("m/gone/x")) == 0 && rmdir(at("m/gone")) == 0 && gives(access(at("m/gone"), F_OK), ENOENT));
    check("a new one has nothing of the old one", mkdir(at("m/gone"), 0755) == 0 && strcmp(list("m/gone"), "") == 0 && says("m/gone/x", "none"));

    int moved = rename(at("m/a"), at("m/b"));
    if (marks) {
        check("a folder of both renamed", moved == 0 && strcmp(list("m/b"), "deep harder one two ") == 0 && says("m/b/deep/file", "deep"));
        check("nothing is left where it was", gives(access(at("m/a"), F_OK), ENOENT));
        check("into another one, with a change in it", put("m/b/deep/more", "more") == 0 && rename(at("m/b/deep"), at("m/gone/deep")) == 0 &&
            strcmp(list("m/gone/deep"), "file more ") == 0 && says("m/gone/deep/file", "deep"));
        check("onto an empty one of the lower layer", unlink(at("m/replaced/x")) == 0 && rename(at("m/gone"), at("m/replaced")) == 0 &&
            strcmp(list("m/replaced"), "deep ") == 0 && says("m/replaced/deep/more", "more"));
        fd = open(at("m/hard"), O_WRONLY | O_TRUNC);
        check("two names stay one file", links("m/b/harder") == 2 && write(fd, "both", 4) == 4 && close(fd) == 0 && says("m/b/harder", "both") && number("m/hard") == number("m/b/harder"));
        check("until one goes", unlink(at("m/hard")) == 0 && links("m/b/harder") == 1 && says("m/b/harder", "both"));
        check("and gets another one", link(at("m/b/harder"), at("m/third")) == 0 && links("m/third") == 2 && says("m/third", "both"));
    } else {
        check("a folder of a lower layer cannot be renamed", gives(moved, EXDEV) && says("m/a/deep/file", "deep"));
        check("a new one can", mkdir(at("m/new"), 0755) == 0 && put("m/new/x", "y") == 0 && rename(at("m/new"), at("m/newer")) == 0 && says("m/newer/x", "y"));
    }
    check("a file onto one of the lower layer", put("m/x", "over") == 0 && rename(at("m/x"), at("m/three")) == 0 && says("m/three", "over") && says("top/three", "three"));
    check("a link", readlink(at("m/link"), buf, 19) == 5 && lchown(at("m/link"), 5, 5) == 0 && readlink(at("m/link"), buf, 19) == 5);
    check("the mark of a removed file cannot be made", gives(mknod(at("m/white"), S_IFCHR | 0600, makedev(0, 0)), EPERM));
    check("a named pipe", mkfifo(at("m/pipe"), 0600) == 0 && (fd = open(at("m/pipe"), O_RDWR)) >= 0 && write(fd, "p", 1) == 1 && read(fd, buf, 1) == 1 && close(fd) == 0);
    fd = open(at("m/held"), O_RDWR | O_CREAT, 0600);
    struct stat st;
    check("removed while it is open", write(fd, "held", 4) == 4 && unlink(at("m/held")) == 0 && pread(fd, buf, 4, 0) == 4 && fstat(fd, &st) == 0 && st.st_nlink == 0 && close(fd) == 0);

    char here[3][1000];
    const char *const folders[] = {"m", marks ? "m/b" : "m/a", "m/replaced"};
    for (int i = 0; i < 3; i++)
        snprintf(here[i], sizeof(here[i]), "%s", list(folders[i]));
    check("unmounted", umount(at("m")) == 0 && strcmp(list("m"), "") == 0);
    check("and mounted again: all is as it was", over(pair, upper) == 0 && strcmp(list("m"), here[0]) == 0 && strcmp(list(folders[1]), here[1]) == 0 &&
        strcmp(list(folders[2]), here[2]) == 0 && says("m/plain", "Plain") && mode("m/plain") == 0600 && (!marks || (says("m/third", "both") && links("m/third") == 2 && says("m/replaced/deep/file", "deep"))));
    umount(at("m"));
}

// ==== An image, as mkfs.erofs -Enoinline_data makes it ====

static unsigned char image[7 * 4096];
static void le(size_t offset, uint64_t value, int bytes) { for (int i = 0; i < bytes; i++) image[offset + i] = (unsigned char) (value >> i * 8); }
static void inode(int nid, int mode, int links, unsigned size, int block) {
    size_t p = 4096 + nid * 32;
    le(p + 4, mode, 2); le(p + 6, links, 2); le(p + 8, size, 4); le(p + 16, block, 4); le(p + 20, nid, 4);
}
static unsigned folder(int block, int count, const char *const *names, const int *nids, const int *types) {
    unsigned at = count * 12;
    for (int i = 0; i < count; i++) {
        size_t p = block * 4096 + i * 12;
        le(p, nids[i], 8); le(p + 8, at, 2); le(p + 10, types[i], 1);
        memcpy(image + block * 4096 + at, names[i], strlen(names[i]));
        at += strlen(names[i]);
    }
    return at;
}
static void make_image(void) {
    static const char *const top[] = {".", "..", "again", "dir", "file", "link"}, *const under[] = {".", "..", "x"};
    le(1024, 0xe0f5e1e2, 4); image[1024 + 12] = 12; le(1024 + 14, 1, 2); le(1024 + 16, 5, 8); le(1024 + 24, 1000000000, 8); le(1024 + 36, 7, 4); le(1024 + 40, 1, 4);
    inode(1, S_IFDIR | 0755, 3, folder(2, 6, top, (int[]) {1, 1, 2, 4, 2, 3}, (int[]) {2, 2, 1, 2, 1, 7}), 2);
    inode(2, S_IFREG | 0640, 2, 5000, 3); memset(image + 3 * 4096, 'f', 5000);
    inode(3, S_IFLNK | 0777, 1, 5, 5); memcpy(image + 5 * 4096, "dir/x", 5);
    inode(4, S_IFDIR | 0700, 2, folder(6, 3, under, (int[]) {4, 1, 5}, (int[]) {2, 2, 1}), 6);
    inode(5, S_IFREG | 0600, 1, 0, 0);
}
static void images(void) {
    make_image();
    int fd = open(at("image"), O_WRONLY | O_CREAT, 0644);
    if (write(fd, image, sizeof(image)) != sizeof(image)) return;
    close(fd);
    const char *source = is_linux ? at("image") : on_host(at("image"));
    mkdir(at("i"), 0755);
    if (mount(source, at("i"), "erofs", MS_RDONLY, "") != 0) {
        if (is_linux) return; // it wants a block device
        check("an image is mounted", 0);
        return;
    }
    struct stat st;
    char buf[6000];
    check("an image's files", strcmp(list("i"), "again dir file link ") == 0 && lstat(at("i/file"), &st) == 0 && st.st_size == 5000 && st.st_nlink == 2 && (st.st_mode & 07777) == 0640 && st.st_mtime == 1000000000);
    fd = open(at("i/again"), O_RDONLY);
    check("what is in them", read(fd, buf, 6000) == 5000 && buf[0] == 'f' && buf[4999] == 'f' && read(fd, buf, 1) == 0);
    char *map = mmap(NULL, 5000, PROT_READ, MAP_PRIVATE, fd, 0);
    check("mapped", map != MAP_FAILED && map[4999] == 'f' && map[5000] == 0);
    munmap(map, 5000);
    close(fd);
    check("a link, a folder", readlink(at("i/link"), buf, 100) == 5 && memcmp(buf, "dir/x", 5) == 0 && lstat(at("i/dir/x"), &st) == 0 && st.st_size == 0);
    check("nothing is written", gives(open(at("i/file"), O_WRONLY), EROFS) && gives(open(at("i/no"), O_WRONLY | O_CREAT, 0644), EROFS) && gives(unlink(at("i/file")), EROFS) && gives(chmod(at("i/file"), 0), EROFS));
    mkdir(at("up/upper3"), 0755); mkdir(at("up/work3"), 0755);
    char options[1500];
    snprintf(options, sizeof(options), "lowerdir=%s,upperdir=%s,workdir=%s", at("i"), at("up/upper3"), at("up/work3"));
    check("a layer over it", mount("overlay", at("m"), "overlay", 0, options) == 0 && truncate(at("m/file"), 3) == 0 && says("m/again", "fff") && unlink(at("m/link")) == 0 && strcmp(list("m"), "again dir file ") == 0);
    check("which it stays under", gives(umount(at("i")), EBUSY));
    check("until that is gone", umount(at("m")) == 0 && umount(at("i")) == 0);
    // (Linux takes a file only for some file systems, and lately)
    check("an image by its name here", mount(at("image"), at("i"), "erofs", MS_RDONLY, "") == 0 && strcmp(list("i/dir"), "x ") == 0 && umount(at("i")) == 0);
    check("a file that is no image", put("image", "nothing") == 0 && mount(source, at("i"), "erofs", MS_RDONLY, "") == -1);
}

static void write_to(const char *path, const char *text) {
    int fd = open(path, O_WRONLY);
    write(fd, text, strlen(text));
    close(fd);
}
// Who is root only in a user namespace of its own: over its own folders, and with no more rights than before.
static void of_a_user(void) {
    mkdir(at("up/user"), 0755); chown(at("up/user"), 1000, 1000);
    mkdir(at("up/secret"), 0700); put("up/secret/key", "secret");
    mkdir(at("up/public"), 0755); put("up/public/file", "public");
    chmod(base, 0755);
    fflush(stdout);
    int fds[2], good[4] = {0}, status;
    pipe(fds);
    if (fork() == 0) {
        setgid(1000), setuid(1000);
        mkdir(at("up/user/low"), 0755); mkdir(at("up/user/up"), 0755); mkdir(at("up/user/work"), 0755); mkdir(at("up/user/m"), 0755);
        put("up/user/low/file", "low");
        good[0] = unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0;
        write_to("/proc/self/setgroups", "deny"); write_to("/proc/self/uid_map", "0 1000 1"); write_to("/proc/self/gid_map", "0 1000 1");
        char options[1500];
        const char *form = "lowerdir=%s,upperdir=%s,workdir=%s";
        snprintf(options, sizeof(options), form, at("up/user/low"), at("up/user/up"), at("up/user/work"));
        bool made = mount("overlay", at("up/user/m"), "overlay", 0, options) == 0;
        if (!made && is_linux)  // some do not let everybody
            printf("  (this Linux does not: %s)\n", strerror(errno)), fflush(stdout), good[1] = 1;
        else
            good[1] = made && put("up/user/m/file", "changed") == 0 && says("up/user/m/file", "changed") && says("up/user/low/file", "low");
        umount(at("up/user/m"));
        snprintf(options, sizeof(options), form, at("up/user/low"), at("up/public"), at("up/user/work"));
        mount("overlay", at("up/user/m"), "overlay", 0, options);
        put("up/user/m/file", "changed");
        good[2] = says("up/public/file", "public");
        umount(at("up/user/m"));
        snprintf(options, sizeof(options), form, at("up/secret"), at("up/user/up"), at("up/user/work"));
        mount("overlay", at("up/user/m"), "overlay", 0, options);
        good[3] = !says("up/user/m/key", "secret");
        umount(at("up/user/m"));
        write(fds[1], good, sizeof(good));
        _exit(0);
    }
    wait(&status);
    close(fds[1]);
    read(fds[0], good, sizeof(good));
    close(fds[0]);
    check("in a user namespace: over folders of one's own", good[0] && good[1]);
    check("not into what others can only read", good[0] && good[2]);
    check("and not to see what is another's", good[0] && good[3]);
}

int main(int argc, char **argv) {
    snprintf(base, sizeof(base), "%s/over.XXXXXX", argc > 1 ? argv[1] : "/tmp");
    if (mkdtemp(base) == NULL) { perror(base); return 2; }
    lower_folders();
    mkdir(at("store"), 0755);
    if (mount(on_host(at("store")), at("up"), "dbfs", 0, "") != 0) {
        is_linux = 1;
        if (mount("none", at("up"), "tmpfs", 0, "") != 0) { perror("tmpfs"); return 2; }
    }
    char pair[1000];
    snprintf(pair, sizeof(pair), "%s:%s", at("top"), at("low"));
    mkdir(at("up/upper"), 0755); mkdir(at("up/work"), 0755);
    changes(pair, "up", 1);
    if (!is_linux) {
        printf("-- dbfs\n");
        put("up/small", "small"); put("up/\xff\x01 name", "any bytes"); link(at("up/small"), at("up/other"));
        int fd = open(at("up/large"), O_WRONLY | O_CREAT, 0600);
        check("large", lseek(fd, 200000, SEEK_SET) == 200000 && write(fd, "end", 3) == 3 && close(fd) == 0);
        check("saved", umount(at("up")) == 0 && mount(on_host(at("store")), at("up"), "dbfs", 0, "") == 0 && says("up/other", "small") && links("up/small") == 2 &&
            says("up/\xff\x01 name", "any bytes") && (fd = open(at("up/large"), O_RDONLY)) >= 0 && lseek(fd, -3, SEEK_END) == 200000 && read(fd, pair, 9) == 3 && memcmp(pair, "end", 3) == 0 && close(fd) == 0);
        mkdir(at("memory"), 0755);
        check("in memory", mount("none", at("memory"), "dbfs", 0, "") == 0 && put("memory/x", "y") == 0 && says("memory/x", "y") && umount(at("memory")) == 0 && says("memory/x", "none"));
        snprintf(pair, sizeof(pair), "%s:%s", at("top"), at("low"));
        printf("-- without extended attributes\n");
        mkdir(at("bare"), 0755); mkdir(at("bare/upper"), 0755); mkdir(at("bare/work"), 0755);
        if (mknod(at("bare/white"), S_IFCHR, 0) == 0)
            changes(pair, "bare", 0);
        else // a folder of the host's keeps no devices
            check("refused where devices are not kept", over(pair, "bare") == -1);
    }
    printf("-- others\n");
    check("only lower ones: read-only", over(pair, NULL) == 0 && says("m/a/one", "low one") && gives(open(at("m/plain"), O_WRONLY), EROFS) && gives(mkdir(at("m/new"), 0755), EROFS));
    umount(at("m"));
    check("a layer that is not there", over("/none:/neither", NULL) == -1);
    of_a_user();
    mkdir(at("up/upper4"), 0755); mkdir(at("up/work4"), 0755); mkdir(at("ro"), 0755);
    char options[1500];
    snprintf(options, sizeof(options), "lowerdir=%s,upperdir=%s,workdir=%s", at("low"), at("ro"), at("up/work4"));
    check("an upper folder that is read-only there", mount(at("up/upper4"), at("ro"), NULL, MS_BIND, NULL) == 0 && mount(NULL, at("ro"), NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0 &&
        gives(mount("overlay", at("m"), "overlay", 0, options), EINVAL));
    umount(at("ro"));
    images();
    umount(at("up"));
    chdir("/");
    char remove[300];
    snprintf(remove, sizeof(remove), "rm -rf %s", base);
    if (system(remove) != 0 && !is_linux) printf("(%s stays)\n", base);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
