// A shared file mapping past the end of the file (fs/real.c realfs_mmap).
//
// The regression this pins: a MAP_SHARED mapping longer than the file was
// given a private zero-filled copy for the part past the end. Pages the
// file was later grown to (ftruncate) and written through a descriptor
// (pwrite) stayed zero in the mapping for good -- Linux shows the file's
// contents there. bbolt (etcd) maps its database read-only far past its end
// and reads back the pages it just wrote this way: "Page expected to be: 4,
// but self identifies as 0".
//
// Build: aarch64-linux-musl-gcc -static -O0 -o mmgrow regress_mmap_shared_grow.c
// Run:   ish -r <rootfs> /tmp/mmgrow        (tests/regress/run.sh does both)
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int failed, passed;
static void check(const char *what, int ok) {
    printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    if (ok) passed++; else failed++;
}

int main(void) {
    const char *path = "/tmp/regress_mmap_shared_grow.bin";
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("open"); return 1; }
    char page[4096];
    memset(page, 1, sizeof page);
    for (int i = 0; i < 4; i++)
        if (pwrite(fd, page, sizeof page, i * 4096) != sizeof page) { perror("pwrite"); return 1; }

    size_t len = 1 << 20;   // 256 pages over a 4-page file, read-only, shared (bbolt)
    volatile unsigned char *m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); return 1; }
    check("page in the file reads as written", m[0] == 1);

    // grown, then written through the descriptor: the mapping shows it
    if (ftruncate(fd, 16 * 4096) < 0) { perror("ftruncate"); return 1; }
    memset(page, 4, sizeof page);
    pwrite(fd, page, sizeof page, 4 * 4096);
    fdatasync(fd);
    check("page past the old end, written after the grow", m[4 * 4096] == 4);

    // read (as zero) before it is written, then written
    if (ftruncate(fd, 32 * 4096) < 0) { perror("ftruncate"); return 1; }
    unsigned char before = m[8 * 4096];
    memset(page, 7, sizeof page);
    pwrite(fd, page, sizeof page, 8 * 4096);
    check("page read as zero before, written after", before == 0 && m[8 * 4096] == 7);

    // a page in the middle of a run whose neighbour was read already
    (void) m[16 * 4096];
    memset(page, 5, sizeof page);
    pwrite(fd, page, sizeof page, 17 * 4096);
    check("page next to one read already", m[17 * 4096] == 5);

    // and the writable kind too (apk): what is written in shows in the file
    volatile unsigned char *w = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED) { perror("mmap rw"); return 1; }
    w[20 * 4096] = 9;
    unsigned char back = 0;
    pread(fd, &back, 1, 20 * 4096);
    check("store through a writable shared mapping reads back from the file", back == 9);
    check("store through a writable shared mapping shows in the read-only one", m[20 * 4096] == 9);

    munmap((void *) w, len);
    munmap((void *) m, len);
    close(fd);
    unlink(path);
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
