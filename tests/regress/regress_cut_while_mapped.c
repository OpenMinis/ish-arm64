// A file that somebody has mapped and that is cut: how long it is from then on, what is
// read, what comes after it when it grows again, and that it stays so when nobody has it
// mapped any more. (What happens behind the end is regress_mmap_cut.c's.)
// A Windows host does not let a mapped file be cut. dbfs does without that, so there it
// has to work on every host; on others the test says so and stops.
// Passes on Linux; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE (1 << 18)      // a file of its own in dbfs, too, which keeps small ones in its database
#define DBFS 0x64626673
static int passed, failed;
static void check(const char *what, int ok) {
    printf("%-56s %s\n", what, ok ? "ok" : "FAIL");
    fflush(stdout);
    ok ? passed++ : failed++;
}
static const char *const name = "/tmp/cut-while-mapped";
static long size_of(int fd) {
    struct stat st, there;
    return fstat(fd, &st) == 0 && stat(name, &there) == 0 && st.st_size == there.st_size ? (long) st.st_size : -1;
}
static int all(int fd, off_t from, off_t to, char want) {
    static char buf[SIZE];
    memset(buf, ~want, SIZE);
    if (pread(fd, buf, to - from, from) != to - from)
        return 0;
    for (off_t i = 0; i < to - from; i++)
        if (buf[i] != want)
            return 0;
    return 1;
}

int main(void) {
    static char bytes[SIZE];
    memset(bytes, 7, SIZE);
    unlink(name);
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || write(fd, bytes, SIZE) != SIZE)
        return perror(name), 1;
    char *map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check("a mapped file", map != MAP_FAILED && map[SIZE - 1] == 7);

    if (ftruncate(fd, 100000) != 0) {
        struct statfs fs;
        const int is_dbfs = fstatfs(fd, &fs) == 0 && fs.f_type == DBFS;
        printf("a mapped file cannot be cut here (%s)%s\n", strerror(errno), is_dbfs ? ", and in dbfs it can: FAIL" : ": skipped");
        unlink(name);
        return is_dbfs || failed != 0;
    }
    char byte;
    check("cut: its size", size_of(fd) == 100000);
    check("what is left", all(fd, 0, 100000, 7) && map[0] == 7 && map[99999] == 7);
    check("read() at its end and behind it", pread(fd, &byte, 1, 100000) == 0 && pread(fd, &byte, 1, SIZE - 1) == 0);
    map[5] = 8;
    check("it is still the file that is mapped", pread(fd, &byte, 1, 5) == 1 && byte == 8);
    map[5] = 7;

    int end = open(name, O_WRONLY | O_APPEND);
    check("O_APPEND writes at the new end", write(end, "1234", 4) == 4 && size_of(fd) == 100004 && pread(fd, &byte, 1, 100000) == 1 && byte == '1');
    close(end);
    check("cut again, and longer", ftruncate(fd, 50000) == 0 && ftruncate(fd, 200000) == 0 && size_of(fd) == 200000);
    check("zeros where it was cut", all(fd, 0, 50000, 7) && all(fd, 50000, 200000, 0) && map[50000] == 0 && map[199999] == 0);

    pid_t child = fork();       // has it mapped, too, and goes
    if (child == 0)
        _exit(ftruncate(fd, 30000) == 0 && map[29999] == 7 ? 0 : 1);
    int status = -1;
    waitpid(child, &status, 0);
    check("cut by a child", status == 0 && size_of(fd) == 30000);
    munmap(map, SIZE);
    check("its size when nobody has it mapped", size_of(fd) == 30000 && all(fd, 0, 30000, 7) && pread(fd, &byte, 1, 30000) == 0);
    close(fd);
    fd = open(name, O_RDWR);
    check("and when it is opened anew", size_of(fd) == 30000 && ftruncate(fd, 30010) == 0 && all(fd, 30000, 30010, 0));
    map = mmap(NULL, 30010, PROT_READ, MAP_SHARED, fd, 0);
    int emptied = open(name, O_WRONLY | O_TRUNC);
    check("O_TRUNC while it is mapped", map != MAP_FAILED && emptied >= 0 && size_of(fd) == 0 && write(emptied, "new", 3) == 3 && size_of(fd) == 3);
    unlink(name);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
