// What mprotect may add to a file mapping:
//  - a shared mapping of a file opened for reading only never becomes
//    writable: EACCES, and it stays readable (it used to succeed, and the
//    writes went to a copy nobody else ever saw),
//  - a private one does, and its writes stay out of the file,
//  - a shared one of a file opened for reading and writing does, and its
//    writes reach the file.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) passed++; else failed++;
}

#define PATH "/tmp/regress_mmap_file_rights.dat"
#define SIZE 65536
static char page[SIZE];

static int file_starts_with(char c) {
    char got = 0;
    int fd = open(PATH, O_RDONLY);
    int ok = read(fd, &got, 1) == 1 && got == c;
    close(fd);
    return ok;
}

int main(void) {
    memset(page, 'a', sizeof page);
    int fd = open(PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, page, SIZE) != SIZE) { perror(PATH); return 2; }
    close(fd);

    fd = open(PATH, O_RDONLY);
    char *shared = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
    char *private = mmap(NULL, SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    check("read-only file, shared and private mapping", shared != MAP_FAILED && private != MAP_FAILED);
    errno = 0;
    check("shared: PROT_WRITE refused with EACCES", mprotect(shared, SIZE, PROT_READ | PROT_WRITE) < 0 && errno == EACCES);
    check("shared: still readable", shared[0] == 'a' && shared[SIZE - 1] == 'a');
    check("shared: PROT_NONE and PROT_READ again", mprotect(shared, SIZE, PROT_NONE) == 0
          && mprotect(shared, SIZE, PROT_READ) == 0 && shared[0] == 'a');
    check("private: PROT_WRITE", mprotect(private, SIZE, PROT_READ | PROT_WRITE) == 0);
    private[0] = 'p';
    check("private: its write stays its own", private[0] == 'p' && shared[0] == 'a' && file_starts_with('a'));

    fd = open(PATH, O_RDWR);
    char *rw = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    check("read-write file, shared: PROT_WRITE", rw != MAP_FAILED && mprotect(rw, SIZE, PROT_READ | PROT_WRITE) == 0);
    rw[0] = 's';
    check("read-write file, shared: the write reaches the file", file_starts_with('s'));
    unlink(PATH);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
