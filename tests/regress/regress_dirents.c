// directory listing semantics: small getdents buffers, telldir/seekdir, rewinddir, lseek on a dir fd
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdint.h>
struct ld64 { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; };
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } else { printf("ok: " __VA_ARGS__); printf("\n"); } } while (0)
static int count_small(const char *dir, int bufsz, int *total_bytes) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY); char buf[65536]; int n = 0, calls = 0;
    for (;;) { int r = syscall(SYS_getdents64, fd, buf, bufsz); if (r < 0) { perror("getdents64"); break; } if (r == 0) break; calls++; *total_bytes += r;
        for (int p = 0; p < r;) { struct ld64 *d = (void *) (buf + p); n++; p += d->reclen; } }
    close(fd); return n;
}
int main(void) {
    const char *dir = "/tmp/dirt_d"; mkdir(dir, 0755); char p[256];
    for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "%s/entry_%03d", dir, i); close(open(p, O_CREAT | O_WRONLY, 0644)); }
    int tb = 0, big = count_small(dir, 65536, &tb); CHECK(big == 302, "big buffer: %d entries (want 302)", big);
    tb = 0; int small = count_small(dir, 80, &tb); CHECK(small == 302, "80-byte buffer: %d entries (want 302)", small);
    tb = 0; int mid = count_small(dir, 300, &tb); CHECK(mid == 302, "300-byte buffer: %d entries (want 302)", mid);
    // names seen exactly once with the small buffer
    { int fd = open(dir, O_RDONLY | O_DIRECTORY); char buf[512]; static int seen[300]; int dup = 0, odd = 0;
      for (;;) { int r = syscall(SYS_getdents64, fd, buf, 100); if (r <= 0) break; for (int q = 0; q < r;) { struct ld64 *d = (void *) (buf + q); int k; if (sscanf(d->name, "entry_%d", &k) == 1) { if (seen[k]++) dup++; } else if (strcmp(d->name, ".") && strcmp(d->name, "..")) odd++; q += d->reclen; } }
      int miss = 0; for (int i = 0; i < 300; i++) if (!seen[i]) miss++; CHECK(dup == 0 && miss == 0 && odd == 0, "small buffer: dup=%d miss=%d odd=%d", dup, miss, odd); close(fd); }
    // telldir / seekdir
    { DIR *d = opendir(dir); struct dirent *e; int n = 0; long pos = -1; char at[256] = "";
      while ((e = readdir(d))) { n++; if (n == 100) { pos = telldir(d); } if (n == 101) strcpy(at, e->d_name); }
      CHECK(n == 302, "readdir count %d", n);
      seekdir(d, pos); e = readdir(d); CHECK(e && strcmp(e->d_name, at) == 0, "seekdir back to entry 101: got %s want %s", e ? e->d_name : "(null)", at);
      int rest = 1; while (readdir(d)) rest++; CHECK(rest == 202, "entries after seekdir: %d (want 202)", rest);
      rewinddir(d); n = 0; while (readdir(d)) n++; CHECK(n == 302, "after rewinddir: %d", n); closedir(d); }
    // lseek(fd, 0, SEEK_SET) on a directory fd restarts the listing
    { int fd = open(dir, O_RDONLY | O_DIRECTORY); char buf[4096]; int r1 = syscall(SYS_getdents64, fd, buf, 200); off_t o = lseek(fd, 0, SEEK_SET); int r2 = syscall(SYS_getdents64, fd, buf, 200); struct ld64 *d = (void *) buf;
      CHECK(o == 0 && r1 > 0 && r2 == r1, "lseek 0 restarts: r1=%d r2=%d o=%lld first=%s", r1, r2, (long long) o, d->name); close(fd); }
    // d_off of the last entry seeks to the end
    { int fd = open(dir, O_RDONLY | O_DIRECTORY); char buf[65536]; int r = syscall(SYS_getdents64, fd, buf, sizeof buf); int64_t last = 0; for (int q = 0; q < r;) { struct ld64 *d = (void *) (buf + q); last = d->off; q += d->reclen; }
      lseek(fd, 0, SEEK_SET); lseek(fd, last, SEEK_SET); int r2 = syscall(SYS_getdents64, fd, buf, sizeof buf); CHECK(r2 == 0, "seek to last d_off then read: %d bytes (want 0)", r2); close(fd); }
    // /proc listing still works with a small buffer
    { tb = 0; int n = count_small("/proc/self", 120, &tb); CHECK(n > 10, "/proc/self with 120-byte buffer: %d entries", n); }
    for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "%s/entry_%03d", dir, i); unlink(p); } rmdir(dir);
    printf("%s: %d failures\n", fails ? "FAILED" : "PASSED", fails); return fails != 0;
}
