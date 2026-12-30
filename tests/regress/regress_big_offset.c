// Files beyond 4 GB: lseek, read, write, pread, pwrite, append, truncate and mmap have to agree on where a byte is.
// (The position was an `unsigned long` once, 32 bits wide on a Windows host.) The file has holes; it takes little room.
// regress_big_offset [FOLDER]     default: /tmp and /root
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define GB (1ull << 30)
static int passed, failed;
static void check(const char *folder, const char *what, long long is, long long want) {
    if (is == want) {
        passed++;
        return;
    }
    failed++;
    printf("FAIL %s: %s is %lld, not %lld (%s)\n", folder, what, is, want, strerror(errno));
}

static void in(const char *folder) {
    char path[256], buf[16];
    snprintf(path, sizeof(path), "%s/big_offset", folder);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("skip %s: %s\n", folder, strerror(errno));
        return;
    }
    check(folder, "write at 0", write(fd, "start", 5), 5);
    if (lseek(fd, 5 * GB, SEEK_SET) == (off_t) (5 * GB) && write(fd, "x", 1) < 0) {
        printf("skip %s: no file of 5 GB there (%s)\n", folder, strerror(errno));
        close(fd);
        unlink(path);
        return;
    }
    check(folder, "lseek to 5 GB", lseek(fd, 5 * GB, SEEK_SET), 5 * GB);
    check(folder, "write at 5 GB", write(fd, "after", 5), 5);
    check(folder, "the position after it", lseek(fd, 0, SEEK_CUR), 5 * GB + 5);
    struct stat st;
    check(folder, "fstat", fstat(fd, &st), 0);
    check(folder, "the size", st.st_size, 5 * GB + 5);
    check(folder, "lseek to the end", lseek(fd, 0, SEEK_END), 5 * GB + 5);
    check(folder, "lseek back", lseek(fd, -5, SEEK_CUR), 5 * GB);
    check(folder, "read at 5 GB", read(fd, buf, 5), 5);
    check(folder, "what was read there", memcmp(buf, "after", 5), 0);
    check(folder, "read at the end", read(fd, buf, 5), 0);
    check(folder, "pread at 0", pread(fd, buf, 5, 0), 5);
    check(folder, "what is at 0", memcmp(buf, "start", 5), 0);
    check(folder, "pread at 1 GB", pread(fd, buf, 5, GB), 5);
    check(folder, "the hole", memcmp(buf, "\0\0\0\0\0", 5), 0);

    // Across 4 GB, in one write and in two.
    check(folder, "lseek below 4 GB", lseek(fd, 4 * GB - 4, SEEK_SET), 4 * GB - 4);
    check(folder, "write across 4 GB", write(fd, "12345678", 8), 8);
    check(folder, "write above 4 GB", write(fd, "9", 1), 1);
    check(folder, "pread across 4 GB", pread(fd, buf, 9, 4 * GB - 4), 9);
    check(folder, "what is there", memcmp(buf, "123456789", 9), 0);
    check(folder, "pread at 0", pread(fd, buf, 5, 0), 5);
    check(folder, "what is still at 0", memcmp(buf, "start", 5), 0);
    check(folder, "pwrite at 6 GB", pwrite(fd, "more", 4, 6 * GB), 4);
    check(folder, "pread at 6 GB", pread(fd, buf, 5, 6 * GB), 4);
    char *p = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 5 * GB);
    check(folder, "mmap at 5 GB", p == MAP_FAILED, 0);
    if (p != MAP_FAILED) {
        check(folder, "what is mapped", memcmp(p, "after", 5), 0);
        munmap(p, 4096);
    }
    int more = open(path, O_WRONLY | O_APPEND);
    check(folder, "append", write(more, "end", 3), 3);
    check(folder, "the position after it", lseek(more, 0, SEEK_CUR), 6 * GB + 7);
    close(more);
    check(folder, "ftruncate to 4 GB + 1", ftruncate(fd, 4 * GB + 1), 0);
    check(folder, "the end after it", lseek(fd, 0, SEEK_END), 4 * GB + 1);
    close(fd);
    check(folder, "unlink", unlink(path), 0);
}

int main(int argc, char **argv) {
    if (argc > 1) {
        for (int i = 1; i < argc; i++)
            in(argv[i]);
    } else {
        in("/tmp");
        in("/root");
    }
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
